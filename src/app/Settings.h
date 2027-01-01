#pragma once

#include "core/Types.h"
#include <string>
#include <vector>

namespace cg
{
	struct Settings
	{
			static constexpr int kMinHosts = 2;
			static constexpr int kMinVideoHosts = 1;
			static constexpr int kCacheMinMb = 100;
			static constexpr int kCacheMaxMb = 200 * 1024;
			std::vector<std::string> hostOrder;
			std::vector<std::string> enabledHosts;
			std::vector<std::string> videoHostOrder;
			std::vector<std::string> enabledVideoHosts;
			int cacheLimitMb = 20 * 1024;
			bool darkTheme = true;
			bool stripMetadata = true;
			bool adultContent = false;
			bool encryptPhotos = false;
			bool imageDock = true;
			bool uploadsPaused = false;
			bool videoCache = false;
			int uploadSpeedKBs = 0; // KB/s, 0 = unlimited
			int uploadsPerHost = 2;
			int uploadPauseSec = 1; // 0 … 30 s
			bool uniquePhotoUploads = false;
			bool uniqueVideoUploads = false;
			int thumbSize = 120;
			std::string gallerySort = "name"; // custom | oldest | newest | updated | name
			std::string imageSort = "name"; // custom | oldest | newest | name | size | random
			std::string allImageSort = "name";
			std::string viewMode = "list"; // grid | list
			int textScale = 120;
			std::string lastDir;
			int windowW = 1280, windowH = 820;
			bool windowMaximized = false;
			void load(const std::string &path, const std::vector<std::string> &photoHosts, const std::vector<std::string> &videoHosts = {kVideoHostId});
			bool save() const;
			std::vector<std::string> enabledInOrder() const;
			bool setHostEnabled(const std::string &id, bool enabled);
			bool setVideoHostEnabled(const std::string &id, bool enabled);
			void moveHost(const std::string &id, int delta);

		private:
			std::string m_path;
	};
}
