#pragma once

#include "core/Tasks.h"
#include "media/Image.h"
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace cg
{
    class HttpSession;
    struct ImageSource
    {
        std::string sha256;
        std::string stagedPath;
        bool isVideo = false;
        int width = 0, height = 0; // of the original: a host copy with other bytes but these dimensions is a re-encoded full-size copy
        struct Url
        {
            std::string hostId, url, sha256;
            bool fullSize = false; // the original or a re-encoded copy of the same dimensions (not a compressed one)
        };
        std::vector<Url> urls;
    };

    class ImageLoader
    {
        public:
            static inline const std::string kOriginalGone = "the exact original is not on any host any more"; // ensureCached() error that will not change by retrying
            using Done = std::function<void(Bitmap bmp, std::string error)>;
            ImageLoader(std::string cacheDir, int64_t limitBytes);
            ~ImageLoader();
            void setSource(const std::string &imageId, ImageSource src);
            void removeSource(const std::string &imageId);
            void setLimit(int64_t bytes);
            void setPosterDir(const std::string &dir); // video thumbnails live here, outside the cache: clearing the cache keeps them
            void removePosters(const std::string &sha256);
            bool hasPoster(const std::string &sha256) const;
            void savePoster(const std::string &sha256, const Bitmap &frame); // e.g. the first frame of a streamed video
            int64_t usage() const;
            int64_t usageOf(const std::set<std::string> &sha256s) const; // cached originals/copies with these checksums
            // removes cached files: with `only` empty every file, otherwise the files of those checksums; files of `keep` stay. Returns the files removed. Thread-safe.
            int clearCache(const std::set<std::string> &only = {}, const std::set<std::string> &keep = {});
            // Moves a finished upload into the cache (the source is gone afterwards). On the same disk a rename,
            // done at once; across disks a copy on a worker. done (main thread) runs when the file is in the cache.
            void adoptFile(const std::string &sha256, const std::string &path, std::function<void()> done = {});
            void requestTrim(); // at most one cache trim waits at a time
            void load(const std::string &imageId, int maxSide, bool thumb, Done done);
            void cancelPending() { m_pool.clearPending(); }
            bool downloading(const std::string &imageId) const; // a worker is fetching this image from a host right now (thread-safe)
            int downloadingCount() const; // images being fetched from hosts right now (thread-safe)
            // a host serves a re-encoded full-size copy instead of the original bytes (e.g. Imgbox for large files); called on a worker thread
            std::function<void(const std::string &imageId, const std::string &hostId, const std::string &sha256)> onModifiedCopy;
            Bytes originalBytes(const std::string &imageId, std::string *error);
            bool ensureCached(const std::string &imageId, std::string *error = nullptr); // restore without reading the whole original into caller memory
            bool cacheBest(const std::string &imageId, std::string *error = nullptr); // cache the original, else a full-size copy; never a compressed one (Sync)
            std::string bestCopy(const std::string &imageId, std::string *error = nullptr); // checksum of the best cached copy of any kind, fetched if needed; empty if none
            // Sync: downloads every host copy and returns the ones that are gone (HTTP 404/410, or other image data such as
            // a "removed" placeholder). A copy that cannot be reached right now is not reported. Copies that match are
            // put into the cache when it has no better one. Runs on a worker thread.
            std::vector<GoneCopy> verifyCopies(const std::string &imageId);

        private:
            // the best copy there is: the original, then a full-size copy, then compressed ones (skipped with fullSizeOnly); gotSha: checksum of what was returned
            Bytes obtainBytes(const std::string &imageId, std::string *error, bool *originalGone = nullptr, bool fullSizeOnly = false, std::string *gotSha = nullptr); // originalGone: every host with the original answered with other bytes
            Bytes download(const std::string &url, std::string *error);
            bool coolingDown(const std::string &host);

        public:
            void resetCooldowns();

        private:
            void coolDown(const std::string &host);
            void trim();

        public:
            std::string fullPath(const std::string &sha) const;

        private:
            std::string thumbPath(const std::string &sha, int side) const;
            std::string posterPath(const std::string &sha, int side) const;
            std::string m_posterDir;
            std::shared_ptr<std::mutex> lockFor(const std::string &sha);
            std::string m_dir;
            std::atomic<int64_t> m_limit;
            std::atomic<bool> m_trimQueued{false};
            std::unique_ptr<HttpSession> m_http;
            mutable std::mutex m_mutex;
            std::map<std::string, ImageSource> m_sources;
            std::map<std::string, int64_t> m_cooldown;
            std::multiset<std::string> m_downloading;
            std::map<std::string, std::weak_ptr<std::mutex>> m_shaLocks;
            std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
            ThreadPool m_pool{4, true, true}; // low priority: decoding must not take the CPU from the UI thread
    };
}
