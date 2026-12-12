#pragma once

#include "core/Tasks.h"
#include "db/Database.h"
#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace cg
{
	class ProviderRegistry;
	class UploadQueue
	{
		public:
			static constexpr int kMaxPerHost = 2;
			static constexpr int kMaxAttempts = 6;
			static constexpr int kMinCopies = Database::kMinPhotoCopies;
			static constexpr int kMaxCompressions = 6;
			static constexpr int64_t kScheduleIntervalMs = 150;
			static constexpr int kMaxRestores = 2; // parallel original downloads, sync would fetch the whole library at once

			struct Active
			{
				std::string imageId, hostId, galleryId, filename;
				std::shared_ptr<std::atomic<int64_t>> sent, total;
				std::shared_ptr<std::atomic<bool>> cancel = std::make_shared<std::atomic<bool>>(false); // the user stopped it, the request aborts
				std::string key; // for cancel()
				double progress() const
				{
					const int64_t t = *total;
					return t > 0 ? double(*sent) / double(t) : 0.0;
				}
			};

			UploadQueue(Database &db, ProviderRegistry &registry);
			~UploadQueue();
			void start();
			void kick() { m_dirty = true; }
			void setPaused(bool paused) { m_paused = paused; m_dirty = true; } // paused: running uploads finish, no new ones start
			// perHost: uploads per host (provider capped), pauseSec: wait between uploads on a host
			void setPacing(int perHost, int pauseSec)
			{
				m_perHostLimit = perHost;
				m_pauseMs = int64_t(pauseSec) * 1000;
				m_dirty = true;
			}
			void setUniqueUploads(bool photos, bool videos)
			{
				m_uniquePhotos = photos;
				m_uniqueVideos = videos;
			}
			bool paused() const { return m_paused; }
			void tick();
			std::vector<Active> active() const;
			static inline const std::string kCancelled = "Cancelled – not uploaded"; // error of copies the user took out of the queue
			void cancel(const std::string &activeKey); // stops one running upload, its copy is marked cancelled
			void cancelImage(const std::string &imageId); // running and waiting uploads of one photo or video
			void cancelAll(); // every running and waiting upload
			double progress(const std::string &imageId, const std::string &hostId) const;
			double partProgress(const std::string &partId, const std::string &hostId) const;
			int restoringCount() const { return int(m_restoring.size()); } // originals downloaded for upload
			int restoreBacklog() const { return int(m_restoreBacklog.size()); } // cache restores waiting for a slot
			const std::deque<ImageRow> &restoreQueue() const { return m_restoreBacklog; }
			void dropRestore(const std::string &imageId); // a waiting cache restore, empty = all of them
			bool busy() const { return m_dirty || !m_active.empty() || !m_creating.empty() || !m_compressing.empty() || !m_restoring.empty() || !m_restoreBacklog.empty(); }
			void restoreCache(const ImageRow &img, bool verify = false); // async cache restore even without pending uploads, verify: check every host copy first
			int verifyingLeft() const { return int(m_verifyIds.size()); } // photos whose host copies sync still checks
			std::function<void(const ImageRow &)> onImageComplete;
			std::function<void(const std::string &galleryId, const std::string &imageId)> onImageChanged;
			std::function<void(const std::string &galleryId)> onGalleryChanged;
			std::function<void(const std::string &file, const std::string &host, const std::string &error)> onFailed;
			std::function<std::string(const std::string &sha256)> cachedOriginal;
			std::function<bool(const std::string &imageId, std::string *error)> restoreSource; // async cache restore of the exact original
			std::function<bool(const std::string &imageId, std::string *error)> restoreBest; // sync: original or full-size copy, never compressed
			std::function<std::vector<GoneCopy>(const std::string &imageId)> verifyCopies; // sync: host copies that are gone, worker thread
			std::function<void(const ImageRow &img, const std::vector<GoneCopy> &gone)> onCopiesGone; // main thread
			std::function<void()> onVerifyDone; // main thread, the last photo of a sync was checked
			std::function<std::string(const std::string &imageId, std::string *error)> bestCopy; // checksum of the best cached copy when the original is gone
			std::string workDir;

		private:
			void schedule();
			void scheduleVideo();
			bool saturated() const;
			int maxPerHost(const std::string &hostId) const;
			void startJob(ImageHostRow job, const ImageRow &img, const std::optional<GalleryHostRow> &gh);
			void restoreSourceFor(ImageHostRow job, const ImageRow &img);
			void drainRestoreBacklog();
			bool useBestCopy(const std::string &imageId, const std::string &sha);
			void startPartJob(PartHostRow job, const ImageRow &img, const MediaPart &part, const std::string &source);
			void createRemoteGallery(const std::string &galleryId, const std::string &hostId);
			void finishJob(const std::string &key);
			void failGalleryJobs(const std::string &galleryId, const std::string &hostId, const std::string &error);
			void ensureMinCopies(const std::string &imageId);
			void compressFor(ImageHostRow row, const ImageRow &img);
			void convertFormatFor(ImageHostRow row, const ImageRow &img, const std::string &key);
			void maybeComplete(const std::string &imageId);
			bool belowMinCopies(const std::string &imageId) const; // stored + still queued < kMinCopies
			int64_t effectiveLimit(const std::string &hostId) const;
			std::string sourcePath(const ImageRow &img) const;
			std::string uploadPath(const ImageHostRow &job, const ImageRow &img) const;
			static std::string key(const std::string &a, const std::string &b) { return a + "|" + b; }
			void changed(const std::string &galleryId, const std::string &imageId)
			{
				if (onImageChanged)
				{
					onImageChanged(galleryId, imageId);
				}
			}

			Database &m_db;
			ProviderRegistry &m_registry;
			std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
			bool m_dirty = true;
			bool m_paused = false;
			int m_perHostLimit = 0; // 0 = provider limit
			int64_t m_pauseMs = 0; // pause on a host between uploads
			bool m_uniquePhotos = false; // unique marker before every photo upload
			bool m_uniqueVideos = false; // unique marker after every video part
			std::map<std::string, int64_t> m_hostReadyAt; // hostId -> no new upload before (ms)
			bool hostResting(const std::string &hostId, int64_t now); // in its pause, sets the wake-up time
			void rest(const std::string &hostId, int64_t from); // starts a host's pause
			int64_t m_nextWake = 0;
			int64_t m_lastSchedule = 0;
			std::map<std::string, Active> m_active;
			std::map<std::string, int> m_activePerHost;
			std::map<std::string, int> m_activePerGalleryHost;
			std::set<std::string> m_creating;
			std::set<std::string> m_compressing;
			std::set<std::string> m_restoring;
			std::deque<ImageRow> m_restoreBacklog; // sync cache restores waiting for a slot
			std::set<std::string> m_backlogIds;
			std::set<std::string> m_verifyIds; // restores that check the host copies too
			std::map<std::string, int> m_galleryAttempts;
			std::map<std::string, int64_t> m_galleryRetryAt;
			std::map<std::string, int64_t> m_learnedLimit;
			ThreadPool m_pool{6, false, true}; // low priority, compression and conversion run here too
	};
}
