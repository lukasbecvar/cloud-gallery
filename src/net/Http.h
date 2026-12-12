#pragma once

#include "core/Types.h"
#include <atomic>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace cg
{
	struct HttpResponse
	{
		long status = 0; // 0 = network failure
		std::string body;
		std::string url; // final URL after redirects
		std::string contentType;
		std::string error; // network error text
		int64_t receivedBytes = 0; // body bytes received, partial on failure

		bool networkFailed() const { return status == 0; }
		bool ok() const { return status >= 200 && status < 300; }
	};

	using Headers = std::vector<std::pair<std::string, std::string>>;
	using Form = std::vector<std::pair<std::string, std::string>>;

	struct MultipartField
	{
		std::string name;
		std::string value; // text field value
		std::string filePath; // if set, a file field
		std::string fileName;
		std::string contentType;
	};

	// blocking libcurl client, one session = one cookie jar, thread-safe
	class HttpSession
	{
		public:
			static constexpr long kPageTimeoutMs = 30'000;
			static constexpr int64_t kMaxBodyBytes = 256 * 1024 * 1024; // in-memory responses (pages, images)
			HttpSession();
			~HttpSession();
			HttpSession(const HttpSession &) = delete;
			HttpSession &operator=(const HttpSession &) = delete;
			static std::string userAgent();
			static void globalInit();
			// total upload speed for all uploads in bytes/s, 0 = unlimited, split equally at start
			static void setUploadLimit(int64_t bytesPerSec);
			// app shutdown: running transfers stop at once, new ones fail, worker threads can be joined
			static void abortAll();
			// transfers started on this thread stop once *flag is true (one cancelled upload), nullptr = none
			static void setThreadCancel(const std::atomic<bool> *flag);
			struct CancelScope // setThreadCancel for one block, cleared again also when it throws
			{
				explicit CancelScope(const std::atomic<bool> *flag) { setThreadCancel(flag); }
				~CancelScope() { setThreadCancel(nullptr); }
				CancelScope(const CancelScope &) = delete;
				CancelScope &operator=(const CancelScope &) = delete;
			};
			HttpResponse get(const std::string &url, const Headers &headers = {}, long timeoutMs = kPageTimeoutMs);
			HttpResponse getToFile(const std::string &url, const std::string &path, const Headers &headers = {}, long timeoutMs = kPageTimeoutMs, std::function<bool()> cancel = {}, ProgressFn progress = {});
			HttpResponse getRange(const std::string &url, int64_t first, int64_t last, std::function<bool()> cancel = {}); // bytes first..last (inclusive) into memory, expects 206
			// type, size and range support of a link without fetching the file; body holds at most its first 64 KiB, size -1 = unknown
			HttpResponse probe(const std::string &url, int64_t *size, bool *ranges);
			HttpResponse postForm(const std::string &url, const Form &form, const Headers &headers = {});
			HttpResponse postMultipart(const std::string &url, const std::vector<MultipartField> &fields, const Headers &headers = {}, ProgressFn progress = {});
			void setCookie(const std::string &domain, const std::string &name, const std::string &value);
			static std::string escape(const std::string &s);

		private:
			struct Impl;
			std::unique_ptr<Impl> d;
	};
}
