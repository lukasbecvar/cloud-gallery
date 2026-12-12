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
		int width = 0, height = 0; // of the original, same dimensions with other bytes = re-encoded full-size copy
		struct Url
		{
			std::string hostId, url, sha256;
			bool fullSize = false; // original or a re-encoded copy of the same dimensions
		};
		std::vector<Url> urls;
	};

	class ImageLoader
	{
		public:
			static inline const std::string kOriginalGone = "the exact original is not on any host any more"; // ensureCached() error that retrying will not change
			using Done = std::function<void(Bitmap bmp, std::string error)>;
			ImageLoader(std::string cacheDir, int64_t limitBytes);
			~ImageLoader();
			void setSource(const std::string &imageId, ImageSource src);
			void removeSource(const std::string &imageId);
			void setLimit(int64_t bytes);
			void setPosterDir(const std::string &dir); // video thumbnails outside the cache, clearing it keeps them
			void removePosters(const std::string &sha256);
			bool hasPoster(const std::string &sha256) const;
			void savePoster(const std::string &sha256, const Bitmap &frame); // e.g. first frame of a streamed video
			int64_t usage() const;
			int64_t usageOf(const std::set<std::string> &sha256s) const; // cached files with these checksums

			/**
			  removes cached files, returns how many, thread-safe
			   only: checksums to remove, empty = every file
			   keep: checksums that stay
			 */
			int clearCache(const std::set<std::string> &only = {}, const std::set<std::string> &keep = {});

			/**
			  moves a finished upload into the cache, the source is gone afterwards
			   same disk: rename, done at once
			   other disk: copy on a worker
			   done: runs on the main thread once cached
			 */
			void adoptFile(const std::string &sha256, const std::string &path, std::function<void()> done = {});
			void requestTrim(); // at most one cache trim waits
			void noteAdded(int64_t bytes); // a file came into the cache, trims only once the running total passes the limit
			void load(const std::string &imageId, int maxSide, bool thumb, Done done);
			void cancelPending(); // drops waiting loads, a waiting cache trim stays
			bool downloading(const std::string &imageId) const; // a worker fetches this image from a host now, thread-safe
			int downloadingCount() const; // images fetched from hosts now, thread-safe
			// host serves a re-encoded full-size copy instead of the original, worker thread
			std::function<void(const std::string &imageId, const std::string &hostId, const std::string &sha256)> onModifiedCopy;
			Bytes originalBytes(const std::string &imageId, std::string *error);
			bool ensureCached(const std::string &imageId, std::string *error = nullptr); // restore without loading the whole original into memory
			bool cacheBest(const std::string &imageId, std::string *error = nullptr); // original, else a full-size copy, never compressed (sync)
			std::string bestCopy(const std::string &imageId, std::string *error = nullptr); // checksum of the best cached copy, fetched if needed, empty if none

			/**
			  sync: downloads every host copy, returns the gone ones, worker thread
			   gone: HTTP 404/410 or other image data ("removed" placeholder)
			   unreachable: not reported
			   matching: cached when the cache has nothing better
			 */
			std::vector<GoneCopy> verifyCopies(const std::string &imageId);

		private:
			/**
			  best copy there is: original, full-size copy, compressed copies
			   fullSizeOnly: skip compressed copies
			   gotSha: checksum of what was returned
			 */
			Bytes obtainBytes(const std::string &imageId, std::string *error, bool *originalGone = nullptr, bool fullSizeOnly = false, std::string *gotSha = nullptr); // every host with the original answered with other bytes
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
			std::atomic<int64_t> m_usageEstimate{-1}; // bytes in full/ as of the last trim plus files added since, -1 = unknown
			std::unique_ptr<HttpSession> m_http;
			mutable std::mutex m_mutex;
			std::map<std::string, ImageSource> m_sources;
			std::map<std::string, int64_t> m_cooldown;
			std::multiset<std::string> m_downloading;
			std::map<std::string, std::weak_ptr<std::mutex>> m_shaLocks;
			std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
			ThreadPool m_pool{4, true, true}; // low priority, decoding must not take the CPU from the UI thread
	};
}
