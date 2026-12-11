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
        int pendingCount = 0;
        int failedCount = 0;  // failed copies of items below their minimum copies (red)
        int warningCount = 0; // failed copies of items that still have them (a photo on 2 of 3 hosts: yellow)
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

    // one raw byte range of a split video. Parts are reassembled in partIndex order
    struct MediaPart
    {
        std::string id;
        std::string imageId;
        int partIndex = 0;
        int64_t offsetBytes = 0;
        int64_t sizeBytes = 0;
        std::string sha256;
    };

    // the Catbox copy of a MediaPart (hostId is always kVideoHostId)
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

    // an open upload job with the gallery of its image (lets the scheduler skip jobs without extra queries)
    struct QueueJob
    {
        int64_t rowid = 0; // image_hosts row (paging in dueJobs)
        ImageHostRow row;
        std::string galleryId;
        ImageRow image; // read in the same query: the scheduler runs often and needs it for every job
    };

    struct StatusCounts
    {
        int pending = 0; // pending + uploading
        int failed = 0;  // failed copies of items that end up below their minimum number of copies (problem)
        int warning = 0; // failed copies of items that still reach the minimum (e.g. a photo on 2 of 3 hosts)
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
            static constexpr int kSchemaVersion = 7;
            static constexpr int kMinPhotoCopies = 2; // same as UploadQueue::kMinCopies (galleries() splits failures with it)
            static constexpr int kExportVersion = 2;
            Database() = default;
            ~Database();
            Database(const Database &) = delete;
            Database &operator=(const Database &) = delete;
            bool open(const std::string &path, std::string *error);
            int upgradedFrom() const { return m_upgradedFrom; } // schema version before open() migrated it; -1 = was current, 0 = new database
            std::vector<GalleryRow> galleries() const;
            std::optional<GalleryRow> gallery(const std::string &id) const;
            GalleryRow createGallery(const std::string &name, const std::vector<std::string> &hostIds);
            void renameGallery(const std::string &id, const std::string &name);
            void deleteGallery(const std::string &id);
            void setCover(const std::string &galleryId, const std::string &imageId);
            void setGalleryOrder(const std::vector<std::string> &ids);
            std::vector<std::string> galleryHostIds(const std::string &galleryId) const;
            std::vector<GalleryHostRow> galleryHosts(const std::string &galleryId) const;
            std::optional<GalleryHostRow> galleryHost(const std::string &galleryId, const std::string &hostId) const;
            void saveGalleryHost(const GalleryHostRow &row);
            // a gallery's photo hosts change: an added host gets a pending copy of every photo already there; a removed one
            // stops getting them (its waiting and failed copies are dropped, finished copies stay as download sources).
            // Returns the copies queued.
            int setGalleryHosts(const std::string &galleryId, const std::vector<std::string> &hostIds);
            std::vector<ImageRow> images(const std::string &galleryId) const;
            std::vector<ImageRow> allImages() const;
            std::optional<ImageRow> image(const std::string &id) const;
            std::vector<ImageRow> imagesWithSha(const std::string &sha256) const; // same content, any gallery
            void insertImage(ImageRow &row, const std::vector<std::string> &hostIds);
            void insertImages(std::vector<ImageRow> &rows, const std::vector<std::string> &hostIds); // one transaction
            void insertVideo(ImageRow &row, std::vector<MediaPart> parts); // one transaction; every part gets a pending Catbox copy
            void removeImage(const std::string &id);
            void renameImage(const std::string &id, const std::string &filename); // the name in the app; copies on the hosts keep theirs
            int moveImages(const std::vector<std::string> &ids, const std::string &galleryId); // to the end of that gallery; returns how many moved
            void setImageOrder(const std::string &galleryId, const std::vector<std::string> &ids);
            void clearStaged(const std::string &imageId);
            std::vector<ImageHostRow> imageHosts(const std::string &imageId) const;
            std::map<std::string, std::vector<ImageHostRow>> imageHostsForGallery(const std::string &galleryId) const;
            std::vector<ImageHostRow> allImageHosts() const;
            bool ensureImageHost(const std::string &imageId, const std::string &hostId); // insert a pending copy if missing
            void saveImageHost(const ImageHostRow &row);
            std::vector<MediaPart> mediaParts(const std::string &imageId) const;
            std::optional<MediaPart> mediaPart(const std::string &partId) const;
            void insertMediaParts(const std::vector<MediaPart> &parts); // one transaction
            std::vector<PartHostRow> partHosts(const std::string &partId) const;
            std::vector<PartHostRow> partHostsForImage(const std::string &imageId) const;
            void addPartHost(const std::string &partId, const std::string &hostId); // pending
            void savePartHost(const PartHostRow &row);
            std::vector<PartHostRow> openPartJobs() const;
            std::vector<QueueJob> queueJobs() const;
            // the scheduler reads only what it can start: due pending jobs of one host in the order they were queued,
            // a page at a time; afterRowid = the last row of the previous page (0 = start). No sort, no OFFSET rescans.
            // skipGalleries: galleries whose jobs can't start on this host now (gallery not created yet, its upload slot taken)
            std::vector<QueueJob> dueJobs(const std::string &hostId, int64_t now, int limit, int64_t afterRowid = 0, const std::vector<std::string> &skipGalleries = {}) const;
            int64_t nextRetryAt(const std::string &hostId, int64_t now) const; // earliest later attempt of a pending job, 0 = none
            int failJobsOfOtherHosts(const std::vector<std::string> &photoHosts, const std::string &error); // pending rows of hosts that are gone
            // minPhotoCopies: copies a photo needs; a video part needs 1
            StatusCounts statusCounts(int minPhotoCopies) const;
            void resetInterrupted();
            int retryFailed(const std::string &galleryId = {});
            int clearFailed(); // failed copies become "skipped" (not retried, not counted); returns how many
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
            // WAL checkpoints (they fsync) run on their own thread and connection: on a disk busy with an import
            // a checkpoint can take seconds, and on the UI thread that froze the app
            std::thread m_checkpointer;
            std::mutex m_cpMutex;
            std::condition_variable m_cpCv;
            bool m_cpStop = false;
    };
}
