#pragma once

#include <string>
#include <vector>

namespace cg
{
	struct Settings
	{
			static constexpr int kMinHosts = 2;
			static constexpr int kCacheMinMb = 100;
			static constexpr int kCacheMaxMb = 200 * 1024;
			std::vector<std::string> hostOrder; // photo hosts in priority order, videos always go to Catbox
			std::vector<std::string> enabledHosts; // new photo uploads, >= kMinHosts
			int cacheLimitMb = 5 * 1024; // kCacheMinMb … kCacheMaxMb
			bool darkTheme = true;
			bool stripMetadata = true;
			bool adultContent = false;
			bool imageDock = true; // thumbnail strip in the viewer
			bool uploadsPaused = false;
			bool videoCache = false; // false: videos only streamed, never cached
			int uploadSpeedKBs = 0; // total upload limit in KB/s, 0 = unlimited
			int uploadsPerHost = 1; // per host 1 … 2, Catbox always 1
			int uploadPauseSec = 2; // pause between uploads on a host, 0 … 30 s
			bool uniquePhotoUploads = false; // every photo upload gets its own bytes (addUniqueMarker)
			bool uniqueVideoUploads = false; // every video part upload gets its own bytes (appendPartMarker)
			int thumbSize = 200; // 120 … 360
			std::string gallerySort = "name"; // custom | oldest | newest | updated | name
			std::string imageSort = "name"; // inside a gallery: custom | oldest | newest | name | size | random
			std::string allImageSort = "name"; // all images view, same modes, kept separately
			std::string viewMode = "list"; // grid | list
			int textScale = 100; // percent, 90 … 130
			std::string lastDir;
			int windowW = 1280, windowH = 820;
			bool windowMaximized = false;
			void load(const std::string &path, const std::vector<std::string> &photoHosts); // drops hosts that are not photo hosts
			bool save() const;
			std::vector<std::string> enabledInOrder() const;
			bool setHostEnabled(const std::string &id, bool enabled); // false if it would drop below kMinHosts
			void moveHost(const std::string &id, int delta);

		private:
			std::string m_path;
	};
}
