#pragma once

#include <string>
#include <vector>

namespace cg
{
    class Database;
    class ImageLoader;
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
        int complete = 0; // already has a copy on every supported host
        int queued = 0; // newly queued or retried copies
        int alreadyPending = 0;
        int retried = 0;
        int failed = 0; // failures found while checking; upload failures are appended by UploadQueue
        std::vector<SyncFailure> failures;
    };

    class SyncService
    {
        public:
            SyncService(Database &db, ProviderRegistry &registry, ImageLoader &loader, UploadQueue &queue): m_db(db), m_registry(registry), m_loader(loader), m_queue(queue) {}
            SyncReport checkAndQueue(); // scan every media, add/retry missing host copies, wake uploader
            static bool retryableFailure(const std::string &error); // permanent provider errors are not hammered

        private:
            Database &m_db;
            ProviderRegistry &m_registry;
            ImageLoader &m_loader;
            UploadQueue &m_queue;
    };
}
