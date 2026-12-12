#include "net/Http.h"
#include "core/Assets.h"
#include "core/Log.h"
#include "core/Util.h"
#include <curl/curl.h>
#include <mbedtls/build_info.h>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <atomic>
#include <cstdio>
#include <mutex>

// curl handshakes run on several threads, the PSA keystore of TLS 1.3 needs the Mbed TLS mutexes (see Dockerfile)
#if !defined(MBEDTLS_THREADING_C) || !defined(MBEDTLS_THREADING_PTHREAD)
#error "Mbed TLS must be built with MBEDTLS_THREADING_C and MBEDTLS_THREADING_PTHREAD"
#endif

namespace cg
{
	namespace
	{
		std::once_flag g_initOnce;
		std::atomic<bool> g_abort{false}; // app shutdown: every transfer stops
		thread_local const std::atomic<bool> *t_cancel = nullptr; // this thread's transfer was cancelled

		bool stopped()
		{
			return g_abort || (t_cancel && t_cancel->load());
		}

		int abortCb(void *, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
		{
			return stopped() ? 1 : 0;
		}

		size_t writeBody(char *ptr, size_t size, size_t n, void *userdata)
		{
			static_cast<std::string *>(userdata)->append(ptr, size * n);
			return size * n;
		}

		size_t writeBodyFile(char *ptr, size_t size, size_t n, void *userdata)
		{
			return std::fwrite(ptr, size, n, static_cast<FILE *>(userdata)) * size;
		}

		int progressCb(void *userdata, curl_off_t, curl_off_t, curl_off_t ultotal, curl_off_t ulnow)
		{
			if (stopped())
			{
				return 1;
			}
			auto *fn = static_cast<ProgressFn *>(userdata);
			if (fn && *fn && ultotal > 0)
			{
				(*fn)(int64_t(ulnow), int64_t(ultotal));
			}
			return 0;
		}

		struct Probe
		{
			std::string body;
			int64_t total = -1, length = -1;
			bool ranges = false;
		};

		size_t probeHeader(char *ptr, size_t size, size_t n, void *userdata)
		{
			auto *pr = static_cast<Probe *>(userdata);
			std::string line(ptr, size * n);
			for (char &ch : line)
			{
				ch = char(std::tolower(static_cast<unsigned char>(ch)));
			}
			if (line.rfind("http/", 0) == 0)
			{
				*pr = Probe(); // next response after a redirect
			}
			else if (line.rfind("content-range:", 0) == 0)
			{
				const size_t slash = line.find('/');
				if (slash != std::string::npos && line.find("bytes", 14) != std::string::npos)
				{
					pr->ranges = true;
					pr->total = std::atoll(line.c_str() + slash + 1) > 0 ? std::atoll(line.c_str() + slash + 1) : -1;
				}
			}
			else if (line.rfind("content-length:", 0) == 0)
			{
				pr->length = std::atoll(line.c_str() + 15);
			}
			return size * n;
		}

		size_t probeBody(char *ptr, size_t size, size_t n, void *userdata)
		{
			auto *pr = static_cast<Probe *>(userdata);
			if (pr->body.size() >= 64 * 1024)
			{
				return 0; // enough, a server without ranges would send the whole file
			}
			pr->body.append(ptr, size * n);
			return size * n;
		}

		struct Transfer
		{
			std::function<bool()> cancel;
			ProgressFn progress;
		};

		int transferCb(void *userdata, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t)
		{
			auto *transfer = static_cast<Transfer *>(userdata);
			if (stopped() || (transfer->cancel && transfer->cancel()))
			{
				return 1;
			}
			if (transfer->progress)
			{
				transfer->progress(int64_t(dlnow), int64_t(dltotal));
			}
			return 0;
		}
	}

	struct HttpSession::Impl
	{
		CURLSH *share = nullptr;
		std::mutex locks[CURL_LOCK_DATA_LAST];
		static void lock(CURL *, curl_lock_data data, curl_lock_access, void *userptr) { static_cast<Impl *>(userptr)->locks[data].lock(); }
		static void unlock(CURL *, curl_lock_data data, void *userptr) { static_cast<Impl *>(userptr)->locks[data].unlock(); }
		CURL *newHandle(const std::string &url, long timeoutMs, std::string *body, curl_slist **hdrs, const Headers &headers)
		{
			CURL *c = curl_easy_init();
			curl_easy_setopt(c, CURLOPT_URL, url.c_str());
			curl_easy_setopt(c, CURLOPT_SHARE, share);
			curl_easy_setopt(c, CURLOPT_COOKIEFILE, ""); // cookie engine
			curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
			curl_easy_setopt(c, CURLOPT_MAXREDIRS, 10L);
			// links come from hosts and imports, never local files or other protocols
			curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http,https");
			curl_easy_setopt(c, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
			curl_easy_setopt(c, CURLOPT_MAXFILESIZE_LARGE, curl_off_t(kMaxBodyBytes)); // bodies are kept in memory
			curl_easy_setopt(c, CURLOPT_USERAGENT, userAgent().c_str());
			curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
			curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, 15'000L);
			if (timeoutMs > 0)
			{
				curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, timeoutMs);
			}
			curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);
			curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 60L);
			// lets abortAll() stop the transfer, calls with own callbacks replace it and check the flag too
			curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, &abortCb);
			curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
			const Asset ca = asset("cacert.pem");
			curl_blob blob{const_cast<uint8_t *>(ca.data), ca.size, CURL_BLOB_NOCOPY};
			curl_easy_setopt(c, CURLOPT_CAINFO_BLOB, &blob);
			curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, writeBody);
			curl_easy_setopt(c, CURLOPT_WRITEDATA, body);
			for (const auto &[k, v] : headers)
			{
				*hdrs = curl_slist_append(*hdrs, (k + ": " + v).c_str());
			}
			if (*hdrs)
			{
				curl_easy_setopt(c, CURLOPT_HTTPHEADER, *hdrs);
			}
			return c;
		}

		HttpResponse perform(CURL *c, std::string &body, curl_slist *hdrs)
		{
			HttpResponse r;
			const CURLcode rc = curl_easy_perform(c);
			if (rc != CURLE_OK)
			{
				r.error = curl_easy_strerror(rc);
			}
			else
			{
				curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &r.status);
			}
			curl_off_t received = 0;
			curl_easy_getinfo(c, CURLINFO_SIZE_DOWNLOAD_T, &received);
			r.receivedBytes = int64_t(received);
			char *eff = nullptr;
			curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eff);
			if (eff)
			{
				r.url = eff;
			}
			char *ct = nullptr;
			curl_easy_getinfo(c, CURLINFO_CONTENT_TYPE, &ct);
			if (ct)
			{
				r.contentType = ct;
			}
			r.body = std::move(body);
			curl_slist_free_all(hdrs);
			curl_easy_cleanup(c);
			return r;
		}
	};

	void HttpSession::globalInit()
	{
		std::call_once(g_initOnce, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
	}

	void HttpSession::abortAll()
	{
		g_abort = true;
	}

	void HttpSession::setThreadCancel(const std::atomic<bool> *flag)
	{
		t_cancel = flag;
	}

	HttpSession::HttpSession(): d(std::make_unique<Impl>())
	{
		globalInit();
		d->share = curl_share_init();
		curl_share_setopt(d->share, CURLSHOPT_SHARE, CURL_LOCK_DATA_COOKIE);
		curl_share_setopt(d->share, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS);
		curl_share_setopt(d->share, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION);
		curl_share_setopt(d->share, CURLSHOPT_LOCKFUNC, &Impl::lock);
		curl_share_setopt(d->share, CURLSHOPT_UNLOCKFUNC, &Impl::unlock);
		curl_share_setopt(d->share, CURLSHOPT_USERDATA, d.get());
	}

	HttpSession::~HttpSession()
	{
		curl_share_cleanup(d->share);
	}

	std::string HttpSession::userAgent()
	{
		// desktop Chrome, the web upload flows expect a browser
		return "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/143.0.0.0 Safari/537.36";
	}

	std::string HttpSession::escape(const std::string &s)
	{
		char *e = curl_easy_escape(nullptr, s.c_str(), int(s.size()));
		std::string out = e ? e : "";
		curl_free(e);
		return out;
	}

	HttpResponse HttpSession::get(const std::string &url, const Headers &headers, long timeoutMs)
	{
		std::string body;
		curl_slist *hdrs = nullptr;
		CURL *c = d->newHandle(url, timeoutMs, &body, &hdrs, headers);
		curl_easy_setopt(c, CURLOPT_HTTPGET, 1L);
		return d->perform(c, body, hdrs);
	}

	HttpResponse HttpSession::getToFile(const std::string &url, const std::string &path, const Headers &headers, long timeoutMs, std::function<bool()> cancel, ProgressFn progress)
	{
		HttpResponse r;
		FILE *file = openFile(path, "wb");
		if (!file)
		{
			r.error = "cannot create download file";
			return r;
		}
		std::string discard;
		curl_slist *hdrs = nullptr;
		CURL *c = d->newHandle(url, timeoutMs, &discard, &hdrs, headers);
		curl_easy_setopt(c, CURLOPT_HTTPGET, 1L);
		curl_easy_setopt(c, CURLOPT_MAXFILESIZE_LARGE, curl_off_t(0)); // streamed to disk, the caller checks the size
		curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, &writeBodyFile);
		curl_easy_setopt(c, CURLOPT_WRITEDATA, file);
		Transfer transfer{cancel, progress};
		if (cancel || progress)
		{
			curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, &transferCb);
			curl_easy_setopt(c, CURLOPT_XFERINFODATA, &transfer);
			curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
		}

		// large video parts: tolerate a slow server, stop when nothing moves
		curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1L);
		curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 120L);
		const CURLcode rc = curl_easy_perform(c);
		if (rc != CURLE_OK)
		{
			r.error = curl_easy_strerror(rc);
		}
		else
		{
			curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &r.status);
		}
		curl_off_t received = 0;
		curl_easy_getinfo(c, CURLINFO_SIZE_DOWNLOAD_T, &received);
		r.receivedBytes = int64_t(received);
		char *eff = nullptr;
		curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eff);
		if (eff)
		{
			r.url = eff;
		}
		char *ct = nullptr;
		curl_easy_getinfo(c, CURLINFO_CONTENT_TYPE, &ct);
		if (ct)
		{
			r.contentType = ct;
		}
		curl_slist_free_all(hdrs);
		curl_easy_cleanup(c);
		const bool closeOk = std::fclose(file) == 0;
		if (rc == CURLE_OK && !closeOk && r.error.empty())
		{
			r.error = "cannot finish download file";
			r.status = 0;
		}
		return r;
	}

	HttpResponse HttpSession::getRange(const std::string &url, int64_t first, int64_t last, std::function<bool()> cancel)
	{
		std::string body;
		curl_slist *hdrs = nullptr;
		CURL *c = d->newHandle(url, 120'000, &body, &hdrs, {});
		curl_easy_setopt(c, CURLOPT_HTTPGET, 1L);
		const std::string range = std::to_string(first) + "-" + std::to_string(last);
		curl_easy_setopt(c, CURLOPT_RANGE, range.c_str());
		Transfer transfer{cancel, {}};
		if (cancel)
		{
			curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, &transferCb);
			curl_easy_setopt(c, CURLOPT_XFERINFODATA, &transfer);
			curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
		}
		return d->perform(c, body, hdrs);
	}

	HttpResponse HttpSession::probe(const std::string &url, int64_t *size, bool *ranges)
	{
		std::string unused;
		curl_slist *hdrs = nullptr;
		CURL *c = d->newHandle(url, kPageTimeoutMs, &unused, &hdrs, {{"Range", "bytes=0-0"}});
		curl_easy_setopt(c, CURLOPT_HTTPGET, 1L);
		curl_easy_setopt(c, CURLOPT_MAXFILESIZE_LARGE, curl_off_t(0)); // the size is what we ask for, the body is cut anyway
		Probe pr;
		curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, &probeHeader);
		curl_easy_setopt(c, CURLOPT_HEADERDATA, &pr);
		curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, &probeBody);
		curl_easy_setopt(c, CURLOPT_WRITEDATA, &pr);
		HttpResponse r;
		const CURLcode rc = curl_easy_perform(c);
		curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &r.status);
		if (rc != CURLE_OK && !(rc == CURLE_WRITE_ERROR && r.status > 0)) // a cut body is not an error
		{
			r.error = curl_easy_strerror(rc);
			r.status = 0;
		}
		char *eff = nullptr;
		curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eff);
		r.url = eff ? eff : url;
		char *ct = nullptr;
		curl_easy_getinfo(c, CURLINFO_CONTENT_TYPE, &ct);
		r.contentType = ct ? ct : "";
		curl_slist_free_all(hdrs);
		curl_easy_cleanup(c);
		r.body = std::move(pr.body);
		*ranges = r.status == 206 && pr.ranges;
		*size = r.status == 206 ? pr.total : pr.length;
		return r;
	}

	HttpResponse HttpSession::postForm(const std::string &url, const Form &form, const Headers &headers)
	{
		std::string payload;
		for (const auto &[k, v] : form)
		{
			if (!payload.empty())
			{
				payload += '&';
			}
			payload += escape(k) + '=' + escape(v);
		}
		Headers h = headers;
		h.emplace_back("Content-Type", "application/x-www-form-urlencoded; charset=UTF-8");
		std::string body;
		curl_slist *hdrs = nullptr;
		CURL *c = d->newHandle(url, kPageTimeoutMs, &body, &hdrs, h);
		curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, long(payload.size()));
		curl_easy_setopt(c, CURLOPT_COPYPOSTFIELDS, payload.c_str());
		return d->perform(c, body, hdrs);
	}

	namespace
	{
		std::atomic<int64_t> g_uploadLimit{0}; // bytes/s for all uploads together
		std::atomic<int> g_activeUploads{0};
	}

	void HttpSession::setUploadLimit(int64_t bytesPerSec)
	{
		g_uploadLimit = std::max<int64_t>(0, bytesPerSec);
	}

	HttpResponse HttpSession::postMultipart(const std::string &url, const std::vector<MultipartField> &fields, const Headers &headers, ProgressFn progress)
	{
		// share of the upload limit, fixed when the request starts
		struct ActiveUpload
		{
			int count = ++g_activeUploads;
			~ActiveUpload() { --g_activeUploads; }
		} active;
		std::string body;
		curl_slist *hdrs = nullptr;
		CURL *c = d->newHandle(url, 0, &body, &hdrs, headers);
		curl_mime *mime = curl_mime_init(c);
		for (const auto &f : fields)
		{
			curl_mimepart *part = curl_mime_addpart(mime);
			curl_mime_name(part, f.name.c_str());
			if (!f.filePath.empty())
			{
				if (curl_mime_filedata(part, f.filePath.c_str()) != CURLE_OK)
				{
					curl_mime_free(mime);
					HttpResponse r;
					r.error = "cannot read " + f.filePath;
					curl_slist_free_all(hdrs);
					curl_easy_cleanup(c);
					return r;
				}
				curl_mime_filename(part, f.fileName.c_str());
				if (!f.contentType.empty())
				{
					curl_mime_type(part, f.contentType.c_str());
				}
			}
			else
			{
				curl_mime_data(part, f.value.c_str(), f.value.size());
			}
		}
		curl_easy_setopt(c, CURLOPT_MIMEPOST, mime);
		if (const int64_t limit = g_uploadLimit; limit > 0)
		{
			curl_easy_setopt(c, CURLOPT_MAX_SEND_SPEED_LARGE, curl_off_t(std::max<int64_t>(16 * 1024, limit / std::max(1, active.count))));
		}
		curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, progressCb);
		curl_easy_setopt(c, CURLOPT_XFERINFODATA, &progress);
		HttpResponse r = d->perform(c, body, hdrs);
		curl_mime_free(mime);
		return r;
	}

	void HttpSession::setCookie(const std::string &domain, const std::string &name, const std::string &value)
	{
		CURL *c = curl_easy_init();
		curl_easy_setopt(c, CURLOPT_SHARE, d->share);
		curl_easy_setopt(c, CURLOPT_COOKIEFILE, "");

		// netscape cookie line: domain, subdomains, path, secure, expiry, name, value
		const std::string line = domain + "\tTRUE\t/\tFALSE\t0\t" + name + "\t" + value;
		curl_easy_setopt(c, CURLOPT_COOKIELIST, line.c_str());
		curl_easy_cleanup(c);
	}
}
