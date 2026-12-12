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
		int complete = 0; // already on every supported host
		int queued = 0; // newly queued or retried copies
		int alreadyPending = 0;
		int retried = 0;
		int skipped = 0; // skipped copies left alone, enough other copies
		int failed = 0; // failures found while checking, UploadQueue appends upload failures
		std::vector<SyncFailure> failures;
	};

	class SyncService
	{
		public:
			SyncService(Database &db, ProviderRegistry &registry, ImageLoader &loader, UploadQueue &queue): m_db(db), m_registry(registry), m_loader(loader), m_queue(queue) {}
			void setPhotoHosts(std::vector<std::string> hosts) { m_photoHosts = std::move(hosts); } // targets for missing copies, empty = every photo host
			SyncReport checkAndQueue(); // scan every media, add or retry missing copies, wake the uploader
			SyncReport queueUnderReplicated(); // photos below UploadQueue::kMinCopies only, no cache restore
			static bool retryableFailure(const std::string &error); // permanent provider errors are not hammered

		private:
			void checkPhoto(const ImageRow &img, const std::vector<std::string> &photoHosts, SyncReport &report);
			void checkVideo(const ImageRow &img, SyncReport &report);
			void finish(const char *what, const SyncReport &report);
			std::vector<std::string> targetHosts() const;
			bool linkOnly(const std::string &imageId) const; // added from a link with "keep at the link"

			Database &m_db;
			ProviderRegistry &m_registry;
			ImageLoader &m_loader;
			UploadQueue &m_queue;
			std::vector<std::string> m_photoHosts;
	};
}
