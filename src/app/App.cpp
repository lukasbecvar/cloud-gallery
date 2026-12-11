#include "app/App.h"
#include "app/Views.h"
#include "core/Log.h"
#include "core/Tasks.h"
#include "core/Util.h"
#include "media/Video.h"
#include "net/Http.h"
#include "sync/SyncService.h"
#include "sync/RemoteVideo.h"
#include "sync/VideoParts.h"
#include <algorithm>
#include <filesystem>
#include <atomic>
#include <mutex>
#include <ctime>

namespace cg
{
    struct ImportResult
    {
        PreparedImage p;
        std::string id, source;
        std::vector<MediaPart> parts; // videos: upload parts with their SHA-256, computed on the import worker
    };

    namespace
    {
        bool copySourceFile(const std::string &source, const std::string &destination)
        {
            // in blocks, written to the disk every 64 MB: copying a 4 GB video in one go left gigabytes of unwritten
            // data in memory, and every fsync meanwhile (the app's database, other programs) waited seconds for it
            SDL_IOStream *in = SDL_IOFromFile(source.c_str(), "rb");
            if (!in)
            {
                return false;
            }
            SDL_IOStream *out = SDL_IOFromFile(destination.c_str(), "wb");
            if (!out)
            {
                SDL_CloseIO(in);
                return false;
            }
            std::vector<uint8_t> buf(1024 * 1024);
            bool ok = true;
            size_t unsynced = 0;
            for (;;)
            {
                const size_t n = SDL_ReadIO(in, buf.data(), buf.size());
                if (n == 0)
                {
                    break;
                }
                if (SDL_WriteIO(out, buf.data(), n) != n)
                {
                    ok = false;
                    break;
                }
                unsynced += n;
                if (unsynced >= 64 * 1024 * 1024)
                {
                    SDL_FlushIO(out);
                    syncFile(destination);
                    unsynced = 0;
                }
            }
            const SDL_IOStatus status = SDL_GetIOStatus(in);
            ok = ok && (status == SDL_IO_STATUS_EOF || status == SDL_IO_STATUS_READY);
            ok = SDL_CloseIO(out) && ok;
            SDL_CloseIO(in);
            if (ok)
            {
                syncFile(destination);
            }
            return ok;
        }

        std::string videoMime(const std::string &suffix)
        {
            if (suffix == "mp4" || suffix == "m4v")
            {
                return "video/mp4";
            }
            if (suffix == "mov")
            {
                return "video/quicktime";
            }
            if (suffix == "webm")
            {
                return "video/webm";
            }
            if (suffix == "mkv")
            {
                return "video/x-matroska";
            }
            if (suffix == "avi")
            {
                return "video/x-msvideo";
            }
            if (suffix == "wmv")
            {
                return "video/x-ms-wmv";
            }
            if (suffix == "mpg" || suffix == "mpeg" || suffix == "mpe" || suffix == "m2v")
            {
                return "video/mpeg";
            }
            if (suffix == "m2ts" || suffix == "mts" || suffix == "ts")
            {
                return "video/mp2t";
            }
            return "video/" + (suffix.empty() ? std::string("x-video") : suffix);
        }

        PreparedImage prepareVideo(const std::string &sourcePath, const std::string &displayName, const std::string &stagingDir, const std::string &imageId)
        {
            PreparedImage r;
            r.originalFilename = displayName.empty() ? fileName(sourcePath) : displayName;
            const std::string base = displayName.empty() ? sourcePath : displayName;
            std::string suffix = toLower(fileSuffix(percentDecode(base)));
            if (suffix.empty())
            {
                suffix = toLower(fileSuffix(percentDecode(sourcePath)));
            }
            if (suffix.empty())
            {
                suffix = "video";
            }
            makeDirs(stagingDir);
            const std::string stagedPath = joinPath(stagingDir, imageId + "." + suffix);
            if (!copySourceFile(sourcePath, stagedPath))
            {
                r.error = "Cannot read or copy the video";
                removeFile(stagedPath);
                return r;
            }

            VideoInfo info = probeVideo(stagedPath);
            if (!info.ok)
            {
                r.error = info.error.empty() ? "Cannot decode video" : info.error;
                removeFile(stagedPath);
                return r;
            }
            const int64_t size = fileSize(stagedPath);
            if (size <= 0)
            {
                r.error = "The video is empty";
                removeFile(stagedPath);
                return r;
            }
            r.stagedPath = stagedPath;
            r.mime = videoMime(suffix);
            r.width = info.width;
            r.height = info.height;
            r.sizeBytes = size;
            r.sha256 = sha256FileRange(stagedPath, 0, size);
            if (r.sha256.empty())
            {
                r.error = "Cannot read the staged video";
                removeFile(stagedPath);
                return r;
            }
            r.ok = true;
            return r;
        }
    }

    struct ImportBatch
    {
        std::string galleryId;
        std::vector<std::string> hosts;
        int total = 0, done = 0, added = 0, converted = 0; // done/added: inserted on the main thread
        int alreadyThere = 0; // files skipped because the gallery already has their names
        std::vector<std::string> duplicates; // added, but the same content is already in the library ("name – in Gallery")
        std::map<std::string, std::string> shas; // content of this import so far: sha -> file name
        std::set<std::string> names; // lower-case file names of this batch (a later batch skips them too)
        std::vector<std::string> errors;
        std::mutex mutex;
        std::vector<ImportResult> ready; // prepared by workers, waiting for flushImports()
    };

    int ImageItem::okHosts() const
    {
        if (isVideoMime(row.mime))
        {
            int ok = 0;
            for (const MediaPart &part : parts)
            {
                for (const PartHostRow &h : partHosts)
                {
                    if (h.partId == part.id && h.status == HostStatus::Ok)
                    {
                        ++ok;
                        break;
                    }
                }
            }
            return ok;
        }
        return int(std::count_if(hosts.begin(), hosts.end(), [](const ImageHostRow &h) { return h.status == HostStatus::Ok; }));
    }

    std::string ImageItem::state() const
    {
        if (isVideoMime(row.mime))
        {
            const int total = int(parts.size());
            if (total == 0)
            {
                return "failed";
            }
            int ok = 0, failed = 0, uploading = 0;
            for (const MediaPart &part : parts)
            {
                bool partOk = false, partFailed = false, partUploading = false;
                for (const PartHostRow &h : partHosts)
                {
                    if (h.partId != part.id)
                    {
                        continue;
                    }
                    partOk = partOk || h.status == HostStatus::Ok;
                    partFailed = partFailed || h.status == HostStatus::Failed;
                    partUploading = partUploading || h.status == HostStatus::Uploading;
                }
                if (partOk)
                {
                    ++ok;
                }
                else if (partFailed)
                {
                    ++failed;
                }
                else if (partUploading)
                {
                    ++uploading;
                }
            }
            if (ok == total)
            {
                return "ok";
            }
            if (uploading)
            {
                return "uploading";
            }
            if (ok + failed == total)
            {
                return "failed"; // a video is on one host: a missing part means the video is not stored
            }
            return "pending";
        }

        int ok = 0, failed = 0, uploading = 0, skipped = 0;
        for (const auto &h : hosts)
        {
            if (h.status == HostStatus::Ok)
            {
                ++ok;
            }
            else if (h.status == HostStatus::Failed)
            {
                ++failed;
            }
            else if (h.status == HostStatus::Skipped)
            {
                ++skipped;
            }
            else if (h.status == HostStatus::Uploading)
            {
                ++uploading;
            }
        }
        if (uploading)
        {
            return "uploading";
        }
        const int total = int(hosts.size());
        if (ok + failed + skipped == total)
        {
            // 2 copies are the goal: fewer is a failure, a failed extra host only a warning ("partial");
            // skipped = too large for a host that is not needed, not a warning
            if (ok < std::min(UploadQueue::kMinCopies, total))
            {
                return "failed";
            }
            return failed > 0 ? "partial" : "ok";
        }
        return ok >= UploadQueue::kMinCopies ? "ok" : "pending";
    }

    std::string ImageItem::errors() const
    {
        std::vector<std::string> out;
        if (isVideoMime(row.mime))
        {
            for (const PartHostRow &h : partHosts)
            {
                if (!h.error.empty())
                {
                    int index = 0;
                    for (const MediaPart &part : parts)
                    {
                        if (part.id == h.partId)
                        {
                            index = part.partIndex;
                            break;
                        }
                    }
                    out.push_back(h.hostId + " part " + std::to_string(index + 1) + ": " + h.error);
                }
            }
            return join(out, "\n");
        }
        for (const auto &h : hosts)
        {
            if (!h.error.empty())
            {
                out.push_back(h.hostId + ": " + h.error);
            }
        }
        return join(out, "\n");
    }

    App::App(SDL_Window *window, SDL_Renderer *renderer, std::string dataDir, std::string cacheDir, bool portable): m_window(window), m_renderer(renderer), m_dataDir(std::move(dataDir)), m_cacheDir(std::move(cacheDir)), m_portable(portable) {}

    App::~App()
    {
        *m_alive = false;
        if (m_settingsSaveAt)
        {
            m_settings.save();
        }
        resetVideo();
        for (auto &[k, t] : m_textures)
        {
            if (t.tex)
            {
                SDL_DestroyTexture(t.tex);
            }
        }
        *m_alive = false;
        m_importPool.reset(); // stop background workers before the DB/cache goes away
        m_preparePool.reset();
        m_queue.reset(); // stop workers before the DB goes away
        m_loader.reset();
    }

    bool App::init(std::string *error)
    {
        makeDirs(m_dataDir);
        m_registry = std::make_unique<ProviderRegistry>();
        m_settings.load(joinPath(m_dataDir, "settings.json"), m_registry->photoHostIds());
        m_registry->setRating(m_settings.adultContent ? ContentRating::Adult : ContentRating::Family);
        const std::string dbPath = joinPath(m_dataDir, "cloud-gallery.sqlite");
        if (!m_db.open(dbPath, error))
        {
            return false;
        }
        m_loader = std::make_unique<ImageLoader>(m_cacheDir, int64_t(m_settings.cacheLimitMb) * 1024 * 1024);
        m_loader->setPosterDir(joinPath(m_dataDir, "video-posters"));
        m_queue = std::make_unique<UploadQueue>(m_db, *m_registry);
        m_loader->onModifiedCopy = [this, alive = m_alive](const std::string &imageId, const std::string &hostId, const std::string &sha)
        {
            MainQueue::post([this, alive, imageId, hostId, sha]
            {
                if (!*alive)
                {
                    return;
                }
                // remember it as a non-original copy: it is loaded with its own checksum and no longer counts as the original
                for (ImageHostRow h : m_db.imageHosts(imageId))
                {
                    if (h.hostId == hostId && h.variantSha.empty())
                    {
                        h.variantSha = sha;
                        h.extra["full_size"] = true; // same dimensions as the original: preferred over compressed copies
                        m_db.saveImageHost(h);
                        log::warn("loader", hostId + " stores a re-encoded copy of " + imageId + ", not the original bytes");
                    }
                }
                if (auto img = m_db.image(imageId))
                {
                    refreshSource(*img);
                }
            });
        };
        m_preparePool = std::make_unique<ThreadPool>(2, false, true); // decode/encode is CPU heavy: 2 low-priority threads
        // imports get their own workers: a folder of 2000 files must not hold up video restores, saves and cache work
        m_importPool = std::make_unique<ThreadPool>(2, false, true);
        m_queue->cachedOriginal = [this](const std::string &sha)
        {
            return m_loader->fullPath(sha);
        };
        m_queue->restoreBest = [this](const std::string &imageId, std::string *error)
        {
            return m_loader->cacheBest(imageId, error); // Sync: best resolution only, no compressed copies
        };
        m_queue->bestCopy = [this](const std::string &imageId, std::string *error)
        {
            return m_loader->bestCopy(imageId, error);
        };
        m_queue->verifyCopies = [this](const std::string &imageId)
        {
            return m_loader->verifyCopies(imageId); // Sync: every host copy is downloaded and checked
        };
        m_queue->onCopiesGone = [this](const ImageRow &img, const std::vector<GoneCopy> &gone)
        {
            copiesGone(img, gone);
        };
        m_queue->onVerifyDone = [this]
        {
            toast(m_syncGone > 0 ? "Sync checked every copy on the hosts: " + std::to_string(m_syncGone) + (m_syncGone == 1 ? " copy was" : " copies were") + " missing and " + (m_syncGone == 1 ? "is" : "are") + " uploaded again" : "Sync checked every copy on the hosts: all of them are there");
            m_syncGone = 0;
        };
        m_queue->restoreSource = [this](const std::string &imageId, std::string *error)
        {
            return m_loader->ensureCached(imageId, error); // runs on an UploadQueue worker, never on the UI thread
        };
        m_queue->workDir = stagingDir();
        m_queue->onImageComplete = [this](const ImageRow &img)
        {
            for (ImageHostRow h : m_db.imageHosts(img.id))
            {
                if (h.variantPath.empty())
                {
                    continue;
                }
                if (fileExists(h.variantPath))
                {
                    if (h.status == HostStatus::Ok)
                    {
                        m_loader->adoptFile(h.variantSha, h.variantPath); // moved, not copied
                    }
                    else
                    {
                        removeFile(h.variantPath);
                    }
                }
                h.variantPath.clear();
                m_db.saveImageHost(h);
            }
            // the staged copy is released (DB, sources) only once the file is in the cache: otherwise a thumbnail
            // asked for meanwhile would be downloaded from a host
            auto released = [this, alive = m_alive, id = img.id, video = isVideoMime(img.mime)]
            {
                if (!*alive)
                {
                    return;
                }
                m_db.clearStaged(id);
                if (video)
                {
                    retryTexture(id, 256);
                    retryTexture(id, 512);
                }
                refreshImage(id);
            };
            if (!img.stagedPath.empty() && fileExists(img.stagedPath))
            {
                if (!isVideoMime(img.mime) || m_settings.videoCache) // with the video cache off an uploaded video is only on Catbox
                {
                    m_loader->adoptFile(img.sha256, img.stagedPath, released);
                    return;
                }
                removeFile(img.stagedPath);
            }
            released();
        };
        m_queue->onImageChanged = [this](const std::string &galleryId, const std::string &imageId)
        {
            if (galleryId == m_current || virtualView())
            {
                refreshImage(imageId);
            }
            else if (auto img = m_db.image(imageId))
            {
                refreshSource(*img);
            }
            m_galleriesDirty = true;
        };
        m_queue->onGalleryChanged = [this](const std::string &)
        {
            m_galleriesDirty = true;
        };
        m_queue->onFailed = [this](const std::string &file, const std::string &host, const std::string &err)
        {
            toast(file + " → " + host + ": " + err);
        };

        reshuffle();
        refreshAllSources();
        reloadGalleries();
        if (!m_galleries.empty())
        {
            selectGallery(m_galleries.front().id);
        }
        const SDL_PropertiesID props = SDL_GetRendererProperties(m_renderer);
        m_maxTexture = int(SDL_GetNumberProperty(props, SDL_PROP_RENDERER_MAX_TEXTURE_SIZE_NUMBER, 8192));
        m_queue->setPaused(m_settings.uploadsPaused);
        applyUploadPacing();
        m_queue->start();
        if (m_db.upgradedFrom() > 0 && m_db.upgradedFrom() < 5)
        {
            // schema v5 removed the Catbox copies of photos: bring photos left with fewer than 2 copies back up on the photo hosts
            SyncService sync(m_db, *m_registry, *m_loader, *m_queue);
            sync.setPhotoHosts(m_settings.enabledInOrder());
            const SyncReport report = sync.queueUnderReplicated();
            if (report.queued + report.retried > 0)
            {
                toast("Catbox now keeps videos only: " + std::to_string(report.checked) + " photos are being copied to other hosts");
            }
            m_galleriesDirty = m_imagesDirty = true;
        }
        log::info("app", std::string(kAppName) + " " + kAppVersion + " started, data " + m_dataDir);
        return true;
    }

    bool App::busy() const
    {
        const bool restoring = std::any_of(m_videoRestores.begin(), m_videoRestores.end(), [](const auto &kv) { return kv.second->state == VideoRestore::State::Running && kv.second->downloading(); });
        return restoring || m_queue->busy() || m_importing > 0 || m_listingFolders > 0 || m_viewer.playing || m_viewer.slideshow || std::any_of(m_textures.begin(), m_textures.end(), [](const auto &kv) { return kv.second.loading; });
    }

    void App::refreshAllSources()
    {
        std::map<std::string, std::vector<ImageHostRow>> hosts;
        for (ImageHostRow &h : m_db.allImageHosts())
        {
            hosts[h.imageId].push_back(std::move(h));
        }
        for (const ImageRow &img : m_db.allImages())
        {
            refreshSource(img, hosts[img.id]);
        }
    }

    void App::refreshSource(const ImageRow &img)
    {
        refreshSource(img, m_db.imageHosts(img.id));
    }

    void App::refreshSource(const ImageRow &img, const std::vector<ImageHostRow> &hosts)
    {
        ImageSource src;
        src.sha256 = img.sha256;
        src.stagedPath = img.stagedPath;
        src.isVideo = isVideoMime(img.mime);
        src.width = img.width;
        src.height = img.height;

        // priority order (incl. disabled hosts): the original, then full-size copies a host re-encoded, then compressed copies
        auto rank = [](const ImageHostRow &h)
        {
            if (h.variantSha.empty())
            {
                return 0;
            }
            return h.extra.value("full_size", false) ? 1 : 2;
        };
        for (int wanted = 0; wanted < 3; ++wanted)
        {
            for (const auto &hostId : m_settings.hostOrder)
            {
                for (const auto &h : hosts)
                {
                    if (h.hostId == hostId && h.status == HostStatus::Ok && !h.imageUrl.empty() && rank(h) == wanted)
                    {
                        src.urls.push_back({h.hostId, h.imageUrl, wanted == 0 ? img.sha256 : h.variantSha, wanted < 2});
                    }
                }
            }
        }
        m_loader->setSource(img.id, src);
    }

    void App::reloadGalleries()
    {
        m_galleries = m_db.galleries();
        m_currentHosts = virtualView() || m_current.empty() ? std::vector<std::string>{} : m_db.galleryHostIds(m_current);
        applySortToGalleries();
        m_galleriesDirty = false;
        m_lastGalleriesReload = nowMs();
        if (virtualView())
        {
            m_imagesDirty = true; // follows the gallery order
        }
    }

    void App::applySortToGalleries()
    {
        const std::string &s = m_settings.gallerySort;
        if (s == "name")
        {
            std::stable_sort(m_galleries.begin(), m_galleries.end(), [](const auto &a, const auto &b) { return naturalCompare(a.name, b.name) < 0; });
        }
        else if (s == "newest")
        {
            std::stable_sort(m_galleries.begin(), m_galleries.end(), [](const auto &a, const auto &b) { return a.createdAt > b.createdAt; });
        }
        else if (s == "oldest")
        {
            std::stable_sort(m_galleries.begin(), m_galleries.end(), [](const auto &a, const auto &b) { return a.createdAt < b.createdAt; });
        }
        else if (s == "updated")
        {
            std::stable_sort(m_galleries.begin(), m_galleries.end(), [](const auto &a, const auto &b) { return a.updatedAt > b.updatedAt; });
        }
    }

    void App::reloadImages()
    {
        m_images.clear();
        if (searchMode())
        {
            // every gallery, photos and videos, by file name
            std::map<std::string, std::vector<ImageHostRow>> hosts;
            for (ImageHostRow &h : m_db.allImageHosts())
            {
                hosts[h.imageId].push_back(std::move(h));
            }
            m_shownSearch = trim(m_search);
            for (const GalleryRow &gal : m_galleries)
            {
                for (ImageRow &r : m_db.images(gal.id))
                {
                    if (m_shownSearch.empty() || !containsI(r.originalFilename, m_shownSearch))
                    {
                        continue;
                    }
                    ImageItem it;
                    it.hosts = hosts[r.id];
                    if (isVideoMime(r.mime))
                    {
                        it.parts = m_db.mediaParts(r.id);
                        it.partHosts = m_db.partHostsForImage(r.id);
                        it.hosts.clear();
                    }
                    it.row = std::move(r);
                    m_images.push_back(std::move(it));
                }
            }
        }
        else if (allMode())
        {
            std::map<std::string, std::vector<ImageHostRow>> hosts;
            for (ImageHostRow &h : m_db.allImageHosts())
            {
                hosts[h.imageId].push_back(std::move(h));
            }
            for (const GalleryRow &gal : m_galleries)
            {
                for (ImageRow &r : m_db.images(gal.id))
                {
                    if (isVideoMime(r.mime))
                    {
                        continue;
                    }
                    ImageItem it;
                    it.hosts = hosts[r.id];
                    it.row = std::move(r);
                    m_images.push_back(std::move(it));
                }
            }
        }
        else if (!m_current.empty())
        {
            auto hosts = m_db.imageHostsForGallery(m_current);
            for (ImageRow &r : m_db.images(m_current))
            {
                ImageItem it;
                it.hosts = hosts[r.id];
                if (isVideoMime(r.mime))
                {
                    it.parts = m_db.mediaParts(r.id);
                    it.partHosts = m_db.partHostsForImage(r.id);
                }
                it.row = std::move(r);
                m_images.push_back(std::move(it));
            }
        }
        applySortToImages();
        m_imagesDirty = false;
        m_lastImagesReload = nowMs();
    }

    void App::applySortToImages()
    {
        const std::string &s = imageSort();
        if (s == "name")
        {
            std::stable_sort(m_images.begin(), m_images.end(), [](const auto &a, const auto &b) { return naturalCompare(a.row.originalFilename, b.row.originalFilename) < 0; });
        }
        else if (s == "newest")
        {
            std::stable_sort(m_images.begin(), m_images.end(), [](const auto &a, const auto &b) { return a.row.createdAt > b.row.createdAt; });
        }
        else if (s == "oldest")
        {
            std::stable_sort(m_images.begin(), m_images.end(), [](const auto &a, const auto &b) { return a.row.createdAt < b.row.createdAt; });
        }
        else if (s == "size")
        {
            std::stable_sort(m_images.begin(), m_images.end(), [](const auto &a, const auto &b) { return a.row.sizeBytes > b.row.sizeBytes; });
        }
        else if (s == "random")
        {
            // keyed by id + seed: the order survives reloads (uploads finishing etc.) until reshuffled
            auto key = [seed = m_shuffleSeed](const std::string &id)
            {
                uint64_t z = std::hash<std::string>{}(id) ^ seed; // splitmix64 finaliser
                z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
                z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
                return z ^ (z >> 31);
            };
            std::sort(m_images.begin(), m_images.end(), [&](const auto &a, const auto &b) { return key(a.row.id) < key(b.row.id); });
        }
    }

    void App::reshuffle()
    {
        m_shuffleSeed = (uint64_t(SDL_GetPerformanceCounter()) << 1) ^ uint64_t(SDL_GetTicksNS()) * 0x9e3779b97f4a7c15ULL;
    }

    void App::refreshImage(const std::string &imageId)
    {
        if (auto img = m_db.image(imageId))
        {
            refreshSource(*img);
        }
        for (auto &it : m_images)
        {
            if (it.row.id == imageId)
            {
                if (auto img = m_db.image(imageId))
                {
                    it.row = *img;
                }
                it.hosts = m_db.imageHosts(imageId);
                if (isVideoMime(it.row.mime))
                {
                    it.parts = m_db.mediaParts(imageId);
                    it.partHosts = m_db.partHostsForImage(imageId);
                    it.hosts.clear();
                }
            }
        }
    }

    void App::onSearchChanged()
    {
        const std::string q = trim(m_search);
        if (q.empty())
        {
            if (searchMode())
            {
                const std::string back = m_beforeSearch;
                const bool exists = back == kAllImagesId || std::any_of(m_galleries.begin(), m_galleries.end(), [&](const GalleryRow &g) { return g.id == back; });
                m_current.clear();
                selectGallery(exists ? back : (m_galleries.empty() ? std::string() : m_galleries.front().id));
            }
            return;
        }
        if (!searchMode())
        {
            m_beforeSearch = m_current;
            resetVideo(false);
            m_viewer.open = false;
            m_current = kSearchId;
            m_selected.clear();
            m_currentHosts.clear();
        }
        if (q != m_shownSearch)
        {
            reloadImages(); // a scan of the names; quick enough to follow the typing
        }
    }

    void App::selectGallery(const std::string &id)
    {
        if (id == m_current && !m_imagesDirty)
        {
            return;
        }
        resetVideo(false);
        m_selected.clear();
        m_selectAnchor = -1;
        m_current = id;
        m_currentHosts = id == kAllImagesId || id == kSearchId || id.empty() ? std::vector<std::string>{} : m_db.galleryHostIds(id);
        m_viewer.open = false;
        reloadImages();
        m_loader->cancelPending(); // thumbnails of the previous gallery are no longer needed
        for (auto &[k, t] : m_textures)
        {
            if (t.loading)
            {
                t.loading = false, t.error.clear();
            }
        }
    }

    const GalleryRow *App::currentGallery() const
    {
        for (const auto &g : m_galleries)
        {
            if (g.id == m_current)
            {
                return &g;
            }
        }
        return nullptr;
    }

    std::string App::hostName(const std::string &id) const
    {
        const auto *p = m_registry->get(id);
        return p ? p->displayName() : id;
    }

    std::string App::createGallery(const std::string &name, std::vector<std::string> hosts)
    {
        std::vector<std::string> valid;
        for (const auto &h : hosts)
        {
            if (m_registry->photoHost(h) && std::find(valid.begin(), valid.end(), h) == valid.end())
            {
                valid.push_back(h);
            }
        }
        if (int(valid.size()) < Settings::kMinHosts)
        {
            valid = m_settings.enabledInOrder();
        }
        const std::string n = trim(name).empty() ? "New gallery" : trim(name);
        const GalleryRow g = m_db.createGallery(n, valid);
        reloadGalleries();
        selectGallery(g.id);
        return g.id;
    }

    void App::addFiles(const std::string &galleryId, const std::vector<std::string> &paths)
    {
        if (galleryId.empty() || paths.empty())
        {
            return;
        }
        // a file whose name the gallery already has (or that is being added right now) is skipped
        auto displayName = [](const std::string &path)
        {
            std::string display = fileName(path);
            if (startsWith(path, "content:")) // Android: …/document/primary%3ADCIM%2Fphoto.jpg
            {
                display = fileName(percentDecode(path)), display = display.substr(display.find_last_of(':') + 1);
            }
            return display;
        };
        std::set<std::string> taken;
        for (const ImageRow &img : m_db.images(galleryId))
        {
            taken.insert(toLower(img.originalFilename));
        }
        for (const auto &b : m_imports)
        {
            if (b->galleryId == galleryId)
            {
                taken.insert(b->names.begin(), b->names.end());
            }
        }
        std::vector<std::string> fresh;
        std::set<std::string> names;
        for (const std::string &path : paths)
        {
            const std::string key = toLower(displayName(path));
            if (!taken.count(key) && names.insert(key).second)
            {
                fresh.push_back(path);
            }
        }
        const int skipped = int(paths.size() - fresh.size());
        if (fresh.empty())
        {
            toast(paths.size() == 1 ? "“" + displayName(paths.front()) + "” is already in the gallery – skipped" : "All " + std::to_string(paths.size()) + " files are already in the gallery – skipped");
            return;
        }
        const auto hosts = m_db.galleryHostIds(galleryId);
        ImportOptions opts;
        // keep the original whenever at least one host takes it; smaller hosts get a minimally compressed copy later (size fallback), only if needed for 2 copies
        opts.maxBytes = m_registry->largestLimit(hosts);
        opts.stripMetadata = m_settings.stripMetadata;
        const std::string staging = stagingDir();
        m_importing += int(fresh.size());
        auto batch = std::make_shared<ImportBatch>();
        batch->galleryId = galleryId;
        batch->hosts = hosts;
        batch->total = int(fresh.size());
        batch->alreadyThere = skipped;
        batch->names = std::move(names);
        m_imports.push_back(batch);
        // prepared files go to the DB in batches (flushImports) and start uploading right away, instead of one big insert once every file is ready
        for (const std::string &path : fresh)
        {
            const std::string id = newUuid();
            const std::string display = displayName(path);
            const bool video = isVideoFile(startsWith(path, "content:") ? percentDecode(display) : path);
            m_importPool->submit([=]
            {
                ImportResult r{video ? prepareVideo(path, display, staging, id) : prepareImage(path, display, staging, id, opts), id, path, {}};
                if (video && r.p.ok)
                {
                    // hashing a multi-GB video takes seconds: never on the UI thread
                    r.parts = splitFileParts(id, r.p.stagedPath, kVideoPartSize);
                    if (r.parts.empty())
                    {
                        removeFile(r.p.stagedPath);
                        r.p.ok = false;
                        r.p.error = "cannot split the video into upload parts";
                    }
                }
                std::lock_guard l(batch->mutex);
                batch->ready.push_back(std::move(r));
            });
        }
    }

    void App::flushImports()
    {
        for (auto it = m_imports.begin(); it != m_imports.end();)
        {
            ImportBatch &b = **it;
            std::vector<ImportResult> ready;
            {
                std::lock_guard l(b.mutex);
                ready.swap(b.ready);
            }
            if (!ready.empty())
            {
                const bool exists = std::any_of(m_galleries.begin(), m_galleries.end(), [&](const GalleryRow &g) { return g.id == b.galleryId; });
                std::vector<ImageRow> rows;
                std::vector<ImageRow> videoRows;
                std::vector<std::vector<MediaPart>> videoParts; // parallel to videoRows
                for (ImportResult &r : ready)
                {
                    if (!r.p.ok)
                    {
                        b.errors.push_back(fileName(r.source) + ": " + r.p.error);
                        continue;
                    }
                    if (!exists)
                    {
                        removeFile(r.p.stagedPath);
                        continue;
                    }
                    // same bytes already in the library (under any name, in any gallery): add it, but say so
                    if (const auto same = b.shas.find(r.p.sha256); same != b.shas.end())
                    {
                        b.duplicates.push_back(r.p.originalFilename + " = " + same->second + " in this import");
                    }
                    b.shas.emplace(r.p.sha256, r.p.originalFilename);
                    for (const ImageRow &other : m_db.imagesWithSha(r.p.sha256))
                    {
                        const auto g = std::find_if(m_galleries.begin(), m_galleries.end(), [&](const GalleryRow &x) { return x.id == other.galleryId; });
                        b.duplicates.push_back(r.p.originalFilename + " = " + other.originalFilename + " in “" + (g != m_galleries.end() ? g->name : std::string("?")) + "”");
                        log::warn("import", "duplicate content: " + r.p.originalFilename + " is the same as " + other.originalFilename + " (" + other.id + ")");
                        break;
                    }
                    ImageRow row;
                    row.id = r.id;
                    row.galleryId = b.galleryId;
                    row.originalFilename = r.p.originalFilename;
                    row.sha256 = r.p.sha256;
                    row.mime = r.p.mime;
                    row.width = r.p.width;
                    row.height = r.p.height;
                    row.sizeBytes = r.p.sizeBytes;
                    row.stagedPath = r.p.stagedPath;
                    if (isVideoMime(row.mime))
                    {
                        videoRows.push_back(std::move(row));
                        videoParts.push_back(std::move(r.parts));
                    }
                    else
                    {
                        rows.push_back(std::move(row));
                    }
                    b.converted += r.p.converted;
                }
                m_db.insertImages(rows, b.hosts);
                std::vector<ImageItem> items; // what the shown list gains
                for (const ImageRow &row : rows)
                {
                    ImageItem it;
                    it.row = row;
                    for (const std::string &hostId : b.hosts)
                    {
                        ImageHostRow h;
                        h.imageId = row.id;
                        h.hostId = hostId;
                        it.hosts.push_back(std::move(h)); // just inserted as pending
                    }
                    refreshSource(row, it.hosts);
                    items.push_back(std::move(it));
                }
                for (size_t i = 0; i < videoRows.size(); ++i)
                {
                    ImageRow &row = videoRows[i];
                    m_db.insertVideo(row, std::move(videoParts[i])); // parts were hashed on the import worker
                    refreshSource(row);
                    ImageItem it;
                    it.row = row;
                    it.parts = m_db.mediaParts(row.id);
                    it.partHosts = m_db.partHostsForImage(row.id);
                    items.push_back(std::move(it));
                }
                const int added = int(items.size());
                b.added += added;
                b.done += int(ready.size());
                m_importing -= int(ready.size());
                if (added > 0)
                {
                    showImported(b.galleryId, std::move(items));
                    m_galleriesDirty = true;
                    m_queue->kick();
                }
            }
            if (b.done < b.total)
            {
                ++it;
                continue;
            }
            if (b.galleryId == m_current || virtualView())
            {
                m_imagesDirty = true; // one full reload when the import is done: exact order and states
            }
            std::string msg = "Added " + std::to_string(b.added) + (b.added == 1 ? " image" : " images") + ", uploading to " + std::to_string(b.hosts.size()) + " hosts";
            if (b.converted)
            {
                msg += " (" + std::to_string(b.converted) + " converted)";
            }
            if (!b.duplicates.empty())
            {
                const size_t shown = std::min<size_t>(b.duplicates.size(), 4);
                std::vector<std::string> list(b.duplicates.begin(), b.duplicates.begin() + long(shown));
                msg += "\nWarning: " + std::to_string(b.duplicates.size()) + (b.duplicates.size() == 1 ? " file is" : " files are") + " already in the library with the same content: " + join(list, ", ") + (b.duplicates.size() > shown ? ", …" : "");
            }
            if (b.alreadyThere)
            {
                msg += "\nSkipped " + std::to_string(b.alreadyThere) + " already in the gallery";
            }
            if (!b.errors.empty())
            {
                msg += "\nSkipped: " + join(b.errors, ", ");
            }
            toast(msg);
            it = m_imports.erase(it);
        }
    }

    void App::showImported(const std::string &galleryId, std::vector<ImageItem> items)
    {
        if (searchMode())
        {
            m_imagesDirty = true; // results are filtered by name: the normal (throttled) reload
            return;
        }
        if (allMode())
        {
            std::erase_if(items, [](const ImageItem &it) { return isVideoMime(it.row.mime); }); // "All images" shows photos only
        }
        else if (galleryId != m_current)
        {
            return;
        }
        if (items.empty())
        {
            return;
        }
        // a full reload of thousands of items every half second made big imports stutter: append and re-sort instead
        const std::string viewing = m_viewer.open && m_viewer.index >= 0 && m_viewer.index < int(m_images.size()) ? m_images[size_t(m_viewer.index)].row.id : std::string();
        for (ImageItem &it : items)
        {
            m_images.push_back(std::move(it));
        }
        applySortToImages();
        if (!viewing.empty())
        {
            for (size_t i = 0; i < m_images.size(); ++i)
            {
                if (m_images[i].row.id == viewing)
                {
                    m_viewer.index = int(i); // the viewer keeps showing the same item
                    break;
                }
            }
        }
    }

    void App::renameGallery(const std::string &id, const std::string &name)
    {
        if (trim(name).empty())
        {
            return;
        }
        m_db.renameGallery(id, trim(name));
        reloadGalleries();
    }

    void App::startRenameImage(const std::string &imageId)
    {
        const auto img = m_db.image(imageId);
        if (!img)
        {
            return;
        }
        const std::string name = img->originalFilename;
        const size_t dot = name.rfind('.');
        const bool hasSuffix = dot != std::string::npos && dot > 0 && dot + 1 < name.size();
        m_dialog.targetId = imageId;
        m_dialog.text = hasSuffix ? name.substr(0, dot) : name;
        m_dialog.suffix = hasSuffix ? name.substr(dot) : std::string();
        m_dialog.title = isVideoMime(img->mime) ? "Rename video" : "Rename image";
        openDialog(Dialog::RenameImage);
    }

    void App::renameImage(const std::string &imageId, const std::string &baseName)
    {
        std::string base = trim(baseName);
        for (char &c : base)
        {
            if (c == '/' || c == '\\' || static_cast<unsigned char>(c) < 0x20)
            {
                c = '_'; // the name is also used for "Save original…"
            }
        }
        const auto img = m_db.image(imageId);
        if (base.empty() || !img)
        {
            return;
        }
        const size_t dot = img->originalFilename.rfind('.');
        const std::string suffix = dot != std::string::npos && dot > 0 && dot + 1 < img->originalFilename.size() ? img->originalFilename.substr(dot) : std::string();
        const std::string name = base + suffix;
        if (name == img->originalFilename)
        {
            return;
        }
        m_db.renameImage(imageId, name);
        reloadImages(); // the name sort may move it
        if (m_viewer.open)
        {
            for (size_t i = 0; i < m_images.size(); ++i)
            {
                if (m_images[i].row.id == imageId)
                {
                    m_viewer.index = int(i);
                }
            }
        }
        m_galleriesDirty = true;
        toast("Renamed to " + name);
    }

    void App::deleteGallery(const std::string &id)
    {
        for (const ImageRow &img : m_db.images(id))
        {
            if (!img.stagedPath.empty())
            {
                removeFile(img.stagedPath);
            }
            for (const auto &h : m_db.imageHosts(img.id))
            {
                if (!h.variantPath.empty())
                {
                    removeFile(h.variantPath);
                }
            }
            m_loader->removeSource(img.id);
            if (isVideoMime(img.mime))
            {
                m_loader->removePosters(img.sha256);
            }
        }
        m_db.deleteGallery(id);
        reloadGalleries();
        if (m_current == id)
        {
            m_current.clear();
            selectGallery(m_galleries.empty() ? std::string() : m_galleries.front().id);
        }
        toast("Gallery deleted from the app");
    }

    void App::removeImage(const std::string &imageId)
    {
        resetVideo();
        const auto img = m_db.image(imageId);
        if (!img)
        {
            return;
        }
        if (!img->stagedPath.empty())
        {
            removeFile(img->stagedPath);
        }
        for (const auto &h : m_db.imageHosts(imageId))
        {
            if (!h.variantPath.empty())
            {
                removeFile(h.variantPath);
            }
        }
        m_db.removeImage(imageId);
        m_loader->removeSource(imageId);
        if (isVideoMime(img->mime))
        {
            m_loader->removePosters(img->sha256);
        }
        reloadImages();
        m_galleriesDirty = true;
        if (m_viewer.open && m_viewer.index >= int(m_images.size()))
        {
            m_viewer.index = int(m_images.size()) - 1;
        }
        if (m_images.empty())
        {
            m_viewer.open = false;
        }
    }

    void App::removeImages(const std::vector<std::string> &ids)
    {
        resetVideo();
        for (const std::string &id : ids)
        {
            const auto img = m_db.image(id);
            if (!img)
            {
                continue;
            }
            if (!img->stagedPath.empty())
            {
                removeFile(img->stagedPath);
            }
            for (const auto &h : m_db.imageHosts(id))
            {
                if (!h.variantPath.empty())
                {
                    removeFile(h.variantPath);
                }
            }
            m_db.removeImage(id);
            m_loader->removeSource(id);
            if (isVideoMime(img->mime))
            {
                m_loader->removePosters(img->sha256);
            }
        }
        m_selected.clear();
        reloadImages();
        m_galleriesDirty = true;
        m_viewer.open = m_viewer.open && !m_images.empty();
        m_viewer.index = std::clamp(m_viewer.index, 0, std::max(0, int(m_images.size()) - 1));
        toast("Removed " + std::to_string(ids.size()) + (ids.size() == 1 ? " item" : " items") + " from the app");
    }

    void App::moveImages(const std::vector<std::string> &ids, const std::string &galleryId)
    {
        const int moved = m_db.moveImages(ids, galleryId);
        for (const std::string &id : ids)
        {
            refreshImage(id);
        }
        m_selected.clear();
        m_selectAnchor = -1;
        reloadGalleries();
        reloadImages();
        if (m_viewer.open)
        {
            m_viewer.open = !m_images.empty();
            m_viewer.index = std::clamp(m_viewer.index, 0, std::max(0, int(m_images.size()) - 1));
        }
        const auto target = m_db.gallery(galleryId);
        toast("Moved " + std::to_string(moved) + (moved == 1 ? " item" : " items") + " to “" + (target ? target->name : std::string("?")) + "”");
        m_queue->kick();
    }

    void App::openMoveMenu(Ui &ui, std::vector<std::string> ids, float x, float y)
    {
        std::set<std::string> from;
        for (const std::string &id : ids)
        {
            if (auto img = m_db.image(id))
            {
                from.insert(img->galleryId);
            }
        }
        std::vector<MenuItem> items;
        for (const GalleryRow &g : m_galleries)
        {
            MenuItem m{g.name, "images", [this, ids, gid = g.id] { moveImages(ids, gid); }};
            m.enabled = !(from.size() == 1 && from.count(g.id)); // already there
            items.push_back(m);
        }
        if (items.empty())
        {
            return;
        }
        ui.openMenu(x, y, std::move(items), 260);
    }

    void App::toggleSelected(int index, bool range)
    {
        if (index < 0 || index >= int(m_images.size()))
        {
            return;
        }
        if (range && m_selectAnchor >= 0 && m_selectAnchor < int(m_images.size()))
        {
            for (int i = std::min(index, m_selectAnchor); i <= std::max(index, m_selectAnchor); ++i)
            {
                m_selected.insert(m_images[size_t(i)].row.id);
            }
            return;
        }
        const std::string &id = m_images[size_t(index)].row.id;
        if (!m_selected.erase(id))
        {
            m_selected.insert(id);
        }
        m_selectAnchor = index;
    }

    std::vector<std::string> App::selectedIds() const
    {
        std::vector<std::string> out;
        for (const ImageItem &it : m_images)
        {
            if (m_selected.count(it.row.id))
            {
                out.push_back(it.row.id);
            }
        }
        return out;
    }

    void App::setCover(const std::string &imageId)
    {
        if (auto img = m_db.image(imageId))
        {
            m_db.setCover(img->galleryId, imageId);
            m_galleriesDirty = true;
            toast("Set as gallery cover");
        }
    }

    void App::retryFailed(const std::string &galleryId)
    {
        const int n = m_db.retryFailed(galleryId);
        reloadImages();
        m_galleriesDirty = true;
        m_queue->kick();
        toast(n ? "Retrying " + std::to_string(n) + " uploads" : "Nothing to retry");
    }

    void App::setUploadsPaused(bool paused)
    {
        m_settings.uploadsPaused = paused;
        m_settings.save();
        m_queue->setPaused(paused);
        toast(paused ? "Uploads paused – running ones finish, new ones wait" : "Uploads resumed");
    }

    std::string App::stagingDir() const
    {
        // Next to the cache (~/.cache/cloud-gallery/staging): bulky files that are not settings or the library, and
        // on the same disk as the cache, so a finished upload is moved into it by a rename. Files staged earlier
        // (in the app data folder) keep their full path in the database and upload from there until they are done.
#ifdef SDL_PLATFORM_ANDROID
        return joinPath(m_dataDir, "staging"); // Android may empty the cache folder when storage runs low
#else
        return joinPath(m_cacheDir, "staging");
#endif
    }

    void App::applyUploadPacing()
    {
        m_queue->setPacing(m_settings.uploadsPerHost, m_settings.uploadPauseSec);
        HttpSession::setUploadLimit(int64_t(m_settings.uploadSpeedKBs) * 1024);
    }

    void App::clearFailedUploads()
    {
        const int n = m_statFailed + m_statWarning;
        confirm("Clear " + std::to_string(n) + (n == 1 ? " failed upload?" : " failed uploads?"), "The app stops trying these copies and removes them from the queue. Images keep their other copies. Warning: a photo or video part that failed everywhere is then stored on this computer only (and lost if the local copy or cache is deleted). Sync queues them again only for items that have fewer than 2 copies.", "Clear", [this]
        {
            const int cleared = m_db.clearFailed();
            reloadImages();
            m_galleriesDirty = true;
            m_lastStats = 0;
            toast("Cleared " + std::to_string(cleared) + (cleared == 1 ? " failed upload" : " failed uploads"));
        });
    }

    void App::syncAll()
    {
        if (!m_registry || !m_loader || !m_queue)
        {
            return;
        }
        SyncService sync(m_db, *m_registry, *m_loader, *m_queue);
        sync.setPhotoHosts(m_settings.enabledInOrder());
        const SyncReport report = sync.checkAndQueue();
        reloadImages();
        reloadGalleries();
        m_galleriesDirty = m_imagesDirty = true;
        m_lastStats = 0;
        const int inProgress = report.queued + report.retried + report.alreadyPending;
        std::string msg = "Sync: " + std::to_string(report.checked) + " checked, " + std::to_string(report.complete) + " complete, " + std::to_string(inProgress) + " queued/retrying";
        if (report.failed > 0)
        {
            msg += ", " + std::to_string(report.failed) + " failed – " + log::failedLogPath();
        }
        toast(msg);
    }

    void App::openGalleryHosts(const std::string &galleryId)
    {
        m_dialog.targetId = galleryId;
        m_dialog.hosts = m_db.galleryHostIds(galleryId);
        m_dialog.hostsBefore = m_dialog.hosts;
        const auto g = m_db.gallery(galleryId);
        m_dialog.text = g ? g->name : std::string();
        openDialog(Dialog::GalleryHosts);
    }

    void App::setGalleryHosts(const std::string &galleryId, const std::vector<std::string> &hosts)
    {
        std::vector<std::string> valid;
        for (const auto &h : m_settings.hostOrder)
        {
            if (m_registry->photoHost(h) && std::find(hosts.begin(), hosts.end(), h) != hosts.end())
            {
                valid.push_back(h);
            }
        }
        if (int(valid.size()) < Settings::kMinHosts)
        {
            return;
        }
        const int queued = m_db.setGalleryHosts(galleryId, valid);
        for (const ImageRow &img : m_db.images(galleryId))
        {
            refreshSource(img);
        }
        if (galleryId == m_current)
        {
            m_currentHosts = valid;
        }
        reloadImages();
        m_galleriesDirty = true;
        m_lastStats = 0;
        m_queue->kick();
        toast(queued > 0 ? "Gallery hosts saved · " + std::to_string(queued) + (queued == 1 ? " photo is" : " photos are") + " being uploaded to the new host" : "Gallery hosts saved");
    }

    void App::copiesGone(const ImageRow &img, const std::vector<GoneCopy> &gone)
    {
        // a copy the host deleted: an enabled host gets it again, a disabled one keeps it as failed (Retry uploads it)
        int n = 0;
        for (ImageHostRow h : m_db.imageHosts(img.id))
        {
            const auto it = std::find_if(gone.begin(), gone.end(), [&](const GoneCopy &g) { return g.hostId == h.hostId && g.url == h.imageUrl; });
            if (it == gone.end() || h.status != HostStatus::Ok)
            {
                continue; // changed meanwhile
            }
            const bool enabled = std::find(m_settings.enabledHosts.begin(), m_settings.enabledHosts.end(), h.hostId) != m_settings.enabledHosts.end();
            log::fail("sync", "media=\"" + img.originalFilename + "\" id=" + img.id + " host=" + h.hostId + " phase=verify error=" + it->reason + " url=" + h.imageUrl);
            h.imageUrl.clear();
            h.thumbUrl.clear();
            h.pageUrl.clear();
            h.deleteUrl.clear();
            h.variantSha.clear();
            h.variantPath.clear();
            h.extra.erase("full_size");
            h.attempts = 0;
            h.nextAttemptAt = 0;
            h.status = enabled ? HostStatus::Pending : HostStatus::Failed;
            h.error = enabled ? std::string() : it->reason;
            m_db.saveImageHost(h);
            ++n;
        }
        if (n == 0)
        {
            return;
        }
        m_syncGone += n;
        refreshSource(img);
        m_galleriesDirty = m_imagesDirty = true;
        m_lastStats = 0;
        m_queue->kick();
    }

    void App::commitImageOrder()
    {
        if (virtualView())
        {
            return; // "All images" and search results have no order of their own
        }
        std::vector<std::string> ids;
        for (const auto &it : m_images)
            ids.push_back(it.row.id);
        m_db.setImageOrder(m_current, ids);
    }

    void App::commitGalleryOrder()
    {
        std::vector<std::string> ids;
        for (const auto &g : m_galleries)
        {
            ids.push_back(g.id);
        }
        m_db.setGalleryOrder(ids);
    }

    std::vector<std::pair<std::string, std::string>> App::galleryLinks(const std::string &galleryId) const
    {
        std::vector<std::pair<std::string, std::string>> out;
        for (const auto &gh : m_db.galleryHosts(galleryId))
        {
            if (!gh.galleryUrl.empty())
            {
                out.emplace_back(hostName(gh.hostId), gh.galleryUrl);
            }
        }
        return out;
    }

    std::string App::imageCode(const ImageItem &it, const std::string &format) const
    {
        if (isVideoMime(it.row.mime))
        {
            std::vector<std::string> links;
            for (const MediaPart &part : it.parts)
            {
                for (const PartHostRow &h : it.partHosts)
                {
                    if (h.partId == part.id && h.hostId == kVideoHostId && h.status == HostStatus::Ok && !h.url.empty())
                    {
                        links.push_back(h.url);
                        break;
                    }
                }
            }
            return join(links, "\n");
        }
        for (const auto &hostId : m_settings.hostOrder)
        {
            for (const auto &h : it.hosts)
            {
                if (h.hostId != hostId || h.status != HostStatus::Ok)
                {
                    continue;
                }
                const std::string page = h.pageUrl.empty() ? h.imageUrl : h.pageUrl;
                const std::string thumb = h.thumbUrl.empty() ? h.imageUrl : h.thumbUrl;
                if (format == "bbcode")
                {
                    return "[url=" + page + "][img]" + thumb + "[/img][/url]";
                }
                if (format == "html")
                {
                    return "<a href=\"" + page + "\"><img src=\"" + thumb + "\" alt=\"\"></a>";
                }
                return h.imageUrl;
            }
        }
        return {};
    }

    std::string App::galleryCode(const std::string &galleryId, const std::string &format)
    {
        std::vector<std::string> parts;
        if (galleryId == kAllImagesId || galleryId == kSearchId)
        {
            for (const ImageItem &it : m_images)
            {
                const std::string c = imageCode(it, format);
                if (!c.empty())
                {
                    parts.push_back(c);
                }
            }
            return join(parts, format == "bbcode" ? " " : "\n");
        }
        const auto byImage = m_db.imageHostsForGallery(galleryId);
        for (const ImageRow &r : m_db.images(galleryId))
        {
            ImageItem it;
            it.row = r;
            auto f = byImage.find(r.id);
            if (f != byImage.end())
            {
                it.hosts = f->second;
            }
            if (isVideoMime(it.row.mime))
            {
                it.parts = m_db.mediaParts(r.id);
                it.partHosts = m_db.partHostsForImage(r.id);
            }
            const std::string c = imageCode(it, format);
            if (!c.empty())
            {
                parts.push_back(c);
            }
        }
        return join(parts, format == "bbcode" ? " " : "\n");
    }

    void App::toast(const std::string &msg)
    {
        m_toast.text = msg;
        m_toast.until = SDL_GetTicks() / 1000.0 + std::max(2.5, msg.size() * 0.06);
    }

    void App::copy(const std::string &text, const std::string &what)
    {
        if (text.empty())
        {
            toast("Link not available yet");
            return;
        }
        SDL_SetClipboardText(text.c_str());
        toast(what.empty() ? "Copied" : "Copied: " + what);
    }

    void App::openUrl(const std::string &url)
    {
        SDL_OpenURL(url.c_str());
    }

    void App::setTheme(bool dark)
    {
        m_settings.darkTheme = dark;
        m_settings.save();
    }

    bool App::exportLibrary(const std::string &path, bool secrets, std::string *message)
    {
        int images = 0;
        const Json data = m_db.exportData(secrets, &images);
        const std::string s = data.dump(2);
        if (!writeFileAtomic(path, s.data(), s.size(), secrets))
        {
            *message = "Cannot write " + path;
            return false;
        }
        *message = "Exported " + std::to_string(data["galleries"].size()) + " galleries with " + std::to_string(images) + " images";
        return true;
    }

    bool App::importLibrary(const std::string &path, std::string *message)
    {
        const auto bytes = readFile(path);
        if (!bytes)
        {
            *message = "Cannot read " + path;
            return false;
        }
        const Json data = Json::parse(bytes->begin(), bytes->end(), nullptr, false);
        if (data.is_discarded())
        {
            *message = "Not a valid Cloud Gallery file";
            return false;
        }
        ImportStats st;
        std::string err;
        if (!m_db.importData(data, &st, &err))
        {
            *message = "Import failed: " + err;
            return false;
        }
        refreshAllSources();
        reloadGalleries();
        if (m_current.empty() && !m_galleries.empty())
        {
            selectGallery(m_galleries.front().id);
        }
        else
        {
            reloadImages();
        }
        *message = "Imported: " + std::to_string(st.galleriesAdded) + " new galleries, " + std::to_string(st.galleriesUpdated) + " updated, " + std::to_string(st.imagesAdded) + " new images, " + std::to_string(st.linksAdded) + " links";
        return true;
    }

    namespace
    {
        struct DialogCtx
        {
            App *app;
            std::function<void(App &, std::vector<std::string>)> done;
        };

        void SDLCALL dialogCallback(void *userdata, const char *const *files, int)
        {
            auto *ctx = static_cast<DialogCtx *>(userdata);
            std::vector<std::string> list;
            if (files)
            {
                for (int i = 0; files[i]; ++i)
                {
                    list.emplace_back(files[i]);
                }
            }
            
            // may be called on another thread
            MainQueue::post([ctx, list = std::move(list)]
            {
                if (!list.empty())
                {
                    ctx->done(*ctx->app, list);
                }
                delete ctx;
            });
        }

        const SDL_DialogFileFilter kImageFilters[] = {
            {"Images and videos", "jpg;jpeg;png;gif;bmp;tga;webp;mp4;mov;m4v;webm;mkv;avi;mpg;mpeg;m2v;m2ts;mts;ts;3gp;3g2;flv;vob;wmv;asf;ogv"},
            {"Images", "jpg;jpeg;png;gif;bmp;tga;webp"},
            {"Videos", "mp4;mov;m4v;webm;mkv;avi;mpg;mpeg;m2v;m2ts;mts;ts;3gp;3g2;flv;vob;wmv;asf;ogv"},
            {"All files", "*"},
        };
        const SDL_DialogFileFilter kLibraryFilters[] = {{"Cloud Gallery library", "cgallery;bambox"}, {"All files", "*"}};
    }

    void App::chooseFilesToAdd(const std::string &galleryId)
    {
        auto *ctx = new DialogCtx{this, [galleryId](App &app, std::vector<std::string> files)
        {
            app.m_settings.lastDir = parentDir(files.front());
            app.m_settings.save();
            app.addFiles(galleryId, files);
        }};
        const std::string dir = m_settings.lastDir.empty() ? std::string() : m_settings.lastDir;
        SDL_ShowOpenFileDialog(dialogCallback, ctx, m_window, kImageFilters, 4, dir.empty() ? nullptr : dir.c_str(), true);
    }

    void App::chooseExport(bool secrets)
    {
        auto *ctx = new DialogCtx{this, [secrets](App &app, std::vector<std::string> files)
        {
            std::string path = files.front();
            if (!startsWith(path, "content:") && fileSuffix(path) != "cgallery")
            {
                path += ".cgallery";
            }
            std::string msg;
            app.exportLibrary(path, secrets, &msg);
            app.toast(msg);
        }};
        char date[32];
        const std::time_t t = std::time(nullptr);
        std::strftime(date, sizeof date, "%Y-%m-%d", std::localtime(&t));
        const std::string name = joinPath(m_settings.lastDir, std::string("Cloud-Gallery-") + date + ".cgallery");
        SDL_ShowSaveFileDialog(dialogCallback, ctx, m_window, kLibraryFilters, 1, name.c_str());
    }

    void App::chooseImport()
    {
        auto *ctx = new DialogCtx{this, [](App &app, std::vector<std::string> files)
        {
            std::string msg;
            app.importLibrary(files.front(), &msg);
            app.toast(msg);
        }};
        SDL_ShowOpenFileDialog(dialogCallback, ctx, m_window, kLibraryFilters, 2, nullptr, false);
    }

    void App::chooseSaveOriginal(const std::string &imageId)
    {
        const auto img = m_db.image(imageId);
        if (!img)
        {
            return;
        }
        const bool video = isVideoMime(img->mime);
        std::string ext;
        if (video)
        {
            ext = toLower(fileSuffix(img->originalFilename));
        }
        else if (img->mime == "image/jpeg")
        {
            ext = "jpg";
        }
        else
        {
            ext = split(img->mime, '/').back();
        }
        if (ext.empty())
        {
            ext = video ? "video" : "img";
        }
        const std::string name = joinPath(m_settings.lastDir, fileBaseName(img->originalFilename) + "." + ext);
        auto *ctx = new DialogCtx{this, [imageId, video](App &app, std::vector<std::string> files)
        {
            const std::string target = files.front();
            if (video)
            {
                auto alive = app.m_alive;
                app.requestVideoSource(imageId, [&app, target, alive](std::string source, std::string sourceError)
                {
                    if (source.empty())
                    {
                        app.toast(sourceError.empty() ? "The original is not available right now" : sourceError);
                        return;
                    }
                    app.m_preparePool->submit([&app, source, target, alive]
                    {
                        bool ok = copyFile(source, target); // copying a large original must not block the UI
                        if (endsWith(source, ".download"))
                        {
                            removeFile(source); // video cache is off: the full download was only for this copy
                        }
                        MainQueue::post([&app, ok, alive]
                        {
                            if (*alive)
                            {
                                app.toast(ok ? "Saved" : "The original is not available right now");
                            }
                        });
                    });
                });
                return;
            }
            ImageLoader *loader = app.m_loader.get();
            auto alive = app.m_alive;
            app.m_preparePool->submit([loader, imageId, target, &app, alive]
            {
                std::string err;
                const Bytes b = loader->originalBytes(imageId, &err);
                const bool ok = !b.empty() && writeFileAtomic(target, b);
                MainQueue::post([&app, ok, alive]
                {
                    if (*alive)
                    {
                        app.toast(ok ? "Saved" : "The original is not available right now");
                    }
                });
            });
        }};
        SDL_ShowSaveFileDialog(dialogCallback, ctx, m_window, kImageFilters, 1, name.c_str());
    }

    TexEntry *App::texture(const std::string &imageId, int size)
    {
        const std::string key = imageId + ":" + std::to_string(size);
        TexEntry &e = m_textures[key];
        e.lastUsed = m_frameNo;
        if (e.tex || e.loading || !e.error.empty())
        {
            return &e;
        }

        e.loading = true;
        const bool thumb = size == 256 || size == 512;
        const int maxSide = thumb ? size : m_maxTexture;
        auto startLoad = [=, this]
        {
            m_loader->load(imageId, maxSide, thumb, [this, key](Bitmap bmp, std::string error)
            {
                auto it = m_textures.find(key);
                if (it == m_textures.end())
                {
                    return;
                }
                TexEntry &t = it->second;
                if (!bmp.valid())
                {
                    t.loading = false;
                    t.error = error.empty() ? "unavailable" : error;
                    log::warn("image", key + ": " + t.error);
                    return;
                }
                // stays "loading" (shimmer) until uploadTextures() creates the texture: a few per frame, not all at once
                m_texUploads.emplace_back(key, std::move(bmp));
            });
        };
        startLoad();
        return &e;
    }

    void App::uploadTextures()
    {
        // fast scrolling through thousands of thumbnails finishes many decodes at once; creating all their textures
        // in one frame made it stutter. Full images (viewer) first, then thumbnails within a small time budget.
        if (m_texUploads.empty())
        {
            return;
        }
        std::stable_partition(m_texUploads.begin(), m_texUploads.end(), [](const auto &u) { return endsWith(u.first, ":0"); });
        const uint64_t start = SDL_GetTicksNS();
        int done = 0;
        while (!m_texUploads.empty())
        {
            if (done > 0 && (done >= 12 || SDL_GetTicksNS() - start > 4'000'000))
            {
                break; // the rest in the next frames
            }
            auto [key, bmp] = std::move(m_texUploads.front());
            m_texUploads.pop_front();
            ++done;
            auto it = m_textures.find(key);
            if (it == m_textures.end())
            {
                continue; // evicted meanwhile
            }
            TexEntry &t = it->second;
            t.loading = false;
            t.tex = SDL_CreateTexture(m_renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, bmp.w, bmp.h);
            if (!t.tex)
            {
                t.error = SDL_GetError();
                continue;
            }
            SDL_UpdateTexture(t.tex, nullptr, bmp.rgba.data(), bmp.w * 4);
            SDL_SetTextureBlendMode(t.tex, SDL_BLENDMODE_BLEND);
            SDL_SetTextureScaleMode(t.tex, SDL_SCALEMODE_LINEAR);
            t.w = bmp.w;
            t.h = bmp.h;
        }
    }

    void App::refresh()
    {
        m_loader->resetCooldowns();
        for (auto it = m_textures.begin(); it != m_textures.end();)
        {
            it = (!it->second.tex && !it->second.loading) ? m_textures.erase(it) : std::next(it);
        }
        refreshAllSources();
        reloadGalleries();
        reloadImages();
        m_queue->kick();
        m_lastStats = 0;
        toast("Refreshed");
    }

    void App::retryTexture(const std::string &imageId, int size)
    {
        auto it = m_textures.find(imageId + ":" + std::to_string(size));
        if (it != m_textures.end() && !it->second.tex)
        {
            m_textures.erase(it);
        }
    }

    App::CacheSets App::cacheSets() const
    {
        CacheSets sets;
        std::map<std::string, std::vector<ImageHostRow>> hosts;
        for (ImageHostRow &h : m_db.allImageHosts())
        {
            hosts[h.imageId].push_back(std::move(h));
        }
        for (const ImageRow &img : m_db.allImages())
        {
            const bool staged = !img.stagedPath.empty() && fileExists(img.stagedPath);
            if (isVideoMime(img.mime))
            {
                sets.videos.insert(img.sha256);
                const auto parts = m_db.mediaParts(img.id);
                const auto links = m_db.partHostsForImage(img.id);
                const bool onCatbox = !parts.empty() && std::all_of(parts.begin(), parts.end(), [&](const MediaPart &p) { return std::any_of(links.begin(), links.end(), [&](const PartHostRow &h) { return h.partId == p.id && h.hostId == kVideoHostId && h.status == HostStatus::Ok && !h.url.empty(); }); });
                if (!onCatbox && !staged)
                {
                    sets.keep.insert(img.sha256); // the only complete copy
                }
                continue;
            }
            sets.photos.insert(img.sha256);
            bool exactOnHost = false;
            for (const ImageHostRow &h : hosts[img.id])
            {
                if (h.status != HostStatus::Ok || h.imageUrl.empty())
                {
                    continue;
                }
                if (h.variantSha.empty())
                {
                    exactOnHost = true;
                }
                else
                {
                    sets.photos.insert(h.variantSha);
                }
            }
            if (!exactOnHost && !staged)
            {
                sets.keep.insert(img.sha256); // no host has these exact bytes: deleting would lose the original
            }
        }
        return sets;
    }

    void App::clearCache(CacheKind kind)
    {
        CacheSets sets = cacheSets();
        std::set<std::string> only;
        if (kind == CacheKind::Photos)
        {
            only = sets.photos;
        }
        else if (kind == CacheKind::Videos)
        {
            only = sets.videos;
        }
        if (kind != CacheKind::All && only.empty())
        {
            toast(kind == CacheKind::Photos ? "There are no photos in the cache" : "There are no videos in the cache");
            return;
        }
        int kept = 0;
        for (const std::string &sha : sets.keep)
        {
            kept += (only.empty() || only.count(sha)) && fileExists(m_loader->fullPath(sha));
        }
        // the shown thumbnails of the cleared items must go too, or they look as if the files were still there
        std::set<std::string> ids;
        for (const ImageRow &img : m_db.allImages())
        {
            const bool video = isVideoMime(img.mime);
            if (kind == CacheKind::All || (kind == CacheKind::Videos) == video)
            {
                ids.insert(img.id);
            }
        }
        for (auto it = m_textures.begin(); it != m_textures.end();)
        {
            const std::string id = it->first.substr(0, it->first.rfind(':'));
            if (ids.count(id) && !it->second.loading)
            {
                if (it->second.tex)
                {
                    SDL_DestroyTexture(it->second.tex);
                }
                it = m_textures.erase(it);
            }
            else
            {
                ++it;
            }
        }
        const char *what = kind == CacheKind::All ? "Cache" : kind == CacheKind::Photos ? "Photo cache" : "Video cache";
        ImageLoader *loader = m_loader.get();
        auto alive = m_alive;
        m_preparePool->submit([this, loader, alive, only, keep = std::move(sets.keep), kept, what]
        {
            const int removed = loader->clearCache(only, keep);
            MainQueue::post([this, alive, removed, kept, what]
            {
                if (*alive)
                {
                    toast(std::string(what) + " cleared: " + std::to_string(removed) + (removed == 1 ? " file" : " files") + (kept > 0 ? "\nKept " + std::to_string(kept) + " originals that no host stores unchanged" : std::string()));
                }
            });
        });
    }

    void App::evictTextures()
    {
        // keep what was used in the last few seconds; cap thumbnails and full images separately
        std::vector<std::pair<uint64_t, std::string>> thumbs, fulls;
        for (auto &[k, t] : m_textures)
        {
            if (t.tex)
            {
                (endsWith(k, ":0") ? fulls : thumbs).emplace_back(t.lastUsed, k);
            }
        }
        auto drop = [&](std::vector<std::pair<uint64_t, std::string>> &v, size_t keep)
        {
            if (v.size() <= keep)
            {
                return;
            }
            std::sort(v.begin(), v.end());
            for (size_t i = 0; i + keep < v.size(); ++i)
            {
                auto it = m_textures.find(v[i].second);
                if (it != m_textures.end() && it->second.lastUsed + 2 < m_frameNo)
                {
                    SDL_DestroyTexture(it->second.tex);
                    m_textures.erase(it);
                }
            }
        };
        drop(thumbs, 600);
        drop(fulls, 4);

        // forget errors of things that are off screen so they retry later
        for (auto it = m_textures.begin(); it != m_textures.end();)
        {
            it = (!it->second.tex && !it->second.loading && it->second.lastUsed + 600 < m_frameNo) ? m_textures.erase(it) : std::next(it);
        }
    }

    void App::openDialog(Dialog d)
    {
        m_dialog.kind = d;
        m_dialog.openedAt = SDL_GetTicks() / 1000.0;
    }

    void App::confirm(const std::string &title, const std::string &body, const std::string &label, std::function<void()> fn, bool danger)
    {
        m_dialog.title = title;
        m_dialog.body = body;
        m_dialog.confirmLabel = label;
        m_dialog.onConfirm = std::move(fn);
        m_dialog.danger = danger;
        openDialog(Dialog::Confirm);
    }

    bool App::requestQuit()
    {
        if (m_quit)
        {
            return true;
        }
        const int pending = m_db.statusCounts(UploadQueue::kMinCopies).pending;
        if (pending == 0 && m_importing == 0)
        {
            m_quit = true;
            return true;
        }
        confirm("Uploads still in progress", m_importing > 0 ? std::to_string(m_importing) + " files are still being prepared and would be lost. " + std::to_string(pending) + " uploads are pending. Quit anyway?" : std::to_string(pending) + " uploads haven't finished yet. They will continue the next time you open " + kAppName + ". Quit anyway?", "Quit", [this] { m_quit = true; });
        return false;
    }

    void App::importFolders(const std::vector<std::string> &dirs)
    {
        for (std::string dir : dirs)
        {
            while (dir.size() > 1 && (dir.back() == '/' || dir.back() == '\\'))
            {
                dir.pop_back();
            }
            const std::string name = fileName(dir);
            // listing a big folder (or a slow disk) takes a while: in the background, the status bar says so
            ++m_listingFolders;
            m_listingName = name;
            auto alive = m_alive;
            m_preparePool->submit([this, alive, dir, name]
            {
                std::vector<std::string> files = listMediaFiles(dir);
                MainQueue::post([this, alive, name, files = std::move(files)]
                {
                    if (!*alive)
                    {
                        return;
                    }
                    --m_listingFolders;
                    addFolderFiles(name, files);
                });
            });
        }
    }

    void App::addFolderFiles(const std::string &name, const std::vector<std::string> &files)
    {
        if (files.empty())
        {
            toast("“" + name + "” has no images or videos");
            return;
        }
        const auto existing = std::find_if(m_galleries.begin(), m_galleries.end(), [&](const GalleryRow &g) { return toLower(g.name) == toLower(name); });
        if (existing == m_galleries.end())
        {
            const std::string gid = createGallery(name, m_settings.enabledInOrder());
            addFiles(gid, files);
            return;
        }
        const std::string gid = existing->id;
        selectGallery(gid);
        addFiles(gid, files); // skips the names the gallery already has
    }

    void App::chooseImportFolder()
    {
        auto *ctx = new DialogCtx{this, [](App &app, std::vector<std::string> dirs)
        {
            app.m_settings.lastDir = parentDir(dirs.front());
            app.m_settings.save();
            app.importFolders(dirs);
        }};
        SDL_ShowOpenFolderDialog(dialogCallback, ctx, m_window, m_settings.lastDir.empty() ? nullptr : m_settings.lastDir.c_str(), true);
    }

    void App::dropFiles(const std::vector<std::string> &dropped)
    {
        std::vector<std::string> dirs, paths;
        for (const std::string &p : dropped)
        {
            std::error_code ec;
            (std::filesystem::is_directory(u8path(p), ec) ? dirs : paths).push_back(p);
        }
        importFolders(dirs);
        if (paths.empty())
        {
            return;
        }
        m_dialog.pendingFiles = paths;
        if (m_galleries.empty())
        {
            m_dialog.text.clear();
            m_dialog.hosts = m_settings.enabledInOrder();
            openDialog(Dialog::NewGallery);
        }
        else
        {
            m_dialog.useExisting = true;
            m_dialog.existingIndex = 0;
            for (size_t i = 0; i < m_galleries.size(); ++i)
            {
                if (m_galleries[i].id == m_current)
                {
                    m_dialog.existingIndex = int(i);
                }
            }
            openDialog(Dialog::UploadTarget);
        }
    }

    void App::openDialogByName(const std::string &name)
    {
        if (name == "settings" || startsWith(name, "settings:"))
        {
            // "settings:uploads" opens a tab directly (screenshots, checks)
            static const char *kTabs[] = {"hosts", "uploads", "appearance", "storage", "backup", "about"};
            m_dialog.settingsTab = 0;
            for (int i = 0; i < int(std::size(kTabs)); ++i)
            {
                if (name == std::string("settings:") + kTabs[i])
                {
                    m_dialog.settingsTab = i;
                }
            }
            openDialog(Dialog::Settings);
        }
        else if (name == "new")
        {
            m_dialog.text.clear();
            m_dialog.pendingFiles.clear();
            m_dialog.hosts = m_settings.enabledInOrder();
            openDialog(Dialog::NewGallery);
        }
    }

    void App::onBack()
    {
        if (m_dialog.kind != Dialog::None)
        {
            closeDialog();
        }
        else if (m_viewer.open)
        {
            m_viewer.open = false;
            m_viewer.playing = false;
            m_viewer.slideshow = false;
            resetVideo(false);
        }
        else if (m_drawerOpen)
        {
            m_drawerOpen = false;
        }
    }

    void App::resetVideo(bool cancelDownloads)
    {
        if (cancelDownloads) // explicit cancellation; ordinary navigation, Close and leaving a video leave remote reconstruction running
        {
            for (auto &[id, restore] : m_videoRestores)
            {
                restore->cancelled = true;
            }
            m_videoRestores.clear(); // the workers keep their own reference until they stop
            m_videoSourceWaiters.clear();
        }
        if (m_videoPlayer)
        {
            m_videoPlayer->close();
            m_videoPlayer.reset();
        }
        if (!m_videoTempFile.empty())
        {
            removeFile(m_videoTempFile); // played from a temporary full download (video cache off)
            m_videoTempFile.clear();
        }
        if (m_videoTex)
        {
            SDL_DestroyTexture(m_videoTex);
            m_videoTex = nullptr;
        }
        m_videoImageId.clear();
        m_videoSource.clear();
        m_videoError.clear();
        m_videoW = m_videoH = 0;
        m_videoSerial = 0;
    }

    void App::requestVideoSource(const std::string &imageId, std::function<void(std::string source, std::string error)> done)
    {
        if (!m_preparePool)
        {
            done({}, "app is not ready");
            return;
        }
        if (videoRestoring(imageId))
        {
            m_videoSourceWaiters[imageId].push_back(std::move(done));
            return;
        }
        auto restore = std::make_shared<VideoRestore>();
        m_videoRestores[imageId] = restore;
        m_videoSourceWaiters[imageId].push_back(std::move(done));
        VideoJob job; // the DB connection belongs to the UI thread: read everything here
        if (auto img = m_db.image(imageId))
        {
            job.image = *img;
            job.parts = m_db.mediaParts(imageId);
            job.links = m_db.partHostsForImage(imageId);
            job.cachedPath = videoDownloadPath(*img);
            restore->name = img->originalFilename;
        }
        auto alive = m_alive;
        m_preparePool->submit([=, this]
        {
            std::string error;
            std::string source = videoSource(job, &error, *restore); // blocking work happens on a worker
            MainQueue::post([=, this]() mutable
            {
                if (!*alive)
                {
                    return;
                }
                auto current = m_videoRestores.find(imageId);
                if (current == m_videoRestores.end() || current->second != restore)
                {
                    return; // cancelled (Retry, removed video, shutdown): its waiters were dropped
                }
                restore->finishedAt = SDL_GetTicks() / 1000.0;
                restore->state = source.empty() ? VideoRestore::State::Failed : VideoRestore::State::Done;
                restore->error = error;
                if (!source.empty() && restore->downloading())
                {
                    retryTexture(imageId, 256); // the restored original can provide a list thumbnail now
                    retryTexture(imageId, 512);
                }
                auto it = m_videoSourceWaiters.find(imageId);
                std::vector<std::function<void(std::string source, std::string error)>> waiters;
                if (it != m_videoSourceWaiters.end())
                {
                    waiters = std::move(it->second);
                    m_videoSourceWaiters.erase(it);
                }
                for (auto &fn : waiters)
                {
                    fn(source, error);
                }
            });
        });
    }

    std::string App::videoDownloadPath(const ImageRow &img) const
    {
        return m_settings.videoCache ? m_loader->fullPath(img.sha256) : joinPath(stagingDir(), img.sha256 + ".download");
    }

    void App::setVideoCache(bool on)
    {
        m_settings.videoCache = on;
        m_settings.save();
        if (!on)
        {
            clearCache(CacheKind::Videos); // keeps videos whose parts are not all on Catbox
        }
    }

    std::shared_ptr<MediaSource> App::streamSource(const std::string &imageId)
    {
        const auto img = m_db.image(imageId);
        if (!img || (!img->stagedPath.empty() && fileExists(img->stagedPath)) || (m_settings.videoCache && fileExists(m_loader->fullPath(img->sha256))))
        {
            return nullptr; // local: played from the file
        }
        const auto parts = m_db.mediaParts(imageId);
        const auto links = m_db.partHostsForImage(imageId);
        if (parts.empty() || !validPartLayout(parts, img->sizeBytes))
        {
            return nullptr;
        }
        std::vector<RemotePart> remote;
        for (const MediaPart &p : parts)
        {
            const auto link = std::find_if(links.begin(), links.end(), [&](const PartHostRow &h) { return h.partId == p.id && h.hostId == kVideoHostId && h.status == HostStatus::Ok && !h.url.empty(); });
            if (link == links.end())
            {
                return nullptr; // a part is missing: the normal path reports why
            }
            remote.push_back({p.offsetBytes, p.sizeBytes, link->url});
        }
        if (!m_loader->hasPoster(img->sha256))
        {
            m_posterWanted = img->sha256;
        }
        return std::make_shared<RemotePartsSource>(std::move(remote), img->sizeBytes);
    }

    void App::startStream(const std::string &imageId, std::shared_ptr<MediaSource> source, bool play)
    {
        auto alive = m_alive;
        m_preparePool->submit([this, alive, imageId, source, play]
        {
            auto player = std::make_shared<std::unique_ptr<VideoPlayer>>(std::make_unique<VideoPlayer>());
            std::string error;
            const bool ok = (*player)->openSource(source, &error); // reads the headers over the network
            if (ok)
            {
                source->prebuffer(3, 8000); // a few blocks ahead before it starts, so playback does not stall right away
            }
            MainQueue::post([this, alive, imageId, player, ok, error, play]
            {
                if (!*alive || m_videoImageId != imageId || !m_viewer.open)
                {
                    return; // the user moved on; the player closes here
                }
                if (!ok)
                {
                    m_videoError = "Cannot stream the video from Catbox: " + (error.empty() ? std::string("unknown error") : error);
                    log::warn("video", m_videoError);
                    return;
                }
                m_videoSource = "stream";
                m_videoPlayer = std::move(*player);
                if (play)
                {
                    m_videoPlayer->play();
                    m_viewer.playing = true;
                }
                log::info("video", "streaming " + imageId + " from Catbox");
            });
        });
    }

    const VideoRestore *App::videoRestore(const std::string &imageId) const
    {
        auto it = m_videoRestores.find(imageId);
        return it == m_videoRestores.end() ? nullptr : it->second.get();
    }

    std::vector<const VideoRestore *> App::runningDownloads() const
    {
        std::vector<const VideoRestore *> out;
        for (const auto &[id, r] : m_videoRestores)
        {
            if (r->state == VideoRestore::State::Running && r->downloading())
            {
                out.push_back(r.get());
            }
        }
        return out;
    }

    bool App::videoRestoring(const std::string &imageId) const
    {
        const VideoRestore *r = videoRestore(imageId);
        return r && r->state == VideoRestore::State::Running;
    }

    void App::expireVideoRestores()
    {
        // finished restores stay briefly so the list can fade their progress out; failures stay until retried
        const double now = SDL_GetTicks() / 1000.0;
        std::erase_if(m_videoRestores, [now](const auto &kv) { return kv.second->state == VideoRestore::State::Done && now - kv.second->finishedAt > 1.5; });
    }

    std::string App::videoSource(const VideoJob &job, std::string *error, VideoRestore &progress)
    {
        auto fail = [&](const std::string &message) -> std::string
        {
            *error = message;
            log::warn("video", message);
            return {};
        };
        const ImageRow &img = job.image;
        if (img.id.empty())
        {
            return fail("Video is no longer in the library");
        }
        if (!img.stagedPath.empty() && fileExists(img.stagedPath))
        {
            return img.stagedPath;
        }
        if (fileExists(job.cachedPath))
        {
            return job.cachedPath;
        }
        if (job.parts.empty())
        {
            return fail("Video has no staged original, cached original or Catbox parts");
        }

        // remote-only video: download the Catbox parts in order; assembleParts verifies every part and the whole file
        makeDirs(parentDir(job.cachedPath));
        progress.received = 0;
        progress.total = img.sizeBytes;
        progress.part = 0;
        progress.parts = int(job.parts.size());
        HttpSession http;
        int64_t completed = 0;
        auto fetch = [&](const MediaPart &part, const std::string &piece) -> std::string
        {
            progress.part = part.partIndex + 1;
            progress.received = completed;
            const auto link = std::find_if(job.links.begin(), job.links.end(), [&](const PartHostRow &h) { return h.partId == part.id && h.hostId == kVideoHostId && h.status == HostStatus::Ok && !h.url.empty(); });
            if (link == job.links.end())
            {
                return "Catbox part " + std::to_string(part.partIndex + 1) + " has no working link";
            }
            const HttpResponse r = http.getToFile(link->url, piece, {}, 600'000, [&progress] { return progress.cancelled.load(); }, [&progress, completed, partSize = part.sizeBytes](int64_t got, int64_t)
            {
                progress.received = completed + std::clamp<int64_t>(got, 0, partSize);
            });
            if (!r.ok())
            {
                std::string failure = "Downloading video part " + std::to_string(part.partIndex + 1) + " failed: " + (r.networkFailed() ? r.error : "HTTP " + std::to_string(r.status));
                failure += "; received " + std::to_string(r.receivedBytes) + " of " + std::to_string(part.sizeBytes) + " bytes";
                const int64_t responseSize = fileSize(piece);
                if (!r.networkFailed() && responseSize > 0 && responseSize < 2048)
                {
                    if (const auto body = readFile(piece))
                    {
                        std::string text = trim(std::string(body->begin(), body->end()).substr(0, 300));
                        std::replace_if(text.begin(), text.end(), [](char c) { return c == '\n' || c == '\r' || c == '\t'; }, ' ');
                        if (!text.empty())
                        {
                            failure += "; response: " + text;
                        }
                    }
                }
                return failure;
            }
            completed += part.sizeBytes;
            progress.received = completed;
            return {};
        };
        const std::string failure = assembleParts(job.parts, img.sizeBytes, img.sha256, job.cachedPath, fetch, [&progress] { return progress.cancelled.load(); });
        if (progress.cancelled.load())
        {
            return {};
        }
        if (!failure.empty())
        {
            return fail(failure);
        }
        log::info("video", "Restored " + std::to_string(job.parts.size()) + " Catbox parts into local cache");
        return job.cachedPath;
    }

    void App::openViewer(int index, bool present)
    {
        if (m_images.empty())
        {
            return;
        }
        resetVideo(false);
        m_viewer.open = true;
        m_viewer.index = std::clamp(index, 0, int(m_images.size()) - 1);
        m_viewer.zoom = 1;
        m_viewer.panX = m_viewer.panY = 0;
        m_viewer.uiVisible = true;
        m_viewer.lastMove = SDL_GetTicks() / 1000.0;
        m_viewer.playing = false;
        m_viewer.slideshow = present;
        m_viewer.lastSlide = m_viewer.lastMove;
        if (present && !(SDL_GetWindowFlags(m_window) & SDL_WINDOW_FULLSCREEN))
        {
            SDL_SetWindowFullscreen(m_window, true);
            m_viewer.enteredFullscreen = true;
        }
    }

    void App::frame(Ui &ui)
    {
        ++m_frameNo;
        uploadTextures();
        const int64_t now = nowMs();
        if (!m_imports.empty() && now - m_lastImportFlush >= 250)
        {
            m_lastImportFlush = now;
            flushImports();
        }
        m_queue->tick();
        // upload progress marks the lists dirty all the time: reload them a few times a second at most
        if (m_galleriesDirty && now - m_lastGalleriesReload >= 500)
        {
            reloadGalleries();
        }
        if (m_imagesDirty && now - m_lastImagesReload >= 500)
        {
            reloadImages();
        }
        if (now - m_lastStats > 400)
        {
            m_lastStats = now;
            const StatusCounts c = m_db.statusCounts(UploadQueue::kMinCopies);
            m_statPending = c.pending;
            m_statFailed = c.failed;
            m_statWarning = c.warning;
        }
        ui.t = Theme::make(m_settings.darkTheme);
        ui.g.setTextScale(float(m_settings.textScale) / 100.f);

        const bool dialog = m_dialog.kind != Dialog::None;
        if (!dialog && std::find(ui.in.keys.begin(), ui.in.keys.end(), SDLK_F5) != ui.in.keys.end())
        {
            refresh();
        }
        if (!dialog && !m_viewer.open && !ui.textInputActive() && !ui.menuOpen())
        {
            if (ui.in.key(SDLK_ESCAPE) && !m_selected.empty())
            {
                m_selected.clear();
            }
            if (ui.in.key(SDLK_A) && ui.in.ctrl())
            {
                for (const ImageItem &it : m_images)
                {
                    m_selected.insert(it.row.id);
                }
            }
        }
        ui.setModalLayer(dialog ? 2 : m_viewer.open ? 1 : 0);
        ui.setLayer(0);
        Views::draw(*this, ui);
        if (m_viewer.open)
        {
            ui.setLayer(1);
            ViewerView::draw(*this, ui);
        }
        if (dialog)
        {
            ui.setLayer(2);
            DialogViews::draw(*this, ui);
        }
        ui.setLayer(3);
        Views::drawToast(*this, ui);
        if (busy() || m_toast.until > SDL_GetTicks() / 1000.0)
        {
            ui.redraw();
        }
        expireVideoRestores();
        if (m_settingsSaveAt && now >= m_settingsSaveAt)
        {
            m_settingsSaveAt = 0;
            m_settings.save();
        }
        if (m_frameNo % 120 == 0)
        {
            evictTextures();
        }
    }
}
