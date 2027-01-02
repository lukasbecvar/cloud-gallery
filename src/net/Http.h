#pragma once

#include "core/Types.h"
#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace cg
{
	struct HttpResponse
	{
		long status = 0;
		std::string body;
		std::string url;
		std::string contentType;
		std::string error;
		int64_t receivedBytes = 0;

		bool networkFailed() const { return status == 0; }
		bool ok() const { return status >= 200 && status < 300; }
	};

	using Headers = std::vector<std::pair<std::string, std::string>>;
	using Form = std::vector<std::pair<std::string, std::string>>;

	struct MultipartField
	{
		std::string name;
		std::string value;
		std::string filePath;
		std::string fileName;
		std::string contentType;
	};

	class HttpSession
	{
		public:
			static constexpr long kPageTimeoutMs = 30'000;
			static constexpr int64_t kMaxBodyBytes = 256 * 1024 * 1024;
			HttpSession();
			~HttpSession();
			HttpSession(const HttpSession &) = delete;
			HttpSession &operator=(const HttpSession &) = delete;
			static std::string userAgent();
			static void globalInit();
			static void setUploadLimit(int64_t bytesPerSec);
			static void abortAll();
			static void setThreadCancel(const std::atomic<bool> *flag);
			struct CancelScope
			{
				explicit CancelScope(const std::atomic<bool> *flag) { setThreadCancel(flag); }
				~CancelScope() { setThreadCancel(nullptr); }
				CancelScope(const CancelScope &) = delete;
				CancelScope &operator=(const CancelScope &) = delete;
			};
			HttpResponse get(const std::string &url, const Headers &headers = {}, long timeoutMs = kPageTimeoutMs);
			HttpResponse getToFile(const std::string &url, const std::string &path, const Headers &headers = {}, long timeoutMs = kPageTimeoutMs, std::function<bool()> cancel = {}, ProgressFn progress = {});
			HttpResponse getRange(const std::string &url, int64_t first, int64_t last, std::function<bool()> cancel = {}, const Headers &headers = {}); // bytes first..last (inclusive) into memory, expects 206
			HttpResponse probe(const std::string &url, int64_t *size, bool *ranges, const Headers &headers = {});
			HttpResponse postForm(const std::string &url, const Form &form, const Headers &headers = {});
			HttpResponse postBody(const std::string &url, const std::string &body, const Headers &headers = {});
			// fills at most size bytes, nullopt aborts the upload
			using BodySource = std::function<std::optional<size_t>(char *to, size_t size)>;
			HttpResponse putStream(const std::string &url, int64_t size, const BodySource &source, const Headers &headers, ProgressFn progress = {});
			HttpResponse del(const std::string &url, const Headers &headers);
			HttpResponse postFile(const std::string &url, const std::string &path, const Headers &headers, ProgressFn progress = {});
			HttpResponse postMultipart(const std::string &url, const std::vector<MultipartField> &fields, const Headers &headers = {}, ProgressFn progress = {});
			void setCookie(const std::string &domain, const std::string &name, const std::string &value);
			static std::string escape(const std::string &s);

		private:
			struct Impl;
			std::unique_ptr<Impl> d;
	};
}
