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
            std::vector<std::string> hostOrder; // all photo hosts, priority order (download order); video parts always go to Catbox
            std::vector<std::string> enabledHosts; // new photo uploads go to these (>= kMinHosts)
            int cacheLimitMb = 5 * 1024; // kCacheMinMb … kCacheMaxMb
            bool darkTheme = true;
            bool stripMetadata = true;
            bool adultContent = false;
            bool imageDock = true; // thumbnail strip at the bottom of the viewer
            bool uploadsPaused = false;
            bool videoCache = true; // false: videos are always streamed from Catbox and never kept in the cache
            int thumbSize = 200; // 120 … 360
            std::string gallerySort = "name"; // custom | oldest | newest | updated | name
            std::string imageSort = "name"; // inside a gallery: custom | oldest | newest | name | size | random
            std::string allImageSort = "name"; // "All images" view, same modes, kept separately
            std::string viewMode = "grid"; // grid | list
            std::string lastDir;
            int windowW = 1280, windowH = 820;
            bool windowMaximized = false;
            void load(const std::string &path, const std::vector<std::string> &photoHosts); // drops (and saves away) hosts that are not photo hosts
            bool save() const;
            std::vector<std::string> enabledInOrder() const;
            bool setHostEnabled(const std::string &id, bool enabled); // false if it would drop below kMinHosts
            void moveHost(const std::string &id, int delta);

        private:
            std::string m_path;
    };
}
