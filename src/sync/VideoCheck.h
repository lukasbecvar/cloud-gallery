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
		int unknown = 0;
		bool hostDown = false;
		bool posterAdded = false;
		std::string posterError;
	};

	using ProbeUrl = std::function<HttpResponse(const std::string &url, int64_t *size, bool *ranges)>;
	VideoCheckJob makeVideoCheck(const Database &db, const ImageLoader &loader, const ImageRow &img);
	// worker only, no DB access
	VideoCheckResult runVideoCheck(const VideoCheckJob &job, ImageLoader &loader, const std::atomic<bool> &cancelled, ProbeUrl probe = {}, RemotePartsSource::Fetch fetch = {});
	bool canDownload(const VideoCheckJob &job, const VideoCheckResult &result);
	bool applyVideoCheck(Database &db, const VideoCheckJob &job, const VideoCheckResult &result);
}
