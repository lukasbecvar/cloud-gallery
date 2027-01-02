#include "hosts/Backblaze.h"
#include "core/Log.h"
#include "core/Util.h"
#include "media/Cipher.h"
#include <mbedtls/base64.h>
#include <mbedtls/sha1.h>
#include <mbedtls/sha256.h>
#include <algorithm>
#include <chrono>
#include <fstream>
#include <thread>

namespace cg
{
	namespace
	{
		const std::string kApi = "/b2api/v4/";
		constexpr int64_t kAccountMs = 20LL * 3600 * 1000;

		std::string hex(const uint8_t *data, size_t n)
		{
			std::string out;
			for (size_t i = 0; i < n; ++i)
			{
				out += "0123456789abcdef"[data[i] >> 4];
				out += "0123456789abcdef"[data[i] & 15];
			}
			return out;
		}

		struct Sha1
		{
			mbedtls_sha1_context ctx;
			Sha1()
			{
				mbedtls_sha1_init(&ctx);
				mbedtls_sha1_starts(&ctx);
			}
			~Sha1() { mbedtls_sha1_free(&ctx); }
			Sha1(const Sha1 &) = delete;
			Sha1 &operator=(const Sha1 &) = delete;
			void add(const Bytes &b) { mbedtls_sha1_update(&ctx, b.data(), b.size()); }
			std::string finish()
			{
				uint8_t digest[20];
				mbedtls_sha1_finish(&ctx, digest);
				return hex(digest, sizeof digest);
			}
		};

		struct Sha256
		{
			mbedtls_sha256_context ctx;
			Sha256()
			{
				mbedtls_sha256_init(&ctx);
				mbedtls_sha256_starts(&ctx, 0);
			}
			~Sha256() { mbedtls_sha256_free(&ctx); }
			Sha256(const Sha256 &) = delete;
			Sha256 &operator=(const Sha256 &) = delete;
			void add(const Bytes &b) { mbedtls_sha256_update(&ctx, b.data(), b.size()); }
			std::string finish()
			{
				uint8_t digest[32];
				mbedtls_sha256_finish(&ctx, digest);
				return hex(digest, sizeof digest);
			}
		};

		struct TempFile
		{
			std::string path;
			~TempFile() { removeFile(path); }
		};

		std::string text(const Json &j, const char *k)
		{
			return j.is_object() && j.contains(k) && j[k].is_string() ? j[k].get<std::string>() : std::string();
		}

		bool tokenExpired(const HttpResponse &r)
		{
			const std::string code = r.status == 401 ? text(Json::parse(r.body, nullptr, false), "code") : std::string();
			return code == "expired_auth_token" || code == "bad_auth_token";
		}

		bool retryable(const HttpResponse &r)
		{
			return r.networkFailed() || r.status == 401 || r.status == 408 || r.status == 429 || r.status >= 500;
		}

		HostError failure(const HttpResponse &r)
		{
			if (r.networkFailed())
			{
				return HostError(kB2HostId, HostError::Kind::Network, r.error);
			}
			const Json j = Json::parse(r.body, nullptr, false);
			const std::string code = text(j, "code"), message = text(j, "message");
			const std::string detail = "HTTP " + std::to_string(r.status) + (code.empty() ? "" : " " + code) + (message.empty() ? "" : ": " + message);
			if (r.status == 403 && code.find("cap_exceeded") != std::string::npos)
			{
				return HostError(kB2HostId, HostError::Kind::Rejected, "a limit of your Backblaze account is reached, see Caps & Alerts on its web (" + detail + ")");
			}
			if (r.status == 401 || r.status == 403)
			{
				return HostError(kB2HostId, HostError::Kind::Rejected, "the application key is not valid or not allowed to do this (" + detail + ")");
			}
			if (r.status == 408 || r.status == 429 || r.status >= 500)
			{
				return HostError(kB2HostId, HostError::Kind::Transient, detail);
			}
			return HostError(kB2HostId, r.status >= 400 && r.status < 500 ? HostError::Kind::Rejected : HostError::Kind::Http, detail);
		}

		Json parsed(const HttpResponse &r)
		{
			Json j = Json::parse(r.body, nullptr, false);
			if (!j.is_object())
			{
				throw HostError::formatChanged(kB2HostId, "no JSON in the response");
			}
			return j;
		}

		std::string encodedName(const std::string &name)
		{
			return replaceAll(HttpSession::escape(name), "%2F", "/");
		}
	}

	BackblazeProvider::BackblazeProvider(std::string authorizeUrl, int64_t pieceSize, int retryDelayMs): m_authorizeUrl(std::move(authorizeUrl)), m_pieceSize(pieceSize), m_retryDelayMs(retryDelayMs) {}

	void BackblazeProvider::setKey(const std::string &keyId, const std::string &key)
	{
		std::lock_guard l(m_mutex);
		if (keyId != m_keyId || key != m_key)
		{
			m_keyId = keyId;
			m_key = key;
			m_account = {};
		}
	}

	bool BackblazeProvider::configured() const
	{
		std::lock_guard l(m_mutex);
		return !m_keyId.empty() && !m_key.empty();
	}

	BackblazeProvider::Account BackblazeProvider::account(const std::string &staleToken)
	{
		std::lock_guard l(m_mutex);
		if (m_keyId.empty() || m_key.empty())
		{
			throw HostError(id(), HostError::Kind::Rejected, "the application key is not set, fill it in under Settings → Hosts");
		}
		if (m_account.token.empty() || m_account.token == staleToken || nowMs() - m_account.at > kAccountMs)
		{
			m_account = {};
			m_account = authorize(m_keyId, m_key);
		}
		return m_account;
	}

	BackblazeProvider::Account BackblazeProvider::authorize(const std::string &keyId, const std::string &key)
	{
		const std::string pair = keyId + ":" + key;
		std::string basic(pair.size() * 2 + 8, '\0');
		size_t length = 0;
		mbedtls_base64_encode(reinterpret_cast<uint8_t *>(basic.data()), basic.size(), &length, reinterpret_cast<const uint8_t *>(pair.data()), pair.size());
		basic.resize(length);
		const HttpResponse r = m_http.get(m_authorizeUrl + kApi + "b2_authorize_account", {{"Authorization", "Basic " + basic}});
		if (!r.ok())
		{
			throw failure(r);
		}
		const Json j = parsed(r);
		const Json api = j.contains("apiInfo") && j["apiInfo"].contains("storageApi") ? j["apiInfo"]["storageApi"] : Json();
		const Json allowed = api.is_object() && api.contains("allowed") ? api["allowed"] : Json();
		Account a;
		a.id = text(j, "accountId");
		a.token = text(j, "authorizationToken");
		a.apiUrl = text(api, "apiUrl");
		a.downloadUrl = text(api, "downloadUrl");
		a.prefix = text(allowed, "namePrefix");
		a.at = nowMs();
		if (a.token.empty() || a.apiUrl.empty() || a.downloadUrl.empty())
		{
			throw HostError::formatChanged(id(), "b2_authorize_account");
		}
		if (allowed.is_object() && allowed.contains("capabilities") && allowed["capabilities"].is_array())
		{
			const Json &caps = allowed["capabilities"];
			for (const char *needed : {"readFiles", "writeFiles"})
			{
				if (std::find(caps.begin(), caps.end(), needed) == caps.end())
				{
					throw HostError(id(), HostError::Kind::Rejected, "the application key must allow both reading and writing (" + std::string(needed) + " is missing)");
				}
			}
		}
		Json buckets = allowed.is_object() && allowed.contains("buckets") && allowed["buckets"].is_array() ? allowed["buckets"] : Json::array();
		const char *idField = "id", *nameField = "name";
		if (buckets.empty())
		{
			const HttpResponse list = m_http.postBody(a.apiUrl + kApi + "b2_list_buckets", Json{{"accountId", a.id}}.dump(), {{"Authorization", a.token}, {"Content-Type", "application/json"}});
			if (!list.ok())
			{
				throw failure(list);
			}
			buckets = parsed(list).value("buckets", Json::array());
			idField = "bucketId";
			nameField = "bucketName";
		}
		if (buckets.size() != 1)
		{
			throw HostError(id(), HostError::Kind::Rejected, buckets.empty() ? "there is no bucket, create one on the Backblaze web first" : "the key opens more buckets, create an application key for one bucket only");
		}
		a.bucketId = text(buckets[0], idField);
		a.bucketName = text(buckets[0], nameField);
		if (a.bucketId.empty())
		{
			throw HostError::formatChanged(id(), "bucket id");
		}
		return a;
	}

	std::string BackblazeProvider::check()
	{
		{
			std::lock_guard l(m_mutex);
			m_account = {};
		}
		return account().bucketName;
	}

	Json BackblazeProvider::call(const std::string &name, Json body, bool withBucket)
	{
		std::string stale;
		for (int attempt = 0;; ++attempt)
		{
			const Account a = account(stale);
			if (withBucket)
			{
				body["bucketId"] = a.bucketId;
			}
			const HttpResponse r = m_http.postBody(a.apiUrl + kApi + name, body.dump(), {{"Authorization", a.token}, {"Content-Type", "application/json"}});
			if (r.ok())
			{
				return parsed(r);
			}
			if (attempt > 0 || !tokenExpired(r))
			{
				throw failure(r);
			}
			stale = a.token;
		}
	}

	void BackblazeProvider::pause(int attempt, const std::atomic<bool> *cancel) const
	{
		const int64_t until = nowMs() + (int64_t(m_retryDelayMs) << std::min(attempt, 5));
		while (nowMs() < until && !(cancel && *cancel))
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
		}
	}

	Json BackblazeProvider::sendPiece(const std::string &path, const std::string &fileId, const Headers &headers, const std::atomic<bool> *cancel, const ProgressFn &progress)
	{
		for (int attempt = 0;; ++attempt)
		{
			try
			{
				// every attempt gets its own address, B2 asks for a new one after a failure
				const Json target = fileId.empty() ? call("b2_get_upload_url", Json::object(), true) : call("b2_get_upload_part_url", {{"fileId", fileId}});
				Headers all = headers;
				all.emplace_back("Authorization", text(target, "authorizationToken"));
				const HttpResponse r = m_http.postFile(text(target, "uploadUrl"), path, all, progress);
				if (r.ok())
				{
					return parsed(r);
				}
				if (!retryable(r) || attempt + 1 >= kPieceAttempts)
				{
					throw failure(r);
				}
				log::warn("b2", "upload attempt " + std::to_string(attempt + 1) + " failed: " + failure(r).message());
			}
			catch (const HostError &e)
			{
				if ((e.kind() != HostError::Kind::Network && e.kind() != HostError::Kind::Transient) || attempt + 1 >= kPieceAttempts)
				{
					throw;
				}
			}
			if (cancel && *cancel)
			{
				throw HostError(id(), HostError::Kind::Network, "cancelled");
			}
			pause(attempt, cancel);
		}
	}

	void BackblazeProvider::dropLargeFile(const std::string &fileId)
	{
		if (fileId.empty())
		{
			return;
		}
		try
		{
			call("b2_cancel_large_file", {{"fileId", fileId}});
		}
		catch (const HostError &e)
		{
			log::warn("b2", "cannot cancel the unfinished file " + fileId + ": " + e.message());
		}
	}

	Json BackblazeProvider::finishLargeFile(const std::string &fileId, const std::vector<std::string> &sha1s)
	{
		for (int attempt = 0;; ++attempt)
		{
			try
			{
				return call("b2_finish_large_file", {{"fileId", fileId}, {"partSha1Array", sha1s}});
			}
			catch (const HostError &)
			{
				// it may be finished even when the answer got lost
				try
				{
					return call("b2_get_file_info", {{"fileId", fileId}});
				}
				catch (const HostError &) {}
				if (attempt >= 2)
				{
					throw;
				}
			}
			pause(attempt, nullptr);
		}
	}

	UploadedImage BackblazeProvider::store(const StoreRequest &q, const Reader &reader, const ProgressFn &progress)
	{
		const std::string key = newKey(q);
		dropLargeFile(q.unfinished);
		const std::string uuid = newUuid();
		const std::string name = account().prefix + "cloud-gallery/" + uuid + (q.encrypt || q.suffix.empty() ? "" : "." + q.suffix);
		const std::string type = q.encrypt ? "application/octet-stream" : q.contentType.empty() ? "b2/x-auto" : q.contentType;
		const int64_t total = q.encrypt ? sealedSize(q.size) : q.size;
		const bool large = q.size > m_pieceSize;
		makeDirs(q.tempDir);
		const TempFile temp{joinPath(q.tempDir, "b2-" + uuid + ".piece")};
		Sha256 whole;
		std::vector<std::string> sha1s;
		std::string fileId;
		Json result;
		auto stopped = [&] { return q.cancel && *q.cancel; };
		try
		{
			int64_t sent = 0;
			for (int64_t begin = 0; begin < q.size; begin += m_pieceSize)
			{
				const int64_t end = std::min(q.size, begin + m_pieceSize);
				Sha1 sha1;
				{
					std::ofstream out(u8path(temp.path), std::ios::binary | std::ios::trunc);
					for (int64_t at = begin; at < end; at += kReadStep)
					{
						if (stopped())
						{
							throw HostError(id(), HostError::Kind::Network, "cancelled");
						}
						const int64_t n = std::min(kReadStep, end - at);
						Bytes data = reader(at, n);
						if (int64_t(data.size()) != n)
						{
							throw HostError(id(), HostError::Kind::LocalFile, "cannot read the file");
						}
						whole.add(data);
						if (q.encrypt)
						{
							Bytes sealed;
							if (!sealBlocks(data, key, at / kSealBlock, q.size, sealed))
							{
								throw HostError(id(), HostError::Kind::LocalFile, "cannot encrypt the file, it was not uploaded");
							}
							data = std::move(sealed);
						}
						sha1.add(data);
						out.write(reinterpret_cast<const char *>(data.data()), std::streamsize(data.size()));
					}
					out.close();
					if (!out)
					{
						throw HostError(id(), HostError::Kind::LocalFile, "cannot write a temporary file, is the disk full?");
					}
				}
				if (end == q.size && whole.finish() != q.sha256)
				{
					throw HostError(id(), HostError::Kind::LocalFile, "the file changed before the upload (SHA-256 mismatch)");
				}
				sha1s.push_back(sha1.finish());
				const ProgressFn pieceProgress = [&](int64_t done, int64_t)
				{
					if (progress)
					{
						progress(std::min(total, sent + done), total);
					}
				};
				if (!large)
				{
					result = sendPiece(temp.path, {}, {{"X-Bz-File-Name", encodedName(name)}, {"Content-Type", type}, {"X-Bz-Content-Sha1", sha1s.back()}}, q.cancel, pieceProgress);
				}
				else
				{
					if (fileId.empty())
					{
						fileId = text(call("b2_start_large_file", {{"fileName", name}, {"contentType", type}}, true), "fileId");
						if (fileId.empty())
						{
							throw HostError::formatChanged(id(), "b2_start_large_file");
						}
						if (q.onLargeFile)
						{
							q.onLargeFile(fileId);
						}
					}
					sendPiece(temp.path, fileId, {{"X-Bz-Part-Number", std::to_string(sha1s.size())}, {"Content-Type", "application/octet-stream"}, {"X-Bz-Content-Sha1", sha1s.back()}}, q.cancel, pieceProgress);
				}
				sent += fileSize(temp.path);
			}
			if (large)
			{
				result = finishLargeFile(fileId, sha1s);
			}
		}
		catch (...)
		{
			// the cancelled upload would abort this request too
			const HttpSession::CancelScope noCancel(nullptr);
			dropLargeFile(fileId);
			throw;
		}
		fileId = text(result, "fileId");
		if (fileId.empty())
		{
			throw HostError::formatChanged(id(), "the upload has no file id");
		}
		return stored(fileId, name, q, key);
	}

	double BackblazeProvider::monthlyPrice(int64_t bytes) const
	{
		return std::max(0.0, double(bytes) / 1e9 - 10.0) * 6.95 / 1000.0;
	}

	Bytes BackblazeProvider::fetch(const StoredCopy &copy, int64_t from, int64_t to, int64_t total, const std::function<bool()> &cancelled)
	{
		std::string stale;
		for (int attempt = 0;; ++attempt)
		{
			const Account a = account(stale);
			const HttpResponse r = m_http.getRange(a.downloadUrl + kApi + "b2_download_file_by_id?fileId=" + HttpSession::escape(copy.fileId), from, to, cancelled, {{"Authorization", a.token}});
			if (attempt == 0 && tokenExpired(r))
			{
				stale = a.token;
				continue;
			}
			// a range over the whole file is answered with a plain 200
			if (r.status != 206 && !(r.status == 200 && from == 0 && to == total - 1))
			{
				throw failure(r);
			}
			return Bytes(r.body.begin(), r.body.end());
		}
	}

	StorageProvider::Presence BackblazeProvider::probe(const StoredCopy &copy)
	{
		try
		{
			std::string stale;
			for (int attempt = 0; attempt < 2; ++attempt)
			{
				const Account a = account(stale);
				const HttpResponse r = m_http.get(a.apiUrl + kApi + "b2_get_file_info?fileId=" + HttpSession::escape(copy.fileId), {{"Authorization", a.token}});
				if (attempt == 0 && tokenExpired(r))
				{
					stale = a.token;
					continue;
				}
				if (r.ok())
				{
					const Json j = parsed(r);
					const int64_t size = j.contains("contentLength") && j["contentLength"].is_number_integer() ? j["contentLength"].get<int64_t>() : -1;
					return size == (copy.key.empty() ? copy.size : sealedSize(copy.size)) ? Presence::Present : Presence::Unknown;
				}
				const std::string code = text(Json::parse(r.body, nullptr, false), "code");
				return r.status == 404 || (r.status == 400 && code == "file_not_present") ? Presence::Gone : Presence::Unknown;
			}
		}
		catch (const HostError &e)
		{
			log::warn("b2", "cannot check " + copy.fileId + ": " + e.message());
		}
		return Presence::Unknown;
	}

	bool BackblazeProvider::remove(const StoredCopy &copy, std::string *error)
	{
		try
		{
			call("b2_delete_file_version", {{"fileName", copy.name}, {"fileId", copy.fileId}});
			return true;
		}
		catch (const HostError &e)
		{
			if (e.message().find("file_not_present") != std::string::npos || e.message().find("HTTP 404") != std::string::npos)
			{
				return true;
			}
			if (error)
			{
				*error = e.message();
			}
			return false;
		}
	}
}
