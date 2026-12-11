#include "sync/ImageLoader.h"
#include "core/Log.h"
#include "core/Util.h"
#include "media/Video.h"
#include "net/Http.h"
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <optional>

namespace fs = std::filesystem;

namespace cg
{
    namespace
    {
        constexpr long kDownloadTimeoutMs = 120'000; // whole transfer; a stalled one is cut earlier by the low-speed limit
        constexpr int64_t kCooldownMs = 60'000;
    }

    ImageLoader::ImageLoader(std::string cacheDir, int64_t limitBytes): m_dir(std::move(cacheDir)), m_limit(limitBytes), m_http(std::make_unique<HttpSession>())
    {
        makeDirs(joinPath(m_dir, "full"));
        makeDirs(joinPath(m_dir, "thumbs"));
    }

    ImageLoader::~ImageLoader()
    {
        *m_alive = false;
    }

    void ImageLoader::setSource(const std::string &imageId, ImageSource src)
    {
        std::lock_guard l(m_mutex);
        m_sources[imageId] = std::move(src);
    }

    void ImageLoader::removeSource(const std::string &imageId)
    {
        std::lock_guard l(m_mutex);
        m_sources.erase(imageId);
    }

    void ImageLoader::setLimit(int64_t bytes)
    {
        m_limit = bytes;
        requestTrim();
    }

    bool ImageLoader::downloading(const std::string &imageId) const
    {
        std::lock_guard l(m_mutex);
        return m_downloading.count(imageId) > 0;
    }

    int ImageLoader::downloadingCount() const
    {
        std::lock_guard l(m_mutex);
        std::set<std::string> ids(m_downloading.begin(), m_downloading.end());
        return int(ids.size());
    }

    std::string ImageLoader::fullPath(const std::string &sha) const
    {
        return joinPath(joinPath(m_dir, "full"), sha);
    }

    void ImageLoader::setPosterDir(const std::string &dir)
    {
        makeDirs(dir);
        std::lock_guard l(m_mutex);
        m_posterDir = dir;
    }

    void ImageLoader::removePosters(const std::string &sha256)
    {
        for (int side : {256, 512})
        {
            removeFile(posterPath(sha256, side));
        }
    }

    bool ImageLoader::hasPoster(const std::string &sha256) const
    {
        return fileExists(posterPath(sha256, 256));
    }

    void ImageLoader::savePoster(const std::string &sha256, const Bitmap &frame)
    {
        if (!frame.valid())
        {
            return;
        }
        for (int side : {256, 512})
        {
            writeFileAtomic(posterPath(sha256, side), encodeJpeg(fitInside(frame, side), 85));
        }
    }

    std::string ImageLoader::posterPath(const std::string &sha, int side) const
    {
        std::lock_guard l(m_mutex);
        return m_posterDir.empty() ? thumbPath(sha, side) : joinPath(m_posterDir, sha + "_" + std::to_string(side) + ".jpg");
    }

    std::string ImageLoader::thumbPath(const std::string &sha, int side) const
    {
        return joinPath(joinPath(m_dir, "thumbs"), sha + "_" + std::to_string(side) + ".jpg");
    }

    std::shared_ptr<std::mutex> ImageLoader::lockFor(const std::string &sha)
    {
        std::lock_guard l(m_mutex);
        auto sp = m_shaLocks[sha].lock();
        if (!sp)
        {
            sp = std::make_shared<std::mutex>();
            m_shaLocks[sha] = sp;
        }
        return sp;
    }

    bool ImageLoader::coolingDown(const std::string &host)
    {
        std::lock_guard l(m_mutex);
        auto it = m_cooldown.find(host);
        return it != m_cooldown.end() && it->second > nowMs();
    }

    void ImageLoader::resetCooldowns()
    {
        std::lock_guard l(m_mutex);
        m_cooldown.clear();
    }

    void ImageLoader::coolDown(const std::string &host)
    {
        std::lock_guard l(m_mutex);
        m_cooldown[host] = nowMs() + kCooldownMs;
    }

    Bytes ImageLoader::download(const std::string &url, std::string *error)
    {
        const HttpResponse r = m_http->get(url, {}, kDownloadTimeoutMs);
        if (r.ok())
        {
            return Bytes(r.body.begin(), r.body.end());
        }
        if (error)
        {
            *error = r.networkFailed() ? r.error : "HTTP " + std::to_string(r.status);
        }
        if (r.networkFailed() && r.receivedBytes == 0) // DNS/TCP/connect failure: the CDN node is probably down; a slow transfer is not
        {
            coolDown(urlHost(url));
        }
        return {};
    }

    Bytes ImageLoader::obtainBytes(const std::string &imageId, std::string *error, bool *originalGone, bool fullSizeOnly, std::string *gotSha)
    {
        auto got = [&](const std::string &sha)
        {
            if (gotSha)
            {
                *gotSha = sha;
            }
        };
        bool anyOriginalLink = false, originalMaybeThere = false; // a host that did not answer (network, cooldown, HTTP error) may still have it
        ImageSource src;
        {
            std::lock_guard l(m_mutex);
            auto it = m_sources.find(imageId);
            if (it == m_sources.end())
            {
                *error = "unknown image";
                return {};
            }
            src = it->second;
        }
        auto shaLock = lockFor(src.sha256);
        std::lock_guard guard(*shaLock); // one download per file at a time

        // best quality wins: the original (cache, staged copy, hosts with it) before compressed copies
        auto readCached = [&](const std::string &sha) -> Bytes
        {
            const std::string p = fullPath(sha);
            auto b = readFile(p);
            if (!b)
            {
                return {};
            }
            std::error_code ec;
            fs::last_write_time(u8path(p), fs::file_time_type::clock::now(), ec); // LRU touch
            return std::move(*b);
        };
        std::vector<std::string> problems;
        struct Modified
        {
            Bytes bytes;
            std::string hostId, sha;
        };
        std::optional<Modified> modified; // best full-size copy when no host has the exact original
        auto tryHosts = [&](bool originals) -> Bytes
        {
            struct Mark // lets the UI animate items that are being downloaded
            {
                ImageLoader &loader;
                std::multiset<std::string>::iterator it;
                Mark(ImageLoader &l, const std::string &id): loader(l)
                {
                    std::lock_guard g(loader.m_mutex);
                    it = loader.m_downloading.insert(id);
                }
                ~Mark()
                {
                    std::lock_guard g(loader.m_mutex);
                    loader.m_downloading.erase(it);
                }
            };
            std::optional<Mark> mark;
            for (const auto &u : src.urls)
            {
                if ((u.sha256 == src.sha256) != originals || (!originals && fullSizeOnly && !u.fullSize))
                {
                    continue;
                }
                const std::string cdn = urlHost(u.url);
                anyOriginalLink = anyOriginalLink || originals;
                if (coolingDown(cdn))
                {
                    problems.push_back(u.hostId + ": unreachable");
                    originalMaybeThere = originalMaybeThere || originals;
                    continue;
                }
                if (!mark)
                {
                    mark.emplace(*this, imageId);
                }
                std::string err;
                Bytes b = download(u.url, &err);
                if (b.empty())
                {
                    problems.push_back(u.hostId + ": " + err);
                    originalMaybeThere = originalMaybeThere || originals;
                    continue;
                }
                if (const std::string got = sha256Hex(b); got != u.sha256) // e.g. imgbox's HTTP-200 placeholder image, or a re-encoded copy
                {
                    int w = 0, h = 0;
                    const bool fullSize = originals && src.width > 0 && probeSize(b, w, h) && w == src.width && h == src.height;
                    problems.push_back(u.hostId + (fullSize ? ": host changed the file (re-encoded copy)" : ": host returned different data"));
                    log::warn("loader", "sha256 mismatch from " + u.hostId + " for " + imageId + (fullSize ? " (re-encoded full-size copy)" : ""));
                    if (fullSize && !modified)
                    {
                        modified = Modified{std::move(b), u.hostId, got};
                    }
                    continue;
                }
                writeFileAtomic(fullPath(u.sha256), b);
                if (originals) // the original is back: drop cached lower-quality copies
                {
                    for (const auto &o : src.urls)
                    {
                        if (o.sha256 != src.sha256)
                        {
                            removeFile(fullPath(o.sha256));
                        }
                    }
                }
                trim();
                got(u.sha256);
                return b;
            }
            return {};
        };

        if (Bytes b = readCached(src.sha256); !b.empty())
        {
            got(src.sha256);
            return b;
        }
        if (!src.stagedPath.empty())
        {
            if (auto b = readFile(src.stagedPath))
            {
                got(src.sha256);
                return std::move(*b);
            }
        }
        if (Bytes b = tryHosts(true); !b.empty())
        {
            return b;
        }
        if (error)
        {
            *error = join(problems, "; "); // kept on success too: the caller learns that it did not get the original
        }
        if (originalGone)
        {
            *originalGone = !anyOriginalLink || !originalMaybeThere;
        }
        if (modified) // no exact original anywhere: a re-encoded full-size copy beats a compressed one
        {
            writeFileAtomic(fullPath(modified->sha), modified->bytes);
            if (onModifiedCopy)
            {
                onModifiedCopy(imageId, modified->hostId, modified->sha);
            }
            trim();
            got(modified->sha);
            return std::move(modified->bytes);
        }
        for (const auto &u : src.urls) // the order puts full-size copies first
        {
            if (u.sha256 != src.sha256 && (u.fullSize || !fullSizeOnly))
            {
                if (Bytes b = readCached(u.sha256); !b.empty())
                {
                    got(u.sha256);
                    return b;
                }
            }
        }
        if (Bytes b = tryHosts(false); !b.empty())
        {
            return b;
        }
        *error = problems.empty() ? "image has no links yet" : join(problems, "; ");
        return {};
    }

    std::vector<GoneCopy> ImageLoader::verifyCopies(const std::string &imageId)
    {
        std::vector<GoneCopy> gone;
        ImageSource src;
        {
            std::lock_guard l(m_mutex);
            auto it = m_sources.find(imageId);
            if (it == m_sources.end() || it->second.isVideo)
            {
                return gone;
            }
            src = it->second;
        }
        auto shaLock = lockFor(src.sha256);
        std::lock_guard guard(*shaLock); // the loader does not fetch the same file meanwhile
        {
            std::lock_guard g(m_mutex);
            m_downloading.insert(imageId);
        }
        bool fullSizeCached = fileExists(fullPath(src.sha256));
        for (const auto &u : src.urls)
        {
            if (u.fullSize && u.sha256 != src.sha256 && fileExists(fullPath(u.sha256)))
            {
                fullSizeCached = true;
            }
        }
        for (const auto &u : src.urls)
        {
            if (coolingDown(urlHost(u.url)))
            {
                continue; // unreachable right now: says nothing about the copy
            }
            const HttpResponse r = m_http->get(u.url, {}, kDownloadTimeoutMs);
            if (r.networkFailed())
            {
                if (r.receivedBytes == 0)
                {
                    coolDown(urlHost(u.url));
                }
                continue;
            }
            if (r.status == 404 || r.status == 410)
            {
                gone.push_back({u.hostId, u.url, "removed from the host (HTTP " + std::to_string(r.status) + ")"});
                continue;
            }
            if (!r.ok())
            {
                continue; // 403/429/5xx: rate limit or a server problem, try again on the next Sync
            }
            const Bytes b(r.body.begin(), r.body.end());
            const std::string got = sha256Hex(b);
            if (got == u.sha256)
            {
                if (u.sha256 == src.sha256 ? !fileExists(fullPath(src.sha256)) : (u.fullSize && !fullSizeCached))
                {
                    writeFileAtomic(fullPath(u.sha256), b); // the copy is already here: the cache restore after this uses it
                    fullSizeCached = true;
                }
                continue;
            }
            int w = 0, h = 0;
            if (!probeSize(b, w, h))
            {
                continue; // not an image (an error or challenge page): unknown, not gone
            }
            if (u.sha256 == src.sha256 && src.width > 0 && w == src.width && h == src.height)
            {
                if (onModifiedCopy) // re-encoded full-size copy: still a good copy
                {
                    onModifiedCopy(imageId, u.hostId, got);
                }
                continue;
            }
            // a host may re-encode a (compressed) copy, which keeps the picture's shape and most of its size; a "removed"
            // placeholder (Imgbox: 240×240) has another shape or is tiny
            if (src.width <= 0 || src.height <= 0 || w <= 0 || h <= 0)
            {
                continue;
            }
            const double want = double(src.width) / src.height;
            const bool sameShape = std::abs(double(w) / h - want) <= 0.02 * want;
            const bool tiny = std::max(w, h) <= 256 && std::max(src.width, src.height) > 512;
            if (sameShape && !tiny)
            {
                continue;
            }
            gone.push_back({u.hostId, u.url, "removed from the host (it serves another image, " + std::to_string(w) + "×" + std::to_string(h) + ")"});
        }
        {
            std::lock_guard g(m_mutex);
            if (auto it = m_downloading.find(imageId); it != m_downloading.end())
            {
                m_downloading.erase(it);
            }
        }
        trim();
        return gone;
    }

    bool ImageLoader::cacheBest(const std::string &imageId, std::string *error)
    {
        std::string sha, detail;
        const Bytes b = obtainBytes(imageId, &detail, nullptr, true, &sha);
        if (!b.empty() && !sha.empty() && fileExists(fullPath(sha)))
        {
            return true;
        }
        if (error)
        {
            *error = b.empty() ? (detail.empty() ? std::string("no full-size copy is available") : detail) : std::string("the original is only in the local staging copy");
        }
        return !b.empty();
    }

    std::string ImageLoader::bestCopy(const std::string &imageId, std::string *error)
    {
        std::string sha, detail;
        const Bytes b = obtainBytes(imageId, &detail, nullptr, false, &sha);
        if (!b.empty() && !sha.empty() && fileExists(fullPath(sha)))
        {
            return sha;
        }
        if (error)
        {
            *error = detail.empty() ? "no copy of this image is available" : detail;
        }
        return {};
    }

    Bytes ImageLoader::originalBytes(const std::string &imageId, std::string *error)
    {
        return obtainBytes(imageId, error);
    }

    bool ImageLoader::ensureCached(const std::string &imageId, std::string *error)
    {
        std::string sha, staged;
        {
            std::lock_guard l(m_mutex);
            auto it = m_sources.find(imageId);
            if (it == m_sources.end())
            {
                if (error)
                {
                    *error = "unknown image";
                }
                return false;
            }
            sha = it->second.sha256;
            staged = it->second.stagedPath;
        }
        if (sha.empty())
        {
            if (error)
            {
                *error = "image has no SHA-256";
            }
            return false;
        }
        const std::string dst = fullPath(sha);
        if (fileExists(dst))
        {
            return true;
        }
        if (!staged.empty() && fileExists(staged))
        {
            if (copyFile(staged, dst))
            {
                requestTrim();
                return true;
            }
            if (error)
            {
                *error = "cannot copy staged original into cache";
            }
            // fall back to reading it through obtainBytes()
        }
        std::string detail;
        bool gone = false;
        obtainBytes(imageId, &detail, &gone); // runs on caller's worker; nothing large is returned to the UI
        if (fileExists(dst))
        {
            return true;
        }
        if (error) // a compressed or re-encoded copy is not the original: uploading it would store the wrong bytes
        {
            const std::string why = detail.empty() ? std::string() : " (" + detail + ")";
            *error = gone ? kOriginalGone + why : "the original cannot be downloaded right now" + why;
        }
        return false;
    }

    void ImageLoader::load(const std::string &imageId, int maxSide, bool thumb, Done done)
    {
        auto alive = m_alive;
        m_pool.submit([=, this]
        {
            std::string error;
            Bitmap bmp;
            std::string sha;
            ImageSource src;
            {
                std::lock_guard l(m_mutex);
                auto it = m_sources.find(imageId);
                if (it != m_sources.end())
                {
                    sha = it->second.sha256;
                    src = it->second;
                }
            }
            if (sha.empty())
            {
                error = "unknown image";
            }
            else if (src.isVideo)
            {
                const std::string tp = thumb ? posterPath(sha, maxSide) : std::string();
                if (thumb)
                {
                    auto cached = readFile(tp);
                    if (!cached)
                    {
                        // a frame made before posters had their own folder: move it there
                        cached = readFile(thumbPath(sha, maxSide));
                        if (cached)
                        {
                            writeFileAtomic(tp, *cached);
                        }
                    }
                    if (cached)
                    {
                        bmp = decodeImage(*cached);
                    }
                }
                if (!bmp.valid())
                {
                    std::string source;
                    if (!src.stagedPath.empty() && fileExists(src.stagedPath))
                    {
                        source = src.stagedPath;
                    }
                    else if (fileExists(fullPath(sha)))
                    {
                        source = fullPath(sha);
                    }
                    if (source.empty())
                    {
                        error = "video original is not available locally yet";
                    }
                    else if (!videoFrameAt(source, 0.1, maxSide, bmp, &error) && !videoFrameAt(source, 0.0, maxSide, bmp, &error))
                    {
                        error = error.empty() ? "cannot decode video frame" : error;
                    }
                    else if (bmp.valid() && thumb)
                    {
                        writeFileAtomic(tp, encodeJpeg(bmp, 85));
                    }
                }
            }
            else if (thumb)
            {
                const std::string tp = thumbPath(sha, maxSide);
                if (auto cached = readFile(tp))
                {
                    bmp = decodeImage(*cached);
                }
                if (!bmp.valid())
                {
                    const Bytes bytes = obtainBytes(imageId, &error);
                    if (!bytes.empty())
                    {
                        bmp = decodeImage(bytes, maxSide);
                        if (bmp.valid())
                        {
                            writeFileAtomic(tp, encodeJpeg(bmp, 85));
                        }
                        else
                        {
                            error = "cannot decode";
                        }
                    }
                }
            }
            else
            {
                const Bytes bytes = obtainBytes(imageId, &error);
                if (!bytes.empty())
                {
                    bmp = decodeImage(bytes, maxSide);
                    if (!bmp.valid())
                    {
                        error = "cannot decode";
                    }
                }
            }
            MainQueue::post([alive, done, bmp = std::move(bmp), error]() mutable
            {
                if (*alive)
                {
                    done(std::move(bmp), error);
                }
            });
        });
    }

    void ImageLoader::adoptFile(const std::string &sha256, const std::string &path, std::function<void()> done)
    {
        // a copy of every finished upload (gigabytes for a big import or a video) on the UI thread made the app stutter
        // and the disk busy: a rename costs nothing when staging and cache share a disk
        const std::string dst = fullPath(sha256);
        std::error_code ec;
        if (fileExists(dst))
        {
            removeFile(path);
        }
        else
        {
            fs::rename(u8path(path), u8path(dst), ec);
        }
        if (!ec)
        {
            requestTrim();
            if (done)
            {
                done();
            }
            return;
        }
        // another disk: copy in the background into a temporary name, so the cache never holds half a file
        m_pool.submit([this, path, dst, done]
        {
            const std::string tmp = dst + ".part-" + newUuid();
            if (copyFile(path, tmp))
            {
                std::error_code e;
                fs::rename(u8path(tmp), u8path(dst), e);
                if (e)
                {
                    removeFile(tmp);
                }
            }
            else
            {
                removeFile(tmp);
                log::warn("cache", "cannot copy " + path + " into the cache");
            }
            removeFile(path);
            requestTrim();
            if (done)
            {
                MainQueue::post(done);
            }
        });
    }

    void ImageLoader::requestTrim()
    {
        if (!m_trimQueued.exchange(true))
        {
            m_pool.submit([this]
            {
                m_trimQueued = false;
                trim();
            });
        }
    }

    int64_t ImageLoader::usage() const
    {
        int64_t total = 0;
        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(u8path(m_dir), ec); it != fs::recursive_directory_iterator(); it.increment(ec))
        {
            if (ec)
            {
                break;
            }
            if (it->is_directory(ec) && it->path().filename() == "staging")
            {
                it.disable_recursion_pending(); // uploads waiting in the cache folder are not cache
                continue;
            }
            if (it->is_regular_file(ec))
            {
                total += int64_t(it->file_size(ec));
            }
        }
        return total;
    }

    void ImageLoader::trim()
    {
        struct F
        {
            fs::path p;
            int64_t size;
            fs::file_time_type t;
        };

        std::vector<F> files;
        int64_t total = 0;
        std::error_code ec;
        for (const auto &e : fs::directory_iterator(u8path(joinPath(m_dir, "full")), ec))
        {
            if (!e.is_regular_file(ec))
            {
                continue;
            }
            F f{e.path(), int64_t(e.file_size(ec)), e.last_write_time(ec)};
            total += f.size;
            files.push_back(f);
        }
        if (total <= m_limit)
        {
            return;
        }
        std::sort(files.begin(), files.end(), [](const F &a, const F &b) { return a.t < b.t; });
        for (const F &f : files)
        {
            if (total <= m_limit * 9 / 10)
            {
                break;
            }
            total -= f.size;
            fs::remove(f.p, ec);
        }
    }

    int64_t ImageLoader::usageOf(const std::set<std::string> &sha256s) const
    {
        int64_t total = 0;
        for (const std::string &sha : sha256s)
        {
            total += std::max<int64_t>(0, fileSize(fullPath(sha)));
        }
        return total;
    }

    int ImageLoader::clearCache(const std::set<std::string> &only, const std::set<std::string> &keep)
    {
        // full/<sha> and thumbs/<sha>_<side>.jpg: the checksum is the name up to the first '_' or '.'
        int removed = 0;
        std::error_code ec;
        for (const char *sub : {"full", "thumbs"})
        {
            for (const auto &e : fs::directory_iterator(u8path(joinPath(m_dir, sub)), ec))
            {
                const std::string name = pathToUtf8(e.path().filename());
                const std::string sha = name.substr(0, name.find_first_of("_."));
                if ((!only.empty() && !only.count(sha)) || keep.count(sha))
                {
                    continue;
                }
                if (fs::remove(e.path(), ec) && std::string(sub) == "full")
                {
                    ++removed;
                }
            }
        }
        return removed;
    }
}
