#include "sync/SyncService.h"
#include "core/Log.h"
#include "core/Util.h"
#include "db/Database.h"
#include "hosts/Providers.h"
#include "sync/ImageLoader.h"
#include "sync/UploadQueue.h"
#include <algorithm>

namespace cg
{
    namespace
    {
        bool isVideo(const ImageRow &img) { return startsWith(img.mime, "video/"); }
        std::string lower(std::string s) { return toLower(std::move(s)); }
        bool has(const std::string &s, const std::string &needle) { return s.find(needle) != std::string::npos; }

        bool copyPresent(const ImageHostRow &h) { return h.status == HostStatus::Ok && !h.imageUrl.empty(); }
        bool partPresent(const PartHostRow &h) { return h.status == HostStatus::Ok && !h.url.empty(); }
        bool typeRejected(const std::string &error)
        {
            const std::string e = lower(error);
            return has(e, "not accepted") || has(e, "type not accepted") || has(e, "file type not allowed") || has(e, "type not allowed") || has(e, "unsupported file type") || has(e, "file type not supported") || has(e, "unsupported type") || has(e, "invalid file type") || has(e, "format not supported");
        }

        void record(SyncReport &report, const ImageRow &img, const std::string &host, const std::string &phase, const std::string &error)
        {
            SyncFailure f{img.id, img.originalFilename, host, phase, error};
            report.failures.push_back(f);
            ++report.failed;
            log::fail("sync", "media=\"" + img.originalFilename + "\" id=" + img.id + " host=" + (host.empty() ? std::string("-") : host) + " phase=" + phase + " error=" + error);
        }

        bool localPhotoSource(const ImageRow &img, const ImageLoader &loader)
        {
            if (!img.stagedPath.empty() && fileExists(img.stagedPath))
            {
                return true;
            }
            return !loader.fullPath(img.sha256).empty() && fileExists(loader.fullPath(img.sha256));
        }

        std::string localVideoSource(const ImageRow &img, const ImageLoader &loader)
        {
            if (!img.stagedPath.empty() && fileExists(img.stagedPath))
            {
                return img.stagedPath;
            }
            const std::string cached = loader.fullPath(img.sha256);
            if (fileExists(cached))
            {
                return cached;
            }
            return {};
        }

        void resetImageHost(Database &db, const ImageRow &img, const std::string &hostId, const ImageHostRow *old)
        {
            ImageHostRow r = old ? *old : ImageHostRow{};
            r.imageId = img.id;
            r.hostId = hostId;
            r.status = HostStatus::Pending;
            r.error.clear();
            r.attempts = 0;
            r.nextAttemptAt = 0;
            db.ensureImageHost(img.id, hostId);
            db.saveImageHost(r);
        }

        void resetPartHost(Database &db, const MediaPart &part, const std::string &hostId, const PartHostRow *old)
        {
            PartHostRow r = old ? *old : PartHostRow{};
            r.partId = part.id;
            r.hostId = hostId;
            r.status = HostStatus::Pending;
            r.error.clear();
            r.attempts = 0;
            r.nextAttemptAt = 0;
            if (!old)
            {
                db.addPartHost(part.id, hostId); // only used for hosts other than Catbox if support is added
            }
            db.savePartHost(r);
        }
    }

    bool SyncService::retryableFailure(const std::string &error)
    {
        const std::string e = lower(error);
        if (e.empty())
        {
            return true;
        }
        static const char *permanent[] = {
            "not accepted", "type not allowed", "file type not allowed", "type .", "unsupported", "operation not supported", "galleries are local-only",
            "host changed its page/response format", "provider needs an update", "format changed",
            "cannot read", "local file", "cannot read local", "invalid empty", "no working link",
            "sha-256 mismatch", "video part changed", "unknown host", "rejected: type",
        };
        for (const char *p : permanent)
        {
            if (has(e, p))
            {
                return false;
            }
        }
        // Specific provider rejections which are not transient/rate limiting are not repeated.
        if (has(e, "not accepted") || (has(e, "rejected") && !has(e, "rate limited") && !has(e, "429")))
        {
            return false;
        }
        return true;
    }

    SyncReport SyncService::checkAndQueue()
    {
        SyncReport report;
        const std::vector<std::string> photoHosts = m_registry.ids();
        const bool haveCatbox = m_registry.get("catbox") != nullptr;

        for (const ImageRow &img : m_db.allImages())
        {
            ++report.checked;
            if (isVideo(img))
            {
                ++report.videos;
            }
            else
            {
                ++report.photos;
            }

            if (!isVideo(img))
            {
                // Sync restores the original into the local cache where possible.
                const std::string cachedOriginal = m_loader.fullPath(img.sha256);
                if (!fileExists(cachedOriginal))
                {
                    if (!img.stagedPath.empty() && fileExists(img.stagedPath))
                    {
                        m_loader.adoptFile(img.sha256, img.stagedPath);
                    }
                    else
                    {
                        std::string error;
                        (void)m_loader.originalBytes(img.id, &error); // cached/download from an existing copy
                        if (!fileExists(cachedOriginal) && !error.empty())
                        {
                            // Still check remote DB copies; missing source only blocks copies which are absent.
                            log::warn("sync", "cache for \"" + img.originalFilename + "\": " + error);
                        }
                    }
                }

                std::vector<ImageHostRow> hosts = m_db.imageHosts(img.id);
                bool wasComplete = !photoHosts.empty();
                bool needsSource = false;
                for (const std::string &hostId : photoHosts)
                {
                    const auto it = std::find_if(hosts.begin(), hosts.end(), [&](const ImageHostRow &h) { return h.hostId == hostId; });
                    if (it != hosts.end() && copyPresent(*it))
                    {
                        continue;
                    }
                    wasComplete = false;
                    needsSource = true;
                    const ImageHostRow *old = it != hosts.end() ? &*it : nullptr;

                    if (old && old->status == HostStatus::Uploading)
                    {
                        ++report.alreadyPending;
                        continue;
                    }
                    if (old && old->status == HostStatus::Pending)
                    {
                        ++report.alreadyPending;
                        m_db.ensureImageHost(img.id, hostId);
                        continue;
                    }
                    if (old && (old->status == HostStatus::Failed || old->status == HostStatus::Skipped || (old->status == HostStatus::Ok && old->imageUrl.empty())))
                    {
                        const bool canConvertFormat = old->hostId == "imagebam" && typeRejected(old->error) && !endsWith(lower(old->variantPath), ".format.jpg");
                        if (!retryableFailure(old->error) && !canConvertFormat)
                        {
                            record(report, img, hostId, "upload", old->error.empty() ? "permanently rejected" : old->error);
                            continue;
                        }
                        ++report.retried;
                    }
                    else
                    {
                        ++report.queued;
                    }
                    resetImageHost(m_db, img, hostId, old);
                }
                if (wasComplete)
                {
                    ++report.complete;
                }
                if (needsSource && !localPhotoSource(img, m_loader))
                {
                    bool remoteCopyExists = std::any_of(hosts.begin(), hosts.end(), [](const ImageHostRow &h) { return copyPresent(h); });
                    if (!remoteCopyExists)
                    {
                        record(report, img, {}, "source", "original is not cached, staged, or available on any host");
                    }
                }
            }
            else
            {
                const std::string hostId = "catbox";
                if (!haveCatbox)
                {
                    record(report, img, hostId, "check", "Catbox provider is not available");
                    continue;
                }
                const std::vector<MediaPart> parts = m_db.mediaParts(img.id);
                if (parts.empty())
                {
                    record(report, img, hostId, "check", "video has no media parts");
                    continue;
                }
                const std::vector<PartHostRow> links = m_db.partHostsForImage(img.id);
                bool wasComplete = true;
                bool needsSource = false;
                int missingParts = 0;
                for (const MediaPart &part : parts)
                {
                    const auto it = std::find_if(links.begin(), links.end(), [&](const PartHostRow &h) { return h.partId == part.id && h.hostId == hostId; });
                    if (it != links.end() && partPresent(*it))
                    {
                        continue;
                    }
                    wasComplete = false;
                    needsSource = true;
                    ++missingParts;
                    const PartHostRow *old = it != links.end() ? &*it : nullptr;
                    if (old && old->status == HostStatus::Uploading)
                    {
                        ++report.alreadyPending;
                        continue;
                    }
                    if (old && old->status == HostStatus::Pending)
                    {
                        ++report.alreadyPending;
                        continue;
                    }
                    if (old && (old->status == HostStatus::Failed || old->status == HostStatus::Skipped || (old->status == HostStatus::Ok && old->url.empty())))
                    {
                        if (!retryableFailure(old->error))
                        {
                            record(report, img, hostId + " part " + std::to_string(part.partIndex + 1), "upload", old->error.empty() ? "permanently rejected" : old->error);
                            continue;
                        }
                        ++report.retried;
                    }
                    else
                    {
                        ++report.queued;
                    }
                    resetPartHost(m_db, part, hostId, old);
                }
                if (wasComplete)
                {
                    ++report.complete;
                }
                if (needsSource && localVideoSource(img, m_loader).empty())
                {
                    bool remoteCopyExists = true; // every part must have a copy; checked above
                    for (const MediaPart &part : parts)
                    {
                        bool found = false;
                        for (const PartHostRow &h : links)
                        {
                            if (h.partId == part.id && h.hostId == hostId && partPresent(h))
                            {
                                found = true;
                                break;
                            }
                        }
                        if (!found)
                        {
                            remoteCopyExists = false;
                            break;
                        }
                    }
                    if (!remoteCopyExists)
                    {
                        record(report, img, hostId, "source", "video original is not staged or cached locally; remote-only videos are not downloaded for re-upload; parts=" + std::to_string(missingParts));
                    }
                }
            }
        }

        m_queue.kick();
        log::info("sync", "checked=" + std::to_string(report.checked) + " photos=" + std::to_string(report.photos) + " videos=" + std::to_string(report.videos) + " complete=" + std::to_string(report.complete) + " queued=" + std::to_string(report.queued) + " retried=" + std::to_string(report.retried) + " already_pending=" + std::to_string(report.alreadyPending) + " failed=" + std::to_string(report.failed));
        if (!report.failures.empty())
        {
            log::info("sync", "failed details: " + log::failedLogPath());
        }
        return report;
    }
}
