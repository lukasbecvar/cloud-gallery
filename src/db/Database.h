#pragma once

#include "core/Types.h"
#include <condition_variable>
#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

struct sqlite3;

namespace cg
{
	namespace HostStatus
	{
		inline const std::string Pending = "pending";
		inline const std::string Uploading = "uploading";
		inline const std::string Ok = "ok";
		inline const std::string Failed = "failed";
		inline const std::string Skipped = "skipped";
	}

	struct GalleryRow
	{
		std::string id;
		std::string name;
		int64_t createdAt = 0;
		int64_t updatedAt = 0;
		std::string coverImageId;
		int position = 0;
		int imageCount = 0;
		int videoCount = 0;
		int pendingCount = 0;
		int failedCount = 0;
		int warningCount = 0;
	};

	struct GalleryHostRow
	{
		std::string galleryId;
		std::string hostId;
		std::string galleryUrl;
		std::string editUrl;
		Json extra = Json::object();
		bool created() const { return !extra.empty(); }
	};

	struct ImageRow
	{
		std::string id;
		std::string galleryId;
		int position = 0;
		std::string originalFilename;
		std::string sha256;
		std::string mime;
		int width = 0;
		int height = 0;
		int64_t sizeBytes = 0;
		int64_t createdAt = 0;
		std::string stagedPath;
		std::string encKey;
	};

	struct ImageHostRow
	{
		std::string imageId;
		std::string hostId;
		std::string imageUrl;
		std::string thumbUrl;
		std::string pageUrl;
		std::string deleteUrl;
		Json extra = Json::object();
		std::string status = HostStatus::Pending;
		std::string error;
		int attempts = 0;
		int64_t nextAttemptAt = 0;
		std::string variantSha;
		std::string variantPath;
		int tooLarge = 0;
	};

	struct MediaPart
	{
		std::string id;
		std::string imageId;
		int partIndex = 0;
		int64_t offsetBytes = 0;
		int64_t sizeBytes = 0;
		std::string sha256;
	};

	struct PartHostRow
	{
		std::string partId;
		std::string hostId;
		std::string url;
		std::string pageUrl;
		Json extra = Json::object();
		std::string status = HostStatus::Pending;
		std::string error;
		int attempts = 0;
		int64_t nextAttemptAt = 0;
	};

	struct QueueJob
	{
		int64_t rowid = 0;
		ImageHostRow row;
		std::string galleryId;
		ImageRow image;
	};

	struct WaitingUpload
	{
		std::string imageId, filename, mime;
		std::vector<std::string> hosts;
		int copies = 0;
	};

	struct StatusCounts
	{
		int pending = 0;
		int failed = 0;
		int warning = 0;
	};

	struct ImportStats
	{
		int galleriesAdded = 0;
		int galleriesUpdated = 0;
		int imagesAdded = 0;
		int linksAdded = 0;
	};

	class Database
	{
		public:
			static constexpr int kSchemaVersion = 8;
			static constexpr int kMinPhotoCopies = 2;
			static constexpr int kExportVersion = 3;
			Database() = default;
			~Database();
			Database(const Database &) = delete;
			Database &operator=(const Database &) = delete;
			bool open(const std::string &path, std::string *error);
			int upgradedFrom() const { return m_upgradedFrom; } // schema version before the migration, -1 = current, 0 = new
			std::vector<GalleryRow> galleries() const;
			std::optional<GalleryRow> gallery(const std::string &id) const;
			GalleryRow createGallery(const std::string &name, const std::vector<std::string> &hostIds);
			void renameGallery(const std::string &id, const std::string &name);
			void deleteGallery(const std::string &id);
			void setCover(const std::string &galleryId, const std::string &imageId);
			void setGalleryOrder(const std::vector<std::string> &ids);
			std::vector<std::string> galleryHostIds(const std::string &galleryId) const;
			std::vector<GalleryHostRow> galleryHosts(const std::string &galleryId) const;
			std::vector<std::string> storedHosts(const std::string &galleryId) const;
			bool hasFailedUploads(const std::string &galleryId) const;
			std::optional<GalleryHostRow> galleryHost(const std::string &galleryId, const std::string &hostId) const;
			void saveGalleryHost(const GalleryHostRow &row);

			int setImageHostEnabled(const std::string &hostId, bool enabled);
			std::string newestLink(const std::string &hostId) const;
			int dropOpenCopies(const std::string &storage, bool videos);
			int dropOpenParts(const std::string &note);
			std::vector<ImageRow> images(const std::string &galleryId) const;
			std::vector<ImageRow> allImages() const;
			std::optional<ImageRow> image(const std::string &id) const;
			std::vector<ImageRow> imagesWithSha(const std::string &sha256) const;
			void insertImage(ImageRow &row, const std::vector<std::string> &hostIds);
			void insertImages(std::vector<ImageRow> &rows, const std::vector<std::string> &hostIds);
			void insertVideo(ImageRow &row, std::vector<MediaPart> parts, const std::vector<std::string> &hostIds = {kVideoHostId});
			void removeImage(const std::string &id);
			void renameImage(const std::string &id, const std::string &filename);
			int moveImages(const std::vector<std::string> &ids, const std::string &galleryId);
			void setImageOrder(const std::string &galleryId, const std::vector<std::string> &ids);
		void setImagePosition(const std::string &id, int position);
			void clearStaged(const std::string &imageId);
			std::vector<ImageHostRow> imageHosts(const std::string &imageId) const;
			std::map<std::string, std::vector<ImageHostRow>> imageHostsForGallery(const std::string &galleryId) const;
			std::vector<ImageHostRow> allImageHosts() const;
			bool ensureImageHost(const std::string &imageId, const std::string &hostId);
			void saveImageHost(const ImageHostRow &row);
			std::vector<MediaPart> mediaParts(const std::string &imageId) const;
			std::optional<MediaPart> mediaPart(const std::string &partId) const;
			void insertMediaParts(const std::vector<MediaPart> &parts);
			std::vector<PartHostRow> partHosts(const std::string &partId) const;
			std::vector<PartHostRow> partHostsForImage(const std::string &imageId) const;
			void addPartHost(const std::string &partId, const std::string &hostId);
			void savePartHost(const PartHostRow &row);
			std::vector<PartHostRow> openPartJobs() const;
			std::vector<QueueJob> queueJobs() const;
			std::vector<WaitingUpload> waitingUploads(int limit) const;
			int cancelUploads(const std::string &imageId, const std::string &error);

			std::vector<QueueJob> dueJobs(const std::string &hostId, int64_t now, int limit, int64_t afterRowid = 0, const std::vector<std::string> &skipGalleries = {}) const;
			int64_t nextRetryAt(const std::string &hostId, int64_t now) const;
			int failJobsOfOtherHosts(const std::vector<std::string> &photoHosts, const std::string &error);
			StatusCounts statusCounts(int minPhotoCopies) const;
			int64_t changeCount() const;
			void resetInterrupted();
			int retryFailed(const std::string &galleryId = {});
			int clearFailed();
			Json exportData(bool includeSecrets, int *imageCount = nullptr) const;
			bool importData(const Json &data, ImportStats *stats, std::string *error);
			sqlite3 *handle() const { return m_db; }

		private:
			bool migrate(std::string *error);
			void touchGallery(const std::string &galleryId);
			bool exec(const char *sql) const;
			void startCheckpointer(const std::string &path);
			void stopCheckpointer();
			sqlite3 *m_db = nullptr;
			int m_upgradedFrom = -1;
			// WAL checkpoints on their own thread, they froze the UI on a busy disk
			std::thread m_checkpointer;
			std::mutex m_cpMutex;
			std::condition_variable m_cpCv;
			bool m_cpStop = false;
	};
}
