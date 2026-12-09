#include "app/App.h"
#include "app/Views.h"
#include "core/Log.h"
#include "core/Tasks.h"
#include "core/Util.h"
#include "media/Video.h"
#include "net/Http.h"
#include "sync/VideoParts.h"
#include <algorithm>
#include <atomic>
#include <fstream>
#include <mutex>
#include <ctime>
#include <thread>

namespace cg
{
    struct ImportResult
    {
        PreparedImage p;
        std::string id, source;
    };

    namespace
    {
        bool copySourceFile(const std::string &source, const std::string &destination)
        {
            if (!startsWith(source, "content:"))
            {
                return copyFile(source, destination);
            }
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
            }
            const SDL_IOStatus status = SDL_GetIOStatus(in);
            ok = ok && (status == SDL_IO_STATUS_EOF || status == SDL_IO_STATUS_READY);
            ok = SDL_CloseIO(out) && ok;
            SDL_CloseIO(in);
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
                return ok > 0 ? "partial" : "failed";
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
        if (ok + skipped == int(hosts.size()) && ok >= 1)
        {
            return "ok"; // skipped = too large for a host, not needed
        }
        failed += skipped;
        if (uploading)
        {
            return "uploading";
        }
        if (ok + failed == int(hosts.size()))
        {
            return ok >= 1 ? "partial" : "failed";
        }
        return "pending";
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
        resetVideo();
        for (auto &[k, t] : m_textures)
        {
            if (t.tex)
            {
                SDL_DestroyTexture(t.tex);
            }
        }
        *m_alive = false;
        m_preparePool.reset(); // stop background workers before the DB/cache goes away
        m_queue.reset(); // stop workers before the DB goes away
        m_loader.reset();
    }

    bool App::init(std::string *error)
    {
        makeDirs(m_dataDir);
        m_registry = std::make_unique<ProviderRegistry>();
        m_settings.load(joinPath(m_dataDir, "settings.json"), m_registry->ids(), m_registry->defaultPhotoHosts());
        m_registry->setRating(m_settings.adultContent ? ContentRating::Adult : ContentRating::Family);
        const std::string dbPath = joinPath(m_dataDir, "cloud-gallery.sqlite");
        if (!m_db.open(dbPath, error))
        {
            return false;
        }
        m_loader = std::make_unique<ImageLoader>(m_cacheDir, int64_t(m_settings.cacheLimitMb) * 1024 * 1024);
        m_queue = std::make_unique<UploadQueue>(m_db, *m_registry);
        m_preparePool = std::make_unique<ThreadPool>(2, false, true); // decode/encode is CPU heavy: 2 low-priority threads
        m_queue->cachedOriginal = [this](const std::string &sha)
        {
            return m_loader->fullPath(sha);
        };
        m_queue->workDir = joinPath(m_dataDir, "staging");
        m_queue->onImageComplete = [this](const ImageRow &img)
        {
            if (!img.stagedPath.empty() && fileExists(img.stagedPath))
            {
                m_loader->adoptFile(img.sha256, img.stagedPath);
                removeFile(img.stagedPath);
            }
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
                        m_loader->adoptFile(h.variantSha, h.variantPath);
                    }
                    removeFile(h.variantPath);
                }
                h.variantPath.clear();
                m_db.saveImageHost(h);
            }
            m_db.clearStaged(img.id);
            refreshImage(img.id);
        };
        m_queue->onImageChanged = [this](const std::string &galleryId, const std::string &imageId)
        {
            if (galleryId == m_current || allMode())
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
        for (const ImageRow &img : m_db.allImages())
        {
            refreshSource(img);
        }
        reloadGalleries();
        if (!m_galleries.empty())
        {
            selectGallery(m_galleries.front().id);
        }
        const SDL_PropertiesID props = SDL_GetRendererProperties(m_renderer);
        m_maxTexture = int(SDL_GetNumberProperty(props, SDL_PROP_RENDERER_MAX_TEXTURE_SIZE_NUMBER, 8192));
        m_queue->start();
        prefetchRemoteVideos(); // remote-only videos restore in the background without opening them
        log::info("app", std::string(kAppName) + " " + kAppVersion + " started, data " + m_dataDir);
        return true;
    }

    bool App::busy() const
    {
        return m_queue->busy() || m_importing > 0 || m_viewer.playing || std::any_of(m_textures.begin(), m_textures.end(), [](const auto &kv) { return kv.second.loading; });
    }

    void App::refreshSource(const ImageRow &img)
    {
        ImageSource src;
        src.sha256 = img.sha256;
        src.stagedPath = img.stagedPath;
        src.isVideo = isVideoMime(img.mime);
        const auto hosts = m_db.imageHosts(img.id);

        // priority order (incl. disabled hosts); hosts with the original before compressed copies
        for (bool originals : {true, false})
        {
            for (const auto &hostId : m_settings.hostOrder)
            {
                for (const auto &h : hosts)
                {
                    if (h.hostId == hostId && h.status == HostStatus::Ok && !h.imageUrl.empty() && h.variantSha.empty() == originals)
                    {
                        src.urls.push_back({h.hostId, h.imageUrl, originals ? img.sha256 : h.variantSha});
                    }
                }
            }
        }
        m_loader->setSource(img.id, src);
    }

    void App::reloadGalleries()
    {
        m_galleries = m_db.galleries();
        applySortToGalleries();
        m_galleriesDirty = false;
        m_lastGalleriesReload = nowMs();
        if (allMode())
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
        if (allMode())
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
                        continue; // All Images is photos only; videos remain in their galleries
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

    void App::selectGallery(const std::string &id)
    {
        if (id == m_current && !m_imagesDirty)
        {
            return;
        }
        resetVideo(false);
        m_current = id;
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
            if (m_registry->get(h) && std::find(valid.begin(), valid.end(), h) == valid.end())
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
        const auto hosts = m_db.galleryHostIds(galleryId);
        ImportOptions opts;
        // keep the original whenever at least one host takes it; smaller hosts get a minimally compressed copy later (size fallback), only if needed for 2 copies
        opts.maxBytes = m_registry->largestLimit(hosts);
        opts.stripMetadata = m_settings.stripMetadata;
        const std::string staging = joinPath(m_dataDir, "staging");
        m_importing += int(paths.size());
        auto batch = std::make_shared<ImportBatch>();
        batch->galleryId = galleryId;
        batch->hosts = hosts;
        batch->total = int(paths.size());
        m_imports.push_back(batch);
        // prepared files go to the DB in batches (flushImports) and start uploading right away, instead of one big insert once every file is ready
        for (const std::string &path : paths)
        {
            const std::string id = newUuid();
            std::string display = fileName(path);
            if (startsWith(path, "content:")) // Android: …/document/primary%3ADCIM%2Fphoto.jpg
            {
                display = fileName(percentDecode(path)), display = display.substr(display.find_last_of(':') + 1);
            }
            const bool video = isVideoFile(startsWith(path, "content:") ? percentDecode(display) : path);
            m_preparePool->submit([=]
            {
                ImportResult r{video ? prepareVideo(path, display, staging, id) : prepareImage(path, display, staging, id, opts), id, path};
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
                    }
                    else
                    {
                        rows.push_back(std::move(row));
                    }
                    b.converted += r.p.converted;
                }
                m_db.insertImages(rows, b.hosts);
                for (const ImageRow &row : rows)
                {
                    refreshSource(row);
                }
                int added = int(rows.size());
                for (ImageRow &row : videoRows)
                {
                    auto parts = splitFileParts(row.id, row.stagedPath, kVideoPartSize);
                    if (parts.empty())
                    {
                        b.errors.push_back(row.originalFilename + ": cannot split the video into upload parts");
                        removeFile(row.stagedPath);
                        continue;
                    }
                    m_db.insertVideo(row, std::move(parts), "catbox");
                    refreshSource(row);
                    ++added;
                }
                b.added += added;
                b.done += int(ready.size());
                m_importing -= int(ready.size());
                if (added > 0)
                {
                    if (b.galleryId == m_current || allMode())
                    {
                        m_imagesDirty = true;
                    }
                    m_galleriesDirty = true;
                    m_queue->kick();
                }
            }
            if (b.done < b.total)
            {
                ++it;
                continue;
            }
            std::string msg = "Added " + std::to_string(b.added) + (b.added == 1 ? " image" : " images") + ", uploading to " + std::to_string(b.hosts.size()) + " hosts";
            if (b.converted)
            {
                msg += " (" + std::to_string(b.converted) + " converted)";
            }
            if (!b.errors.empty())
            {
                msg += "\nSkipped: " + join(b.errors, ", ");
            }
            toast(msg);
            it = m_imports.erase(it);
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

    void App::commitImageOrder()
    {
        if (allMode())
        {
            return; // the "All images" view has no order of its own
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
                    if (h.partId == part.id && h.hostId == "catbox" && h.status == HostStatus::Ok && !h.url.empty())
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
        if (galleryId == kAllImagesId)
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
        for (const ImageRow &img : m_db.allImages())
        {
            refreshSource(img);
        }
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
            std::thread([loader, imageId, target, &app]
            {
                std::string err;
                const Bytes b = loader->originalBytes(imageId, &err);
                const bool ok = !b.empty() && writeFileAtomic(target, b);
                MainQueue::post([&app, ok] { app.toast(ok ? "Saved" : "The original is not available right now"); });
            }).detach();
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
                t.loading = false;
                if (!bmp.valid())
                {
                    t.error = error.empty() ? "unavailable" : error;
                    log::warn("image", key + ": " + t.error);
                    return;
                }
                t.tex = SDL_CreateTexture(m_renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, bmp.w, bmp.h);
                if (!t.tex)
                {
                    t.error = SDL_GetError();
                    return;
                }
                SDL_UpdateTexture(t.tex, nullptr, bmp.rgba.data(), bmp.w * 4);
                SDL_SetTextureBlendMode(t.tex, SDL_BLENDMODE_BLEND);
                SDL_SetTextureScaleMode(t.tex, SDL_SCALEMODE_LINEAR);
                t.w = bmp.w;
                t.h = bmp.h;
            });
        };

        bool sourceAvailable = true;
        bool video = false;
        if (thumb)
        {
            if (auto img = m_db.image(imageId); img && isVideoMime(img->mime))
            {
                video = true;
                sourceAvailable = !img->stagedPath.empty() && fileExists(img->stagedPath);
                if (!sourceAvailable)
                {
                    sourceAvailable = fileExists(m_loader->fullPath(img->sha256));
                }
            }
        }

        if (thumb && video && !sourceAvailable) // remote-only video: reconstruct on a worker, then generate the local thumbnail
        {
            requestVideoSource(imageId, [=, this](std::string source, std::string sourceError)
            {
                auto it = m_textures.find(key);
                if (it == m_textures.end())
                {
                    return;
                }
                if (source.empty())
                {
                    it->second.loading = false;
                    it->second.error = sourceError.empty() ? "video original is not available" : sourceError;
                    log::warn("image", key + ": " + it->second.error);
                    return;
                }
                startLoad();
            });
            return &e;
        }

        startLoad();
        return &e;
    }

    void App::refresh()
    {
        m_loader->resetCooldowns();
        for (auto it = m_textures.begin(); it != m_textures.end();)
        {
            it = (!it->second.tex && !it->second.loading) ? m_textures.erase(it) : std::next(it);
        }
        for (const ImageRow &img : m_db.allImages())
        {
            refreshSource(img);
        }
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
        const int pending = m_db.statusCounts().pending;
        if (pending == 0 && m_importing == 0)
        {
            m_quit = true;
            return true;
        }
        confirm("Uploads still in progress", m_importing > 0 ? std::to_string(m_importing) + " files are still being prepared and would be lost. " + std::to_string(pending) + " uploads are pending. Quit anyway?" : std::to_string(pending) + " uploads haven't finished yet. They will continue the next time you open " + kAppName + ". Quit anyway?", "Quit", [this] { m_quit = true; });
        return false;
    }

    void App::dropFiles(const std::vector<std::string> &paths)
    {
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
        if (name == "settings")
        {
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
            for (auto &[id, cancel] : m_videoSourceCancels)
            {
                if (cancel)
                {
                    cancel->store(true);
                }
            }
            m_videoSourceWaiters.clear();
            m_videoSourceReceived = 0;
            m_videoSourceTotal = 0;
            m_videoSourcePart = 0;
            m_videoSourceParts = 0;
        }
        if (m_videoPlayer)
        {
            m_videoPlayer->close();
            m_videoPlayer.reset();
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

    void App::prefetchRemoteVideos()
    {
        if (!m_preparePool || !m_loader)
        {
            return;
        }
        for (const ImageRow &img : m_db.allImages())
        {
            if (!isVideoMime(img.mime))
            {
                continue;
            }
            if (!img.stagedPath.empty() && fileExists(img.stagedPath))
            {
                continue;
            }
            const std::string cached = m_loader->fullPath(img.sha256);
            if (fileExists(cached))
            {
                continue;
            }
            const auto parts = m_db.mediaParts(img.id);
            if (parts.empty())
            {
                continue;
            }
            const auto links = m_db.partHostsForImage(img.id);
            bool complete = true;
            for (const MediaPart &part : parts)
            {
                bool found = false;
                for (const PartHostRow &h : links)
                {
                    if (h.partId == part.id && h.hostId == "catbox" && h.status == HostStatus::Ok && !h.url.empty())
                    {
                        found = true;
                        break;
                    }
                }
                if (!found)
                {
                    complete = false;
                    break;
                }
            }
            if (!complete || m_videoSourcePending.count(img.id))
            {
                continue;
            }
            const std::string imageId = img.id;
            requestVideoSource(imageId, [this, imageId](std::string source, std::string error)
            {
                if (!source.empty())
                {
                    retryTexture(imageId, 256);
                    retryTexture(imageId, 512);
                    m_imagesDirty = true;
                    m_galleriesDirty = true;
                    return;
                }
                if (!error.empty())
                {
                    log::warn("video", "Background restore failed for " + imageId + ": " + error);
                }
            });
        }
    }

    void App::requestVideoSource(const std::string &imageId, std::function<void(std::string source, std::string error)> done)
    {
        if (!m_preparePool)
        {
            done({}, "app is not ready");
            return;
        }
        if (m_videoSourcePending.count(imageId))
        {
            m_videoSourceWaiters[imageId].push_back(std::move(done));
            return;
        }
        m_videoSourcePending.insert(imageId);
        m_videoSourceWaiters[imageId].push_back(std::move(done));
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        m_videoSourceCancels[imageId] = cancel;
        auto alive = m_alive;
        m_preparePool->submit([=, this]
        {
            std::string error;
            std::string source = videoSource(imageId, &error, cancel.get()); // blocking work happens on a worker
            MainQueue::post([=, this]() mutable
            {
                if (!*alive)
                {
                    return;
                }
                m_videoSourcePending.erase(imageId);
                m_videoSourceCancels.erase(imageId);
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

    std::string App::videoSource(const std::string &imageId, std::string *error, std::atomic<bool> *cancelled)
    {
        if (error)
        {
            error->clear();
        }
        auto fail = [&](const std::string &message) -> std::string
        {
            if (error)
            {
                *error = message;
            }
            log::warn("video", message);
            return {};
        };
        auto wasCancelled = [&]() -> bool
        {
            return cancelled && cancelled->load();
        };
        if (wasCancelled())
        {
            return {};
        }
        const auto img = m_db.image(imageId);
        if (!img)
        {
            return fail("Video is no longer in the library");
        }
        if (!img->stagedPath.empty() && fileExists(img->stagedPath))
        {
            return img->stagedPath;
        }
        const std::string cached = m_loader->fullPath(img->sha256);
        if (fileExists(cached))
        {
            return cached;
        }

        // remote-only video: retrieve and concatenate the raw catbox parts, verifying every part
        const auto parts = m_db.mediaParts(imageId);
        if (parts.empty())
        {
            return fail("Video has no staged original, cached original or Catbox parts");
        }
        const auto links = m_db.partHostsForImage(imageId);
        makeDirs(parentDir(cached));
        const std::string tmp = cached + ".tmp-" + newUuid().substr(0, 8);
        std::string failure;
        int64_t completed = 0;
        m_videoSourceReceived = 0;
        m_videoSourceTotal = img->sizeBytes;
        m_videoSourcePart = 0;
        m_videoSourceParts = int(parts.size());
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (!out)
            {
                removeFile(tmp);
                return fail("Cannot create a local video cache file in " + parentDir(cached));
            }
            HttpSession http;
            for (const MediaPart &part : parts)
            {
                if (wasCancelled())
                {
                    break;
                }
                m_videoSourcePart = part.partIndex + 1;
                std::string url;
                for (const PartHostRow &h : links)
                {
                    if (h.partId == part.id && h.hostId == "catbox" && h.status == HostStatus::Ok && !h.url.empty())
                    {
                        url = h.url;
                        break;
                    }
                }
                if (url.empty())
                {
                    failure = "Catbox part " + std::to_string(part.partIndex + 1) + " has no working link";
                    break;
                }
                const std::string pieceTmp = tmp + ".download-" + part.id;
                removeFile(pieceTmp);
                const HttpResponse r = http.getToFile(url, pieceTmp, {}, 600'000, [cancelled]
                {
                    return cancelled && cancelled->load();
                }, [this, completed, partSize = part.sizeBytes](int64_t sent, int64_t)
                {
                    const int64_t inPart = std::clamp<int64_t>(sent, 0, partSize);
                    m_videoSourceReceived = completed + inPart;
                });
                if (wasCancelled())
                {
                    removeFile(pieceTmp);
                    break;
                }
                if (!r.ok())
                {
                    failure = "Downloading video part " + std::to_string(part.partIndex + 1) + " failed: HTTP " + std::to_string(r.status);
                    failure += "; received " + std::to_string(r.receivedBytes) + " of " + std::to_string(part.sizeBytes) + " bytes";
                    if (!r.error.empty())
                    {
                        failure += "; " + r.error;
                    }
                    const int64_t responseSize = fileSize(pieceTmp);
                    if (responseSize > 0 && responseSize < 2048)
                    {
                        if (const auto responseBytes = readFile(pieceTmp); responseBytes.has_value())
                        {
                            const std::string response = trim(std::string(responseBytes->begin(), responseBytes->end()).substr(0, 300));
                            if (!response.empty())
                            {
                                failure += "; response: " + response;
                            }
                        }
                    }
                    removeFile(pieceTmp);
                    break;
                }
                const int64_t downloadedSize = fileSize(pieceTmp);
                if (downloadedSize != part.sizeBytes)
                {
                    failure = "Video part " + std::to_string(part.partIndex + 1) + " size mismatch: expected " + std::to_string(part.sizeBytes) + ", received " + std::to_string(downloadedSize);
                    removeFile(pieceTmp);
                    break;
                }
                {
                    std::ifstream piece(pieceTmp, std::ios::binary);
                    std::vector<char> buf(1024 * 1024);
                    while (piece)
                    {
                        piece.read(buf.data(), std::streamsize(buf.size()));
                        const std::streamsize got = piece.gcount();
                        if (got > 0)
                        {
                            out.write(buf.data(), got);
                        }
                    }
                    if (piece.bad())
                    {
                        failure = "Cannot read downloaded video part " + std::to_string(part.partIndex + 1);
                    }
                }
                if (failure.empty() && !out)
                {
                    failure = "Cannot write downloaded video part " + std::to_string(part.partIndex + 1);
                }
                removeFile(pieceTmp);
                if (!failure.empty())
                {
                    break;
                }
                completed += part.sizeBytes;
                m_videoSourceReceived = completed;
            }
            out.close();
            if (failure.empty() && !out)
            {
                failure = "Cannot finish writing the cached video";
            }
        }

        if (wasCancelled())
        {
            removeFile(tmp);
            return {};
        }
        if (failure.empty() && fileSize(tmp) != img->sizeBytes)
        {
            failure = "Downloaded video size mismatch: expected " + std::to_string(img->sizeBytes) + ", received " + std::to_string(fileSize(tmp));
        }
        if (failure.empty()) // verify raw byte ranges before making the cached original
        {
            for (const MediaPart &part : parts)
            {
                if (sha256FileRange(tmp, part.offsetBytes, part.sizeBytes) != part.sha256)
                {
                    failure = "SHA-256 mismatch in video part " + std::to_string(part.partIndex + 1);
                    break;
                }
            }
        }
        if (failure.empty() && !wasCancelled() && !copyFile(tmp, cached))
        {
            failure = "Cannot move verified video parts into cache";
        }
        removeFile(tmp);
        if (wasCancelled())
        {
            return {};
        }
        if (!failure.empty())
        {
            return fail(failure);
        }
        log::info("video", "Restored " + std::to_string(parts.size()) + " Catbox parts into local cache");
        return cached;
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
        m_viewer.playing = present;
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
            const StatusCounts c = m_db.statusCounts();
            m_statPending = c.pending;
            m_statFailed = c.failed;
        }
        ui.t = Theme::make(m_settings.darkTheme);

        const bool dialog = m_dialog.kind != Dialog::None;
        if (!dialog && std::find(ui.in.keys.begin(), ui.in.keys.end(), SDLK_F5) != ui.in.keys.end())
        {
            refresh();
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
        if (m_frameNo % 120 == 0)
        {
            evictTextures();
        }
    }
}
