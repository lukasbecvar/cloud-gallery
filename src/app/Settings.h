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
			bool encryptPhotos = false; // everything but Catbox
			std::vector<std::string> storagePhotos; // storages switched on for photos
			std::string b2KeyId, b2Key;
			std::string bunnyZone, bunnyHost = "storage.bunnycdn.com", bunnyKey;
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
			// what an export carries: no window, folder or pause state, access data only with secrets
			Json portable(bool secrets) const;
			// false when nothing in it can be used, values missing in it stay as they are
			bool applyPortable(const Json &j);
			std::vector<std::string> enabledInOrder() const;
			bool storageReady(const std::string &id) const;
			bool storageWanted(const std::string &id, bool videos) const;
			std::vector<std::string> activePhotoStorages() const;
			// a host without its key counts as off, Catbox steps in when nothing is left
			std::vector<std::string> activeVideoHosts() const;
			bool videoHostOn(const std::string &id) const;
			bool setHostEnabled(const std::string &id, bool enabled);
			bool setVideoHostEnabled(const std::string &id, bool enabled);
			void moveHost(const std::string &id, int delta);

		private:
			Json toJson() const;
			void read(const Json &j);
			size_t normalize();
			std::string m_path;
			std::vector<std::string> m_known, m_knownVideo;
	};
}
