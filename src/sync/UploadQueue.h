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
			static constexpr int kMaxRestores = 2;

			struct Active
			{
				std::string imageId, hostId, galleryId, filename;
				std::shared_ptr<std::atomic<int64_t>> sent, total;
				std::shared_ptr<std::atomic<bool>> cancel = std::make_shared<std::atomic<bool>>(false);
				std::string key;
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
			void setPaused(bool paused) { m_paused = paused; m_dirty = true; }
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
			void setEncryptStorages(bool on) { m_encryptStorages = on; }
			void recheckStaged();
			// true when the image no longer needs an older copy on this host
			static bool replacementStored(const Database &db, const std::string &imageId, const std::string &hostId);
			bool paused() const { return m_paused; }
			void tick();
			std::vector<Active> active() const;
			static inline const std::string kCancelled = "Cancelled – not uploaded";
			void cancel(const std::string &activeKey);
			void cancelImage(const std::string &imageId);
			void cancelAll();
			double progress(const std::string &imageId, const std::string &hostId) const;
			double partProgress(const std::string &partId, const std::string &hostId) const;
			int restoringCount() const { return int(m_restoring.size()); }
			int restoreBacklog() const { return int(m_restoreBacklog.size()); }
			const std::deque<ImageRow> &restoreQueue() const { return m_restoreBacklog; }
			void dropRestore(const std::string &imageId);
			bool busy() const { return m_dirty || !m_active.empty() || !m_creating.empty() || !m_compressing.empty() || !m_restoring.empty() || !m_restoreBacklog.empty(); }
			void restoreCache(const ImageRow &img, bool verify = false);
			int verifyingLeft() const { return int(m_verifyIds.size()); }
			std::function<void(const ImageRow &)> onImageComplete;
			std::function<void(const std::string &galleryId, const std::string &imageId)> onImageChanged;
			std::function<void(const std::string &galleryId)> onGalleryChanged;
			std::function<void(const std::string &file, const std::string &host, const std::string &error)> onFailed;
			std::function<std::string(const std::string &sha256)> cachedOriginal;
			std::function<bool(const std::string &imageId, std::string *error)> restoreSource;
			std::function<bool(const std::string &imageId, std::string *error)> restoreBest;
			std::function<std::vector<GoneCopy>(const std::string &imageId)> verifyCopies;
			std::function<void(const ImageRow &img, const std::vector<GoneCopy> &gone)> onCopiesGone;
			std::function<void()> onVerifyDone;
			std::function<std::string(const std::string &imageId, std::string *error)> bestCopy;
			std::function<std::optional<bool>(const std::string &url, const std::string &key, const std::string &sha256)> checkEncrypted;
			std::string workDir;

		private:
			void schedule();
			void scheduleVideo();
			void scheduleStorage(const std::string &hostId);
			void startStorageJob(ImageHostRow job, const ImageRow &img, const std::string &source, const StoredCopy &remote);
			StoredCopy storedCopy(const std::string &imageId, const std::string &except = {}) const;
			bool saturated() const;
			int maxPerHost(const std::string &hostId) const;
			void startJob(ImageHostRow job, const ImageRow &img, const std::optional<GalleryHostRow> &gh);
			void restoreSourceFor(ImageHostRow job, const ImageRow &img);
			void drainRestoreBacklog();
			bool useBestCopy(const std::string &imageId, const std::string &sha);
			void startPartJob(PartHostRow job, const ImageRow &img, const MediaPart &part, const std::string &source, const StoredCopy &remote);
			void createRemoteGallery(const std::string &galleryId, const std::string &hostId);
			void finishJob(const std::string &key);
			void failGalleryJobs(const std::string &galleryId, const std::string &hostId, const std::string &error);
			void ensureMinCopies(const std::string &imageId);
			void compressFor(ImageHostRow row, const ImageRow &img);
			void convertFormatFor(ImageHostRow row, const ImageRow &img, const std::string &key);
			void maybeComplete(const std::string &imageId);
			bool belowMinCopies(const std::string &imageId) const;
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
			int m_perHostLimit = 0;
			int64_t m_pauseMs = 0;
			bool m_uniquePhotos = false;
			bool m_uniqueVideos = false;
			bool m_encryptStorages = false;
			std::map<std::string, int64_t> m_hostReadyAt;
			bool hostResting(const std::string &hostId, int64_t now);
			void rest(const std::string &hostId, int64_t from);
			int64_t m_nextWake = 0;
			int64_t m_lastSchedule = 0;
			std::map<std::string, Active> m_active;
			std::map<std::string, int> m_activePerHost;
			std::map<std::string, int> m_activePerGalleryHost;
			std::set<std::string> m_creating;
			std::set<std::string> m_compressing;
			std::set<std::string> m_restoring;
			std::deque<ImageRow> m_restoreBacklog;
			std::set<std::string> m_backlogIds;
			std::set<std::string> m_verifyIds;
			std::map<std::string, int> m_galleryAttempts;
			std::map<std::string, int64_t> m_galleryRetryAt;
			std::map<std::string, int64_t> m_learnedLimit;
			ThreadPool m_pool{6, false, true};
	};
}
