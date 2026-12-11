#include "sync/UploadQueue.h"
#include "core/Log.h"
#include "core/Util.h"
#include "hosts/Providers.h"
#include "media/Image.h"
#include "media/Video.h"
#include "sync/ImageLoader.h"
#include "sync/VideoParts.h"
#include <algorithm>
#include <limits>

namespace cg
{
    static_assert(kVideoPartSize <= CatboxProvider::kMaxFileSize, "video parts must fit the Catbox upload limit");

    namespace
    {
        bool isPermanent(HostError::Kind k)
        {
            return k == HostError::Kind::FormatChanged || k == HostError::Kind::Rejected || k == HostError::Kind::TooLarge || k == HostError::Kind::LocalFile || k == HostError::Kind::Unsupported;
        }

        void noteFailed(const std::string &file, const std::string &host, const std::string &error)
        {
            log::fail("upload", file + " → " + host + ": " + error);
        }

        bool hasSuffix(const std::string &s, const std::string &suffix) { return endsWith(toLower(s), suffix); }

        std::string photoSuffix(const ImageRow &img)
        {
            if (img.mime == "image/jpeg")
            {
                return "jpg";
            }
            if (img.mime == "image/png")
            {
                return "png";
            }
            if (img.mime == "image/gif")
            {
                return "gif";
            }
            if (img.mime == "image/webp")
            {
                return "webp";
            }
            if (std::string suffix = fileSuffix(img.stagedPath); !suffix.empty())
            {
                return suffix;
            }
            if (std::string suffix = fileSuffix(img.originalFilename); !suffix.empty())
            {
                return suffix;
            }
            return "jpg";
        }

        int64_t backoff(int attempts)
        {
            return nowMs() + std::min<int64_t>(3600, int64_t(30) << std::min(attempts - 1, 7)) * 1000;
        }
    }

    UploadQueue::UploadQueue(Database &db, ProviderRegistry &registry): m_db(db), m_registry(registry) {}

    UploadQueue::~UploadQueue()
    {
        *m_alive = false;
    }

    void UploadQueue::start()
    {
        m_db.resetInterrupted();
        // jobs of a host that no longer exists would wait forever: the scheduler only reads the known photo hosts
        if (const int n = m_db.failJobsOfOtherHosts(m_registry.photoHostIds(), "This host is no longer available"))
        {
            log::warn("queue", std::to_string(n) + " queued uploads to unknown hosts marked failed");
        }
        kick();
    }

    void UploadQueue::tick()
    {
        // kicks are coalesced: with thousands of jobs a pass is not free, and every finished upload kicks
        const int64_t now = nowMs();
        if (m_paused)
        {
            m_dirty = false; // nothing to schedule; also keeps busy() from asking for frames
            m_nextWake = 0;
            return;
        }
        if ((m_dirty && now - m_lastSchedule >= kScheduleIntervalMs) || (m_nextWake && now >= m_nextWake))
        {
            m_dirty = false;
            m_nextWake = 0;
            m_lastSchedule = now;
            schedule();
        }
    }

    int UploadQueue::maxPerHost(const std::string &hostId) const
    {
        const HostProvider *p = m_registry.get(hostId);
        const int provider = p ? p->maxParallelUploadsPerHost() : kMaxPerHost;
        return m_perHostLimit > 0 ? std::min(provider, m_perHostLimit) : provider;
    }

    bool UploadQueue::hostResting(const std::string &hostId, int64_t now)
    {
        auto it = m_hostReadyAt.find(hostId);
        if (it == m_hostReadyAt.end() || it->second <= now)
        {
            return false;
        }
        if (!m_nextWake || it->second < m_nextWake)
        {
            m_nextWake = it->second;
        }
        return true;
    }

    void UploadQueue::rest(const std::string &hostId, int64_t from)
    {
        if (m_pauseMs > 0)
        {
            int64_t &readyAt = m_hostReadyAt[hostId];
            readyAt = std::max(readyAt, from + m_pauseMs);
        }
    }

    bool UploadQueue::saturated() const
    {
        for (const auto &p : m_registry.all())
        {
            auto it = m_activePerHost.find(p->id());
            if (it == m_activePerHost.end() || it->second < maxPerHost(p->id()))
            {
                return false;
            }
        }
        return true;
    }

    std::vector<UploadQueue::Active> UploadQueue::active() const
    {
        std::vector<Active> out;
        for (const auto &[k, a] : m_active)
        {
            out.push_back(a);
        }
        return out;
    }

    double UploadQueue::progress(const std::string &imageId, const std::string &hostId) const
    {
        auto it = m_active.find(key(imageId, hostId));
        return it == m_active.end() ? 0.0 : it->second.progress();
    }

    double UploadQueue::partProgress(const std::string &partId, const std::string &hostId) const
    {
        auto it = m_active.find(key(partId, hostId + ":part"));
        return it == m_active.end() ? 0.0 : it->second.progress();
    }

    int64_t UploadQueue::effectiveLimit(const std::string &hostId) const
    {
        const auto *p = m_registry.get(hostId);
        const int64_t declared = p ? p->maxFileSize() : std::numeric_limits<int64_t>::max();
        auto it = m_learnedLimit.find(hostId);
        return it == m_learnedLimit.end() ? declared : std::min(declared, it->second);
    }

    std::string UploadQueue::sourcePath(const ImageRow &img) const
    {
        if (!img.stagedPath.empty() && fileExists(img.stagedPath))
        {
            return img.stagedPath;
        }
        if (cachedOriginal)
        {
            const std::string c = cachedOriginal(img.sha256);
            if (!c.empty() && fileExists(c))
            {
                return c;
            }
        }
        return {};
    }

    std::string UploadQueue::uploadPath(const ImageHostRow &job, const ImageRow &img) const
    {
        return !job.variantPath.empty() ? job.variantPath : sourcePath(img);
    }

    void UploadQueue::schedule()
    {
        const int64_t now = nowMs();
        auto wakeAt = [&](int64_t t)
        {
            if (!m_nextWake || t < m_nextWake)
            {
                m_nextWake = t;
            }
        };
        if (saturated())
        {
            return;
        }
        std::set<std::string> blocked;
        std::map<std::string, std::optional<GalleryHostRow>> galleryHosts;
        // one queued (image, host) job: start it if it can start now; otherwise note why it waits
        auto consider = [&](const QueueJob &qj)
        {
            const ImageHostRow &job = qj.row;
            const std::string k = key(job.imageId, job.hostId);
            if (m_active.count(k) || m_compressing.count(k))
            {
                return;
            }
            if (job.nextAttemptAt && job.nextAttemptAt > now)
            {
                wakeAt(job.nextAttemptAt);
                return;
            }
            HostProvider *p = m_registry.photoHost(job.hostId);
            if (!p)
            {
                ImageHostRow r = job;
                r.status = HostStatus::Failed;
                r.error = "Unknown photo host " + job.hostId;
                m_db.saveImageHost(r);
                noteFailed(job.imageId, job.hostId, r.error);
                changed(qj.galleryId, job.imageId);
                return;
            }
            if (m_activePerHost[job.hostId] >= maxPerHost(job.hostId) || hostResting(job.hostId, now))
            {
                return;
            }
            const std::string gk = key(qj.galleryId, job.hostId);
            if (blocked.count(gk))
            {
                return;
            }
            std::optional<GalleryHostRow> gh;
            if (p->supportsGalleries())
            {
                auto cached = galleryHosts.find(gk);
                if (cached == galleryHosts.end())
                {
                    cached = galleryHosts.emplace(gk, m_db.galleryHost(qj.galleryId, job.hostId)).first;
                }
                gh = cached->second;
                if (!gh || !gh->created())
                {
                    blocked.insert(gk);
                    if (!m_creating.count(gk))
                    {
                        auto retry = m_galleryRetryAt.find(gk);
                        if (retry != m_galleryRetryAt.end() && retry->second > now)
                        {
                            wakeAt(retry->second);
                        }
                        else
                        {
                            createRemoteGallery(qj.galleryId, job.hostId);
                        }
                    }
                    return;
                }
                if (m_activePerGalleryHost[gk] >= p->maxParallelUploadsPerGallery())
                {
                    blocked.insert(gk);
                    return;
                }
            }
            const ImageRow *img = &qj.image;
            const std::string path = uploadPath(job, *img);
            if (path.empty() || !fileExists(path))
            {
                bool remoteCopyExists = false;
                for (const ImageHostRow &h : m_db.imageHosts(img->id))
                {
                    if (h.status == HostStatus::Ok && !h.imageUrl.empty())
                    {
                        remoteCopyExists = true;
                        break;
                    }
                }
                if (remoteCopyExists && restoreSource && job.variantPath.empty() && !m_restoring.count(img->id))
                {
                    if (int(m_restoring.size()) < kMaxRestores)
                    {
                        restoreSourceFor(job, *img); // async cache restore; do not block the UI thread
                    }
                    return; // otherwise it waits for a free slot; a finished restore kicks the queue
                }
                if (m_restoring.count(img->id))
                {
                    return; // another host for this image is restoring the shared original
                }
                ImageHostRow r = job;
                r.status = HostStatus::Failed;
                r.error = "The image is not available locally any more – open it once so it is downloaded, then retry";
                m_db.saveImageHost(r);
                noteFailed(img->originalFilename, p->displayName(), r.error);
                changed(img->galleryId, img->id);
                return;
            }
            if (fileSize(path) > effectiveLimit(job.hostId))
            {
                ImageHostRow r = job;
                r.status = HostStatus::Failed;
                ++r.tooLarge;
                r.error = "File too large for " + p->displayName();
                m_db.saveImageHost(r);
                noteFailed(img->originalFilename, p->displayName(), r.error);
                ensureMinCopies(job.imageId);
                maybeComplete(job.imageId);
                changed(img->galleryId, img->id);
                return;
            }
            startJob(job, *img, gh);
        };
        // Only the jobs that can start are read: per photo host with a free slot (and not in its pause),
        // due pending jobs oldest first, a page at a time. Thousands of queued uploads cost a few small queries.
        constexpr int kPage = 100, kMaxPages = 20;
        for (const std::string &hostId : m_registry.photoHostIds())
        {
            if (m_activePerHost[hostId] >= maxPerHost(hostId) || hostResting(hostId, now))
            {
                continue;
            }
            if (const int64_t retry = m_db.nextRetryAt(hostId, now))
            {
                wakeAt(retry);
            }
            int64_t after = 0;
            for (int page = 0; page < kMaxPages; ++page)
            {
                // galleries that can't take a job on this host right now are left out by the query itself
                std::vector<std::string> skip;
                const std::string suffix = "|" + hostId;
                for (const std::string &gk : blocked)
                {
                    if (endsWith(gk, suffix))
                    {
                        skip.push_back(gk.substr(0, gk.size() - suffix.size()));
                    }
                }
                const std::vector<QueueJob> jobs = m_db.dueJobs(hostId, now, kPage, after, skip);
                if (!jobs.empty())
                {
                    after = jobs.back().rowid;
                }
                for (const QueueJob &qj : jobs)
                {
                    consider(qj);
                    if (m_activePerHost[hostId] >= maxPerHost(hostId) || hostResting(hostId, now))
                    {
                        break;
                    }
                }
                if (int(jobs.size()) < kPage || m_activePerHost[hostId] >= maxPerHost(hostId) || hostResting(hostId, now))
                {
                    break;
                }
            }
        }
        scheduleVideo();
    }

    void UploadQueue::scheduleVideo()
    {
        const std::string hostId = kVideoHostId;
        HostProvider *p = m_registry.videoHost();
        if (!p)
        {
            return;
        }
        const int64_t now = nowMs();
        auto wakeAt = [&](int64_t t)
        {
            if (!m_nextWake || t < m_nextWake)
            {
                m_nextWake = t;
            }
        };
        auto fail = [&](PartHostRow ph, const ImageRow &img, const std::string &message)
        {
            ph.status = HostStatus::Failed;
            ph.error = message;
            ph.nextAttemptAt = 0;
            m_db.savePartHost(ph);
            noteFailed(img.originalFilename + " part " + ph.partId, p->displayName(), message);
            changed(img.galleryId, img.id);
            maybeComplete(img.id);
        };

        for (const PartHostRow &job : m_db.openPartJobs())
        {
            if (job.hostId != hostId)
            {
                continue;
            }
            const std::string k = key(job.partId, job.hostId + ":part");
            if (m_active.count(k))
            {
                continue;
            }
            if (job.nextAttemptAt && job.nextAttemptAt > now)
            {
                wakeAt(job.nextAttemptAt);
                continue;
            }
            if (m_activePerHost[hostId] >= maxPerHost(hostId) || hostResting(hostId, now))
            {
                return;
            }
            const auto part = m_db.mediaPart(job.partId);
            if (!part)
            {
                continue;
            }
            const auto image = m_db.image(part->imageId);
            if (!image)
            {
                continue;
            }
            if (!isVideoMime(image->mime))
            {
                fail(job, *image, "split parts are only used for video");
                continue;
            }
            if (part->sizeBytes <= 0 || part->sha256.empty())
            {
                fail(job, *image, "invalid empty video part");
                continue;
            }
            if (part->sizeBytes > effectiveLimit(hostId))
            {
                fail(job, *image, "File too large for " + p->displayName());
                continue;
            }
            const std::string source = sourcePath(*image);
            if (source.empty() || !fileExists(source) || fileSize(source) < part->offsetBytes + part->sizeBytes)
            {
                fail(job, *image, "The video is not available locally any more; retry from the original file");
                continue;
            }
            startPartJob(job, *image, *part, source);
            if (m_activePerHost[hostId] >= maxPerHost(hostId) || hostResting(hostId, nowMs()))
            {
                return;
            }
        }
    }

    void UploadQueue::startPartJob(PartHostRow job, const ImageRow &img, const MediaPart &part, const std::string &source)
    {
        HostProvider *p = m_registry.get(job.hostId);
        const std::string k = key(job.partId, job.hostId + ":part");
        job.status = HostStatus::Uploading;
        m_db.savePartHost(job);
        Active a{img.id, job.hostId, img.galleryId, img.originalFilename + " part " + std::to_string(part.partIndex + 1), std::make_shared<std::atomic<int64_t>>(0), std::make_shared<std::atomic<int64_t>>(part.sizeBytes)};
        m_active[k] = a;
        ++m_activePerHost[job.hostId];
        rest(job.hostId, nowMs()); // spaces the starts too, also with 2 uploads per host
        changed(img.galleryId, img.id);
        log::info("queue", "part upload start " + job.hostId + " " + part.id);

        std::string tmpDir = !workDir.empty() ? workDir : parentDir(source);
        if (tmpDir.empty())
        {
            tmpDir = ".";
        }
        makeDirs(tmpDir);
        const std::string temp = joinPath(tmpDir, "part-" + part.id + ".part");
        auto alive = m_alive;
        const std::string galleryId = img.galleryId;
        const std::string imageId = img.id;
        const std::string originalFilename = img.originalFilename;
        m_pool.submit([=, this]
        {
            std::optional<UploadedImage> up;
            std::optional<HostError> err;
            try
            {
                if (!extractFilePart(source, part.offsetBytes, part.sizeBytes, temp))
                {
                    throw HostError(job.hostId, HostError::Kind::LocalFile, "cannot read this video part from the local copy");
                }
                if (sha256FileRange(temp, 0, part.sizeBytes) != part.sha256)
                {
                    throw HostError(job.hostId, HostError::Kind::LocalFile, "video part changed before upload (SHA-256 mismatch)");
                }
                up = p->upload(temp, nullptr, [a](int64_t sent, int64_t total)
                {
                    *a.sent = sent;
                    if (total > 0)
                    {
                        *a.total = total;
                    }
                });
            }
            catch (const HostError &e)
            {
                err = e;
            }
            catch (const std::exception &e)
            {
                err = HostError(job.hostId, HostError::Kind::Network, e.what());
            }
            removeFile(temp);
            MainQueue::post([=, this]
            {
                if (!*alive)
                {
                    return;
                }
                PartHostRow r = job;
                r.attempts = job.attempts + 1;
                if (up)
                {
                    r.status = HostStatus::Ok;
                    r.error.clear();
                    r.url = up->imageUrl;
                    r.pageUrl = up->pageUrl.empty() ? up->imageUrl : up->pageUrl;
                    r.extra = up->extra;
                    r.nextAttemptAt = 0;
                    m_db.savePartHost(r);
                    log::info("queue", "part upload ok " + job.hostId + " " + part.id + " #" + std::to_string(part.partIndex));
                    maybeComplete(imageId);
                }
                else
                {
                    r.error = err ? err->message() : "unknown upload error";
                    const HostError::Kind kind = err ? err->kind() : HostError::Kind::Network;
                    if (isPermanent(kind) || r.attempts >= kMaxAttempts)
                    {
                        r.status = HostStatus::Failed;
                        r.nextAttemptAt = 0;
                        const std::string file = originalFilename + " part " + std::to_string(part.partIndex + 1);
                        noteFailed(file, p->displayName(), r.error);
                        if (kind != HostError::Kind::TooLarge && onFailed)
                        {
                            onFailed(file, p->displayName(), r.error);
                        }
                    }
                    else
                    {
                        r.status = HostStatus::Pending;
                        r.nextAttemptAt = backoff(r.attempts);
                    }
                    log::warn("queue", "part upload failed " + job.hostId + " " + part.id + ": " + r.error);
                    m_db.savePartHost(r);
                    if (r.status == HostStatus::Failed)
                    {
                        maybeComplete(imageId);
                    }
                }
                auto it = m_active.find(k);
                if (it != m_active.end())
                {
                    --m_activePerHost[it->second.hostId];
                    rest(it->second.hostId, nowMs());
                    m_active.erase(it);
                }
                changed(galleryId, imageId);
                kick();
            });
        });
    }

    void UploadQueue::createRemoteGallery(const std::string &galleryId, const std::string &hostId)
    {
        const auto g = m_db.gallery(galleryId);
        HostProvider *p = m_registry.get(hostId);
        if (!g || !p)
        {
            return;
        }
        const std::string gk = key(galleryId, hostId);
        m_creating.insert(gk);
        log::info("queue", "creating remote gallery on " + hostId);
        auto alive = m_alive;
        const std::string title = g->name;
        m_pool.submit([=, this]
        {
            std::optional<RemoteGallery> rg;
            std::optional<HostError> err;
            try
            {
                rg = p->createGallery(title);
            }
            catch (const HostError &e)
            {
                err = e;
            }
            catch (const std::exception &e)
            {
                err = HostError(hostId, HostError::Kind::Network, e.what());
            }
            MainQueue::post([=, this]
            {
                if (!*alive)
                {
                    return;
                }
                m_creating.erase(gk);
                if (rg)
                {
                    m_galleryAttempts.erase(gk);
                    m_db.saveGalleryHost({galleryId, hostId, rg->galleryUrl, rg->editUrl, rg->extra});
                    if (onGalleryChanged)
                    {
                        onGalleryChanged(galleryId);
                    }
                }
                else
                {
                    const int attempts = ++m_galleryAttempts[gk];
                    const std::string error = err ? err->message() : "unknown gallery creation error";
                    const HostError::Kind kind = err ? err->kind() : HostError::Kind::Network;
                    log::warn("queue", "gallery creation failed on " + hostId + ": " + error);
                    if (isPermanent(kind) || attempts >= kMaxAttempts)
                    {
                        failGalleryJobs(galleryId, hostId, error);
                        m_galleryAttempts.erase(gk);
                    }
                    else
                    {
                        m_galleryRetryAt[gk] = backoff(attempts);
                    }
                }
                kick();
            });
        });
    }

    void UploadQueue::failGalleryJobs(const std::string &galleryId, const std::string &hostId, const std::string &error)
    {
        for (const QueueJob &qj : m_db.queueJobs())
        {
            if (qj.row.hostId != hostId || qj.galleryId != galleryId)
            {
                continue;
            }
            const ImageHostRow &job = qj.row;
            ImageHostRow r = job;
            r.status = HostStatus::Failed;
            r.error = error;
            m_db.saveImageHost(r);
            const auto img = m_db.image(job.imageId);
            noteFailed(img ? img->originalFilename : job.imageId, hostId, error);
            changed(galleryId, job.imageId);
        }
    }

    void UploadQueue::restoreCache(const ImageRow &img, bool verify)
    {
        if (!restoreSource || img.id.empty() || isVideoMime(img.mime) || m_restoring.count(img.id))
        {
            return;
        }
        if (verify && verifyCopies)
        {
            m_verifyIds.insert(img.id);
        }
        verify = m_verifyIds.count(img.id) > 0; // also when it comes back from the backlog
        if (cachedOriginal && !verify)
        {
            const std::string cached = cachedOriginal(img.sha256);
            if (!cached.empty() && fileExists(cached))
            {
                return; // already restored; local/staged originals are picked up by normal uploads
            }
        }
        if (int(m_restoring.size()) >= kMaxRestores)
        {
            if (m_backlogIds.insert(img.id).second)
            {
                m_restoreBacklog.push_back(img);
            }
            return;
        }
        m_restoring.insert(img.id);
        const std::string imageId = img.id, galleryId = img.galleryId, originalFilename = img.originalFilename;
        auto alive = m_alive;
        auto verifier = verify ? verifyCopies : std::function<std::vector<GoneCopy>(const std::string &)>();
        m_pool.submit([=, this]
        {
            std::string error;
            bool ok = false;
            std::vector<GoneCopy> gone;
            try
            {
                if (verifier)
                {
                    gone = verifier(imageId);
                }
                ok = restoreBest ? restoreBest(imageId, &error) : restoreSource(imageId, &error);
            }
            catch (const std::exception &e)
            {
                error = e.what();
            }
            MainQueue::post([=, this]
            {
                if (!*alive)
                {
                    return;
                }
                m_restoring.erase(imageId);
                if (verifier)
                {
                    if (!gone.empty() && onCopiesGone)
                    {
                        if (const auto row = m_db.image(imageId))
                        {
                            onCopiesGone(*row, gone);
                        }
                    }
                    m_verifyIds.erase(imageId);
                    if (m_verifyIds.empty() && onVerifyDone)
                    {
                        onVerifyDone();
                    }
                }
                if (ok)
                {
                    changed(galleryId, imageId);
                    kick();
                }
                else
                {
                    const std::string message = error.empty() ? "cannot restore original" : error;
                    log::warn("sync", "cache restore failed for \"" + originalFilename + "\": " + message);
                    noteFailed(originalFilename, "Cache", "Sync cache restore failed: " + message);
                }
                drainRestoreBacklog();
            });
        });
    }

    void UploadQueue::drainRestoreBacklog()
    {
        while (!m_restoreBacklog.empty() && int(m_restoring.size()) < kMaxRestores)
        {
            const ImageRow img = m_restoreBacklog.front();
            m_restoreBacklog.pop_front();
            m_backlogIds.erase(img.id);
            restoreCache(img);
        }
    }

    bool UploadQueue::useBestCopy(const std::string &imageId, const std::string &sha)
    {
        // the waiting uploads send this copy instead; it is recorded as the host's variant so loading checks its own checksum
        const auto img = m_db.image(imageId);
        const std::string cached = cachedOriginal ? cachedOriginal(sha) : std::string();
        const auto bytes = cached.empty() ? std::nullopt : readFile(cached);
        if (!img || !bytes)
        {
            return false;
        }
        const ImageFormat format = detectFormat(*bytes);
        if (format == ImageFormat::Unknown)
        {
            return false;
        }
        std::string dir = !workDir.empty() ? workDir : parentDir(cached);
        makeDirs(dir);
        bool used = false;
        for (ImageHostRow h : m_db.imageHosts(imageId))
        {
            if (h.status != HostStatus::Pending || !h.variantPath.empty())
            {
                continue;
            }
            const std::string path = joinPath(dir, imageId + "." + h.hostId + ".best." + formatSuffix(format));
            if (!writeFileAtomic(path, *bytes))
            {
                continue;
            }
            h.variantPath = path;
            h.variantSha = sha;
            h.error = "The original is not on any host any more – uploading the best copy there is";
            h.nextAttemptAt = 0;
            m_db.saveImageHost(h);
            changed(img->galleryId, imageId);
            used = true;
        }
        if (used)
        {
            log::info("queue", "original of " + imageId + " is gone; uploading its best copy " + sha);
        }
        return used;
    }

    void UploadQueue::restoreSourceFor(ImageHostRow job, const ImageRow &img)
    {
        if (!restoreSource || m_restoring.count(img.id))
        {
            return;
        }
        m_restoring.insert(img.id);
        const std::string imageId = img.id, galleryId = img.galleryId, originalFilename = img.originalFilename;
        job.error = "Restoring original into cache…";
        job.nextAttemptAt = 0;
        m_db.saveImageHost(job);
        changed(galleryId, imageId);
        auto alive = m_alive;
        m_pool.submit([=, this]
        {
            std::string error;
            bool ok = false;
            std::string bestSha; // when the original is gone: the best copy there is (full size before compressed)
            try
            {
                ok = restoreSource(imageId, &error);
                if (!ok && bestCopy && error.find(ImageLoader::kOriginalGone) != std::string::npos)
                {
                    std::string copyError;
                    bestSha = bestCopy(imageId, &copyError);
                }
            }
            catch (const std::exception &e)
            {
                error = e.what();
            }
            MainQueue::post([=, this]
            {
                if (!*alive)
                {
                    return;
                }
                m_restoring.erase(imageId);
                drainRestoreBacklog();
                if (!ok && !bestSha.empty() && useBestCopy(imageId, bestSha))
                {
                    kick();
                    return;
                }
                bool sourceAvailable = ok;
                if (!sourceAvailable)
                {
                    if (const auto current = m_db.image(imageId); current)
                    {
                        sourceAvailable = !sourcePath(*current).empty();
                    }
                }
                if (sourceAvailable)
                {
                    kick();
                    return;
                }
                const std::string message = error.empty() ? "The image is not available locally any more – open it once so it is downloaded, then retry" : "Cannot restore original into cache: " + error;
                const bool gone = error.empty() || error.find(ImageLoader::kOriginalGone) != std::string::npos;
                for (ImageHostRow h : m_db.imageHosts(imageId))
                {
                    if (h.status != HostStatus::Pending)
                    {
                        continue;
                    }
                    if (!gone && ++h.attempts < kMaxAttempts) // a host was unreachable: try again later instead of failing for good
                    {
                        h.error = message;
                        h.nextAttemptAt = backoff(h.attempts);
                        m_db.saveImageHost(h);
                        changed(galleryId, imageId);
                        continue;
                    }
                    h.status = HostStatus::Failed;
                    h.error = message;
                    h.nextAttemptAt = 0;
                    m_db.saveImageHost(h);
                    const HostProvider *p = m_registry.get(h.hostId);
                    noteFailed(originalFilename, p ? p->displayName() : h.hostId, message);
                    changed(galleryId, imageId);
                }
                maybeComplete(imageId);
                kick();
            });
        });
    }

    void UploadQueue::startJob(ImageHostRow job, const ImageRow &img, const std::optional<GalleryHostRow> &gh)
    {
        HostProvider *p = m_registry.get(job.hostId);
        const std::string k = key(job.imageId, job.hostId);
        const std::string gk = key(img.galleryId, job.hostId);
        const std::string path = uploadPath(job, img);
        std::string providerPath = path;
        std::string temporaryUpload;
        if (!isVideoMime(img.mime) && !path.empty() && fileSuffix(path).empty())
        {
            // cache originals are named by SHA-256 without an extension. HostProvider::checkLocalFile() checks the actual upload path, so provide a correctly suffixed per-host copy
            const std::string suffix = photoSuffix(img);
            std::string dir = !workDir.empty() ? workDir : parentDir(path);
            if (dir.empty())
            {
                dir = ".";
            }
            makeDirs(dir);
            const std::string candidate = joinPath(dir, img.id + "." + job.hostId + ".source." + suffix);
            if (copyFile(path, candidate))
            {
                providerPath = candidate;
                temporaryUpload = candidate;
            }
            else
            {
                log::warn("queue", "cannot create suffixed upload copy for " + img.id + " host=" + job.hostId + " type=" + suffix);
            }
        }

        job.status = HostStatus::Uploading;
        m_db.saveImageHost(job);
        Active a{img.id, job.hostId, img.galleryId, img.originalFilename, std::make_shared<std::atomic<int64_t>>(0), std::make_shared<std::atomic<int64_t>>(fileSize(path))};
        m_active[k] = a;
        ++m_activePerHost[job.hostId];
        ++m_activePerGalleryHost[gk];
        rest(job.hostId, nowMs()); // spaces the starts too, also with 2 uploads per host
        changed(img.galleryId, img.id);
        log::info("queue", "upload start " + job.hostId + " " + img.id);

        std::optional<RemoteGallery> remote;
        if (gh)
        {
            remote = RemoteGallery{gh->galleryUrl, gh->editUrl, gh->extra};
        }
        auto alive = m_alive;
        const std::string galleryId = img.galleryId;
        m_pool.submit([=, this]
        {
            std::optional<UploadedImage> up;
            std::optional<HostError> err;
            try
            {
                up = p->upload(providerPath, remote ? &*remote : nullptr, [a](int64_t sent, int64_t total)
                {
                    *a.sent = sent;
                    if (total > 0)
                    {
                        *a.total = total;
                    }
                });
            }
            catch (const HostError &e)
            {
                err = e;
            }
            catch (const std::exception &e)
            {
                err = HostError(job.hostId, HostError::Kind::Network, e.what());
            }
            if (!temporaryUpload.empty())
            {
                removeFile(temporaryUpload); // provider reads synchronously before returning
            }
            MainQueue::post([=, this]
            {
                if (!*alive)
                {
                    return;
                }
                ImageHostRow r = job;
                r.attempts = job.attempts + 1;
                if (up)
                {
                    r.status = HostStatus::Ok;
                    r.error.clear();
                    r.imageUrl = up->imageUrl;
                    r.thumbUrl = up->thumbUrl;
                    r.pageUrl = up->pageUrl;
                    r.deleteUrl = up->deleteOrEditUrl;
                    r.extra = up->extra;
                    r.nextAttemptAt = 0;
                    m_db.saveImageHost(r);
                    if (up->extra.contains("gallery_url") && up->extra["gallery_url"].is_string())
                    {
                        auto row = m_db.galleryHost(galleryId, job.hostId);
                        if (row && row->galleryUrl.empty())
                        {
                            row->galleryUrl = up->extra["gallery_url"].get<std::string>();
                            m_db.saveGalleryHost(*row);
                            if (onGalleryChanged)
                            {
                                onGalleryChanged(galleryId);
                            }
                        }
                    }
                    log::info("queue", "upload ok " + job.hostId + " " + job.imageId + (job.variantSha.empty() ? "" : " (compressed copy)"));
                    ensureMinCopies(job.imageId);
                    maybeComplete(job.imageId);
                }
                else
                {
                    r.error = err ? err->message() : "unknown upload error";
                    if (err && err->kind() == HostError::Kind::TooLarge)
                    {
                        ++r.tooLarge;
                        const int64_t sent = fileSize(path);
                        if (sent > 0 && sent <= p->maxFileSize())
                        {
                            auto it = m_learnedLimit.find(job.hostId);
                            m_learnedLimit[job.hostId] = std::min(it == m_learnedLimit.end() ? sent : it->second, sent - 1);
                            log::info("queue", job.hostId + " rejects files of " + std::to_string(sent) + " bytes; learned limit lowered");
                        }
                    }
                    const bool convertibleTypeRejected = err && err->kind() == HostError::Kind::Rejected && isTypeRejection(r.error) && job.hostId == "imagebam" && !isVideoMime(img.mime) && !hasSuffix(job.variantPath, ".format.jpg") && !m_compressing.count(k);
                    if (convertibleTypeRejected)
                    {
                        // ImageBam rejected the source format create a per-host JPEG variant; original bytes stay intact for other hosts
                        convertFormatFor(job, img, k);
                        log::warn("queue", "upload format rejected for " + job.hostId + " " + job.imageId + "; converting to JPEG: " + r.error);
                    }
                    else if ((err && isPermanent(err->kind())) || r.attempts >= kMaxAttempts)
                    {
                        r.status = HostStatus::Failed;
                        r.nextAttemptAt = 0;
                        const std::string file = m_active.count(k) ? m_active[k].filename : job.imageId;
                        noteFailed(file, p->displayName(), r.error);
                        log::warn("queue", "upload failed " + job.hostId + " " + job.imageId + ": " + r.error);
                        m_db.saveImageHost(r);
                        ensureMinCopies(job.imageId);
                        // report it only when the photo can no longer reach its 2 copies; a failed extra host is just a warning in the status bar
                        if ((!err || err->kind() != HostError::Kind::TooLarge) && onFailed && belowMinCopies(job.imageId))
                        {
                            onFailed(file, p->displayName(), r.error);
                        }
                        maybeComplete(job.imageId);
                    }
                    else
                    {
                        r.status = HostStatus::Pending;
                        r.nextAttemptAt = backoff(r.attempts);
                        log::warn("queue", "upload failed " + job.hostId + " " + job.imageId + ": " + r.error);
                        m_db.saveImageHost(r);
                    }
                }
                finishJob(k);
                changed(galleryId, job.imageId);
            });
        });
    }

    void UploadQueue::finishJob(const std::string &k)
    {
        auto it = m_active.find(k);
        if (it == m_active.end())
        {
            return;
        }
        --m_activePerHost[it->second.hostId];
        --m_activePerGalleryHost[key(it->second.galleryId, it->second.hostId)];
        rest(it->second.hostId, nowMs());
        m_active.erase(it);
        kick();
    }

    void UploadQueue::ensureMinCopies(const std::string &imageId)
    {
        const auto img = m_db.image(imageId);
        if (!img)
        {
            return;
        }
        auto hosts = m_db.imageHosts(imageId);
        int alive = 0;
        for (const auto &h : hosts)
            if ((h.status != HostStatus::Failed && h.status != HostStatus::Skipped) || m_compressing.count(key(imageId, h.hostId)))
            {
                ++alive;
            }
        std::vector<ImageHostRow> tooLarge;
        for (const auto &id : m_registry.photoHostIds())
        {
            for (const auto &h : hosts)
            {
                if (h.hostId == id && (h.status == HostStatus::Failed || h.status == HostStatus::Skipped) && h.tooLarge > 0 && !m_compressing.count(key(imageId, h.hostId)))
                {
                    tooLarge.push_back(h);
                }
            }
        }
        int need = kMinCopies - alive;
        for (ImageHostRow &h : tooLarge)
        {
            const auto *p = m_registry.get(h.hostId);
            if (need > 0 && h.tooLarge <= kMaxCompressions && !sourcePath(*img).empty())
            {
                compressFor(h, *img);
                --need;
            }
            else if (need <= 0)
            {
                const std::string note = "Too large for " + (p ? p->displayName() : h.hostId) + " – skipped, the image is on " + std::to_string(alive) + " other hosts";
                if (h.error != note || h.status != HostStatus::Skipped)
                {
                    h.error = note;
                    h.status = HostStatus::Skipped;
                    m_db.saveImageHost(h);
                }
            }
        }
    }

    void UploadQueue::convertFormatFor(ImageHostRow row, const ImageRow &img, const std::string &key)
    {
        HostProvider *p = m_registry.get(row.hostId);
        if (!p)
        {
            return;
        }
        const std::string k = key;
        const std::string source = uploadPath(row, img);
        if (source.empty() || !fileExists(source))
        {
            ImageHostRow r = row;
            r.status = HostStatus::Failed;
            r.error = "Cannot convert image format for " + p->displayName() + ": local source is not available";
            r.nextAttemptAt = 0;
            m_db.saveImageHost(r);
            noteFailed(img.originalFilename, p->displayName(), r.error);
            changed(img.galleryId, img.id);
            return;
        }

        std::string dir = !workDir.empty() ? workDir : parentDir(source);
        if (dir.empty())
        {
            dir = ".";
        }
        makeDirs(dir);
        const std::string out = joinPath(dir, img.id + "." + row.hostId + ".format.jpg");
        const std::string oldVariant = row.variantPath;
        m_compressing.insert(k);
        row.error = "Converting image format for " + p->displayName() + "…";
        row.status = HostStatus::Pending;
        row.nextAttemptAt = 0;
        m_db.saveImageHost(row);
        changed(img.galleryId, img.id);
        log::info("queue", "converting image format for " + row.hostId + " " + img.id + " source=" + fileSuffix(source));
        auto alive = m_alive;
        const std::string galleryId = img.galleryId, imageId = img.id, originalFilename = img.originalFilename, hostId = row.hostId, displayName = p->displayName();
        m_pool.submit([=, this]
        {
            bool converted = false;
            if (const auto bytes = readFile(source); bytes)
            {
                const Bitmap bmp = decodeImage(*bytes); // first frame for GIF; original bytes are left untouched
                if (bmp.valid())
                {
                    const Bytes encoded = encodeJpeg(bmp, 95);
                    converted = !encoded.empty() && writeFileAtomic(out, encoded);
                }
            }
            MainQueue::post([=, this]
            {
                if (!*alive)
                {
                    return;
                }
                m_compressing.erase(k);
                if (converted)
                {
                    auto rows = m_db.imageHosts(imageId);
                    auto it = std::find_if(rows.begin(), rows.end(), [&](const ImageHostRow &h) { return h.hostId == hostId; });
                    if (it == rows.end())
                    {
                        removeFile(out);
                        return;
                    }
                    ImageHostRow r = *it;
                    r.variantPath = out;
                    r.variantSha = sha256Hex(readFile(out).value_or(Bytes{}));
                    r.status = HostStatus::Pending;
                    r.error.clear();
                    r.attempts = 0;
                    r.nextAttemptAt = 0;
                    m_db.saveImageHost(r);
                    if (!oldVariant.empty() && oldVariant != out)
                    {
                        removeFile(oldVariant);
                    }
                    log::info("queue", "format conversion ready: " + out);
                }
                else
                {
                    removeFile(out);
                    ImageHostRow r;
                    auto rows = m_db.imageHosts(imageId);
                    auto it = std::find_if(rows.begin(), rows.end(), [&](const ImageHostRow &h) { return h.hostId == hostId; });
                    if (it != rows.end())
                    {
                        r = *it;
                    }
                    r.imageId = imageId;
                    r.hostId = hostId;
                    r.status = HostStatus::Failed;
                    r.error = "Cannot convert image format for " + displayName + ": image cannot be decoded or converted to JPEG";
                    r.nextAttemptAt = 0;
                    m_db.saveImageHost(r);
                    noteFailed(originalFilename, displayName, r.error);
                }
                changed(galleryId, imageId);
                kick();
            });
        });
    }

    void UploadQueue::compressFor(ImageHostRow row, const ImageRow &img)
    {
        const auto *p = m_registry.get(row.hostId);
        if (!p)
        {
            return;
        }
        const std::string k = key(img.id, row.hostId);
        const int64_t lastSize = fileSize(uploadPath(row, img));
        const int64_t limit = effectiveLimit(row.hostId);
        const int64_t target = lastSize > p->maxFileSize() ? int64_t(limit * 0.97) : std::min(int64_t(limit * 0.97), int64_t(lastSize * 0.85));
        const std::string dir = !workDir.empty() ? workDir : parentDir(img.stagedPath);
        const std::string out = joinPath(dir, img.id + "." + row.hostId + ".v" + std::to_string(row.tooLarge) + ".jpg");
        m_compressing.insert(k);
        row.error = "Too large for " + p->displayName() + " – compressing a copy to fit…";
        m_db.saveImageHost(row);
        changed(img.galleryId, img.id);
        log::info("queue", "compressing " + img.id + " for " + row.hostId + " target " + std::to_string(target));
        auto alive = m_alive;
        const std::string src = sourcePath(img), galleryId = img.galleryId, imageId = img.id, hostId = row.hostId;
        m_pool.submit([=, this]
        {
            PreparedImage res = compressToFit(src, target, out);
            MainQueue::post([=, this]
            {
                if (!*alive)
                {
                    return;
                }
                m_compressing.erase(k);
                auto rows = m_db.imageHosts(imageId);
                auto it = std::find_if(rows.begin(), rows.end(), [&](const ImageHostRow &h) { return h.hostId == hostId; });
                if (it == rows.end())
                {
                    removeFile(out);
                    return;
                }
                ImageHostRow r = *it;
                if (!res.ok)
                {
                    r.error = "Too large for " + p->displayName() + " and compression failed: " + res.error;
                }
                else
                {
                    if (!r.variantPath.empty() && r.variantPath != out)
                    {
                        removeFile(r.variantPath);
                    }
                    r.variantPath = out;
                    r.variantSha = res.sha256;
                    r.status = HostStatus::Pending;
                    r.attempts = 0;
                    r.nextAttemptAt = 0;
                    r.error.clear();
                    log::info("queue", "compressed copy ready: " + std::to_string(res.sizeBytes) + " bytes for " + hostId);
                }
                m_db.saveImageHost(r);
                changed(galleryId, imageId);
                kick();
            });
        });
    }

    bool UploadQueue::belowMinCopies(const std::string &imageId) const
    {
        const auto hosts = m_db.imageHosts(imageId);
        int ok = 0, active = 0;
        for (const auto &h : hosts)
        {
            if (h.status == HostStatus::Ok)
            {
                ++ok;
            }
            else if (h.status == HostStatus::Pending || h.status == HostStatus::Uploading || m_compressing.count(key(imageId, h.hostId)))
            {
                ++active;
            }
        }
        return ok + active < std::min<int>(kMinCopies, int(hosts.size()));
    }

    void UploadQueue::maybeComplete(const std::string &imageId)
    {
        const auto image = m_db.image(imageId);
        if (image && isVideoMime(image->mime))
        {
            const auto parts = m_db.mediaParts(imageId);
            if (parts.empty())
            {
                return;
            }
            for (const MediaPart &part : parts)
            {
                bool ok = false;
                bool pending = false;
                for (const PartHostRow &h : m_db.partHosts(part.id))
                {
                    if (h.status == HostStatus::Pending || h.status == HostStatus::Uploading)
                    {
                        pending = true;
                    }
                    if (h.status == HostStatus::Ok && !h.url.empty() && h.hostId == kVideoHostId)
                    {
                        ok = true;
                    }
                }
                if (pending)
                {
                    return;
                }
                if (!ok)
                {
                    return; // failed or skipped parts leave the local copy for retry
                }
            }
            if (onImageComplete)
            {
                onImageComplete(*image);
            }
            return;
        }

        const auto hosts = m_db.imageHosts(imageId);
        int ok = 0;
        for (const auto &h : hosts)
        {
            if (h.status == HostStatus::Pending || h.status == HostStatus::Uploading || m_compressing.count(key(imageId, h.hostId)))
            {
                return;
            }
            if (h.status == HostStatus::Ok)
            {
                ++ok;
            }
        }
        // keep the local copy while there are fewer than the minimum copies (allows retry)
        if (ok < std::min<int>(kMinCopies, int(hosts.size())))
        {
            return;
        }
        if (onImageComplete)
        {
            if (auto img = m_db.image(imageId))
            {
                onImageComplete(*img);
            }
        }
    }
}
