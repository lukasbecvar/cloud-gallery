#pragma once

#include "db/Database.h"
#include "net/Http.h"
#include "sync/RemoteVideo.h"
#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace cg
{
	class ImageLoader;
	class ProviderRegistry;

	struct VideoCheckJob
	{
		struct Part
		{
			std::string partId, url;
			int64_t offset = 0, size = 0;
		};
		ImageRow image;
		std::vector<Part> parts;
		std::string localPath;
		std::vector<StoredCopy> stored;
		bool catbox = true; // switched on, missing parts go there again
		bool streamable = false;
		bool download = false;
	};

	struct VideoCheckResult
	{
		struct Part
		{
			std::string partId, url, problem;
		};
		std::vector<Part> present, gone;
		std::vector<StoredCopy> storedPresent, storedGone;
		int unknown = 0;
		bool hostDown = false;
		bool posterAdded = false;
		std::string posterError;
	};

	using ProbeUrl = std::function<HttpResponse(const std::string &url, int64_t *size, bool *ranges)>;
	VideoCheckJob makeVideoCheck(const Database &db, const ImageLoader &loader, const ImageRow &img, bool catbox = true, const ProviderRegistry *storages = nullptr);
	// worker only, no DB access
	VideoCheckResult runVideoCheck(const VideoCheckJob &job, ImageLoader &loader, const std::atomic<bool> &cancelled, ProbeUrl probe = {}, RemotePartsSource::Fetch fetch = {}, const ProviderRegistry *storages = nullptr);
	// the missing parts can be read from this computer or from a storage
	bool canRestoreParts(const VideoCheckJob &job, const VideoCheckResult &result);
	bool canDownload(const VideoCheckJob &job, const VideoCheckResult &result);
	bool applyVideoCheck(Database &db, const VideoCheckJob &job, const VideoCheckResult &result);
}
