#pragma once

#include <string>
#include <vector>

namespace cg
{
	class Database;
	class ImageLoader;
	struct ImageRow;
	class ProviderRegistry;
	class UploadQueue;

	struct SyncFailure
	{
		std::string imageId, filename, hostId, phase, error;
	};

	struct SyncReport
	{
		int checked = 0;
		int photos = 0;
		int videos = 0;
		int complete = 0;
		int queued = 0;
		int alreadyPending = 0;
		int retried = 0;
		int skipped = 0;
		int failed = 0;
		std::vector<SyncFailure> failures;
	};

	class SyncService
	{
		public:
			SyncService(Database &db, ProviderRegistry &registry, ImageLoader &loader, UploadQueue &queue): m_db(db), m_registry(registry), m_loader(loader), m_queue(queue) {}
			void setPhotoHosts(std::vector<std::string> hosts) { m_photoHosts = std::move(hosts); }
			void setCatbox(bool on) { m_catbox = on; }
			SyncReport checkAndQueue(const std::string &galleryId = {});
			SyncReport queueUnderReplicated();
			static bool retryableFailure(const std::string &error);

		private:
			void checkPhoto(const ImageRow &img, const std::vector<std::string> &photoHosts, SyncReport &report);
			void checkVideo(const ImageRow &img, SyncReport &report);
			void finish(const char *what, const SyncReport &report);
			std::vector<std::string> targetHosts() const;
			bool linkOnly(const std::string &imageId) const;

			Database &m_db;
			ProviderRegistry &m_registry;
			ImageLoader &m_loader;
			UploadQueue &m_queue;
			std::vector<std::string> m_photoHosts;
			bool m_catbox = true;
	};
}
