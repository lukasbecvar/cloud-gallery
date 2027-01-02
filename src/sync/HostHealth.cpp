#include "sync/HostHealth.h"
#include "core/Util.h"
#include "hosts/Storage.h"
#include "net/Http.h"
#include <chrono>
#include <thread>

namespace cg
{
	namespace
	{
		// empty when the address answers, any answer but a server error will do
		std::string failureOf(const std::string &url, int retryMs)
		{
			HttpSession http;
			std::string error;
			for (int attempt = 0; attempt < 2; ++attempt)
			{
				if (attempt > 0)
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(retryMs));
				}
				int64_t size = -1;
				bool ranges = false;
				const HttpResponse r = http.probe(url, &size, &ranges);
				if (!r.networkFailed() && r.status < 500 && r.status != 429)
				{
					return {};
				}
				error = r.networkFailed() ? r.error : r.status == 429 ? "too many requests, HTTP 429" : "HTTP " + std::to_string(r.status);
			}
			return error;
		}
	}

	HostHealth checkHost(HostProvider &host, const std::string &uploadUrl, const std::string &fileUrl, int retryMs)
	{
		HostHealth h;
		const int64_t started = nowMs();
		if (auto *storage = dynamic_cast<StorageProvider *>(&host))
		{
			h.state = HostHealth::State::Live;
			try
			{
				storage->ping();
			}
			catch (const HostError &e)
			{
				h.state = HostHealth::State::Down;
				h.detail = e.message();
			}
			h.ms = int(nowMs() - started);
		}
		else
		{
			const std::string upload = failureOf(uploadUrl, retryMs);
			h.ms = int(nowMs() - started);
			const std::string file = fileUrl.empty() ? std::string() : failureOf(fileUrl, retryMs);
			if (upload.empty() && file.empty())
			{
				h.state = HostHealth::State::Live;
			}
			else if (!upload.empty() && (fileUrl.empty() || !file.empty()))
			{
				h.state = HostHealth::State::Down;
				h.detail = "Does not answer: " + upload;
			}
			else
			{
				h.state = HostHealth::State::Problem;
				h.detail = upload.empty() ? "Uploads answer, stored files cannot be read: " + file : "Stored files can be read, uploads do not answer: " + upload;
			}
		}
		h.at = nowMs();
		return h;
	}
}
