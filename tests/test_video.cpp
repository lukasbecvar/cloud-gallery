#include "core/Util.h"
#include "core/Tasks.h"
#include "hosts/Providers.h"
#include "media/Video.h"
#include "sync/ImageLoader.h"
#include "sync/UploadQueue.h"
#include "sync/VideoParts.h"
#include <doctest.h>
#include <SDL3/SDL.h>
#include <filesystem>
#include <string>
#include <vector>

using namespace cg;

namespace
{
    std::string clip()
    {
        return std::string(CG_FIXTURES_DIR) + "/video/sample.mp4";
    }

    class FakeCatbox final : public HostProvider
    {
        public:
            explicit FakeCatbox(std::shared_ptr<std::vector<Bytes>> uploads): received(std::move(uploads)) {}
            std::string id() const override { return "catbox"; }
            std::string displayName() const override { return "Fake Catbox"; }
            bool supportsGalleries() const override { return false; }
            int64_t maxFileSize() const override { return kVideoPartSize; }
            std::vector<std::string> acceptedExtensions() const override { return {"part"}; }
            int maxParallelUploadsPerHost() const override { return 1; }
            RemoteGallery createGallery(const std::string &) override { return {}; }
            UploadedImage upload(const std::string &localPath, const RemoteGallery *, ProgressFn progress) override
            {
                const auto bytes = readFile(localPath);
                if (bytes)
                {
                    received->push_back(*bytes);
                }
                if (progress)
                {
                    progress(bytes ? int64_t(bytes->size()) : 0, bytes ? int64_t(bytes->size()) : 0);
                }
                UploadedImage out;
                out.imageUrl = "https://files.catbox.moe/fake-" + std::to_string(received->size()) + ".part";
                return out;
            }

        private:
            std::shared_ptr<std::vector<Bytes>> received;
    };
}

TEST_CASE("video probing")
{
    const VideoInfo info = probeVideo(clip());
    REQUIRE_MESSAGE(info.ok, info.error);
    CHECK(info.width == 96);
    CHECK(info.height == 64);
    CHECK(info.videoCodec == "h264");
    CHECK(info.hasAudio());
    CHECK(info.durationSeconds > 1.5);
    CHECK(info.durationSeconds < 3.0);
    CHECK(info.frameRate > 10.0);
    CHECK(info.sizeBytes > 0);
    CHECK(info.rotationDegrees == 0);

    const VideoInfo missing = probeVideo("/does/not/exist.mp4");
    CHECK_FALSE(missing.ok);
    CHECK_FALSE(missing.error.empty());
}

TEST_CASE("video frames and thumbnails")
{
    Bitmap bmp;
    std::string err;
    REQUIRE_MESSAGE(videoFrameAt(clip(), 0.0, 0, bmp, &err), err);
    CHECK(bmp.w == 96);
    CHECK(bmp.h == 64);
    CHECK(bmp.valid());
    REQUIRE_MESSAGE(videoFrameAt(clip(), 1.0, 48, bmp, &err), err);
    CHECK(bmp.w == 48);
    CHECK(bmp.h == 32);
    CHECK(bmp.valid());
    CHECK_FALSE(videoFrameAt(clip(), 60.0, 0, bmp, &err));
}

TEST_CASE("video player decodes and seeks")
{
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");
    REQUIRE(SDL_Init(0));
    std::string openErr;
    VideoPlayer bad;
    CHECK_FALSE(bad.open("/does/not/exist.mp4", &openErr));
    CHECK_FALSE(bad.isOpen());
    CHECK_FALSE(openErr.empty());

    VideoPlayer player;
    std::string err;
    REQUIRE_MESSAGE(player.open(clip(), &err), err);
    CHECK(player.isOpen());
    CHECK(player.duration() > 1.5);
    CHECK_FALSE(player.playing());

    std::vector<uint8_t> rgba;
    int w = 0, h = 0;
    uint64_t serial = 0;
    bool got = false;
    for (int i = 0; i < 500 && !got; ++i)
    {
        got = player.frame(rgba, w, h, serial);
        if (!got)
        {
            SDL_Delay(10);
        }
    }
    REQUIRE(got);
    CHECK(w == 96);
    CHECK(h == 64);
    CHECK(rgba.size() == size_t(w) * size_t(h) * 4);
    CHECK(serial > 0);

    player.play();
    CHECK(player.playing());
    for (int i = 0; i < 300 && player.position() < 0.3; ++i)
    {
        SDL_Delay(10);
    }
    CHECK(player.position() >= 0.3);

    player.pause();
    CHECK_FALSE(player.playing());
    const double pausedAt = player.position();
    SDL_Delay(120);
    CHECK(player.position() == doctest::Approx(pausedAt).epsilon(0.02));

    player.seek(1.0);
    CHECK(player.position() == doctest::Approx(1.0));
    got = false;
    for (int i = 0; i < 500 && !got; ++i)
    {
        got = player.frame(rgba, w, h, serial);
        if (!got)
        {
            SDL_Delay(10);
        }
    }
    CHECK(got);

    player.close();
    CHECK_FALSE(player.isOpen());
}

TEST_CASE("video file recognition")
{
    CHECK(isVideoMime("video/mp4"));
    CHECK_FALSE(isVideoMime("image/jpeg"));
    CHECK(isVideoFile("clip.MP4"));
    CHECK(isVideoFile("https://example.invalid/a.mov?x=1"));
    CHECK(isVideoFile("content://document/primary%3Aclip.webm"));
    CHECK_FALSE(isVideoFile("photo.jpg"));
    CHECK_FALSE(isVideoFile("notes.txt"));
}

TEST_CASE("remote-only video list does not download video for a thumbnail")
{
    const std::string dir = joinPath(std::string("/tmp"), "cg-video-remote-" + newUuid());
    REQUIRE(makeDirs(dir));
    const std::string cache = joinPath(dir, "cache");
    ImageLoader loader(cache, 64 * 1024 * 1024);
    ImageSource source;
    source.sha256 = "remote-only";
    source.isVideo = true;
    loader.setSource("video", source);

    Bitmap bmp;
    std::string error;
    bool done = false;
    loader.load("video", 48, true, [&](Bitmap b, std::string err)
    {
        bmp = std::move(b);
        error = std::move(err);
        done = true;
    });
    for (int i = 0; i < 500 && !done; ++i)
    {
        MainQueue::drain();
        if (!done)
        {
            SDL_Delay(10);
        }
    }
    REQUIRE(done);
    CHECK_FALSE(bmp.valid());
    CHECK_FALSE(error.empty());
    size_t files = 0;
    std::error_code ec;
    for (const auto &e : std::filesystem::recursive_directory_iterator(cache, ec))
    {
        if (e.is_regular_file(ec))
        {
            ++files;
        }
    }
    CHECK(files == 0);
    std::filesystem::remove_all(dir);
}

TEST_CASE("video thumbnails")
{
    const std::string dir = joinPath(std::string("/tmp"), "cg-video-thumb-" + newUuid());
    REQUIRE(makeDirs(dir));
    ImageLoader loader(joinPath(dir, "cache"), 64 * 1024 * 1024);
    ImageSource source;
    source.sha256 = "video-thumb";
    source.stagedPath = clip();
    source.isVideo = true;
    loader.setSource("video", source);

    Bitmap bmp;
    std::string error;
    bool done = false;
    loader.load("video", 48, true, [&](Bitmap b, std::string err)
    {
        bmp = std::move(b);
        error = std::move(err);
        done = true;
    });
    for (int i = 0; i < 500 && !done; ++i)
    {
        MainQueue::drain();
        if (!done)
        {
            SDL_Delay(10);
        }
    }
    REQUIRE(done);
    CHECK_MESSAGE(bmp.valid(), error);
    CHECK(std::max(bmp.w, bmp.h) <= 48);
    std::filesystem::remove_all(dir);
}

TEST_CASE("split files into raw parts")
{
    namespace fs = std::filesystem;
    const std::string dir = joinPath(std::string("/tmp"), "cg-parts-" + newUuid());
    REQUIRE(makeDirs(dir));
    const std::string source = joinPath(dir, "source.bin");
    std::vector<uint8_t> bytes(1000);
    for (size_t i = 0; i < bytes.size(); ++i)
    {
        bytes[i] = uint8_t(i % 251);
    }
    REQUIRE(writeFileAtomic(source, bytes));

    const auto parts = splitFileParts("video-id", source, 300);
    REQUIRE(parts.size() == 4);
    CHECK(parts[0].partIndex == 0);
    CHECK(parts[1].partIndex == 1);
    CHECK(parts[2].partIndex == 2);
    CHECK(parts[3].partIndex == 3);
    CHECK(parts[0].offsetBytes == 0);
    CHECK(parts[0].sizeBytes == 300);
    CHECK(parts[1].offsetBytes == 300);
    CHECK(parts[1].sizeBytes == 300);
    CHECK(parts[2].offsetBytes == 600);
    CHECK(parts[2].sizeBytes == 300);
    CHECK(parts[3].offsetBytes == 900);
    CHECK(parts[3].sizeBytes == 100);
    CHECK(parts[0].sha256 == sha256Hex(std::vector<uint8_t>(bytes.begin(), bytes.begin() + 300)));
    CHECK(parts[0].id != parts[1].id);

    std::vector<uint8_t> rebuilt;
    for (const MediaPart &part : parts)
    {
        const std::string piece = joinPath(dir, "piece-" + std::to_string(part.partIndex));
        REQUIRE(extractFilePart(source, part.offsetBytes, part.sizeBytes, piece));
        const auto chunk = readFile(piece);
        REQUIRE(chunk.has_value());
        CHECK(chunk->size() == size_t(part.sizeBytes));
        rebuilt.insert(rebuilt.end(), chunk->begin(), chunk->end());
        CHECK(sha256FileRange(source, part.offsetBytes, part.sizeBytes) == part.sha256);
    }
    CHECK(rebuilt == bytes);
    fs::remove_all(dir);
}

TEST_CASE("video part size")
{
    CHECK(kVideoPartSize == 190 * 1024 * 1024);
}

TEST_CASE("video parts upload through Catbox one part at a time")
{
    namespace fs = std::filesystem;
    const std::string dir = joinPath(std::string("/tmp"), "cg-video-queue-" + newUuid());
    REQUIRE(makeDirs(dir));
    const std::string source = joinPath(dir, "source.mp4");
    std::vector<uint8_t> bytes(32);
    for (size_t i = 0; i < bytes.size(); ++i)
    {
        bytes[i] = uint8_t(i);
    }
    REQUIRE(writeFileAtomic(source, bytes));

    Database db;
    std::string error;
    REQUIRE(db.open(joinPath(dir, "test.sqlite"), &error));
    const auto gallery = db.createGallery("Video", {"catbox"});
    ImageRow video;
    video.galleryId = gallery.id;
    video.originalFilename = "source.mp4";
    video.sha256 = sha256Hex(bytes);
    video.mime = "video/mp4";
    video.sizeBytes = int64_t(bytes.size());
    video.stagedPath = source;
    db.insertImage(video, {});
    auto parts = splitFileParts(video.id, source, 7);
    REQUIRE(parts.size() == 5);
    db.insertMediaParts(parts);
    for (const MediaPart &part : parts)
    {
        db.addPartHost(part.id, "catbox");
    }

    ProviderRegistry registry;
    auto received = std::make_shared<std::vector<Bytes>>();
    registry.replaceProvider(std::make_unique<FakeCatbox>(received));
    UploadQueue queue(db, registry);
    queue.workDir = dir;
    bool completed = false;
    queue.onImageComplete = [&](const ImageRow &)
    {
        completed = true;
    };
    queue.kick();

    bool done = false;
    for (int i = 0; i < 500 && !done; ++i)
    {
        MainQueue::drain();
        queue.tick();
        done = true;
        for (const MediaPart &part : parts)
        {
            const auto hosts = db.partHosts(part.id);
            if (hosts.size() != 1 || hosts.front().status != HostStatus::Ok)
            {
                done = false;
            }
        }
        if (!done)
        {
            SDL_Delay(10);
        }
    }
    REQUIRE(done);
    CHECK(completed);
    CHECK(received->size() == parts.size());
    for (const MediaPart &part : parts)
    {
        bool found = false;
        for (const Bytes &chunk : *received)
        {
            found = found || sha256Hex(chunk) == part.sha256;
        }
        CHECK(found);
    }
    const auto links = db.partHostsForImage(video.id);
    CHECK(links.size() == parts.size());
    for (const PartHostRow &h : links)
    {
        CHECK(h.status == HostStatus::Ok);
        CHECK(startsWith(h.url, "https://files.catbox.moe/"));
        CHECK(h.attempts == 1);
    }
    CHECK(db.imageHosts(video.id).empty());
    fs::remove_all(dir);
}
