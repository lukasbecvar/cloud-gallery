#include "core/Tasks.h"
#include "core/Util.h"
#include "hosts/Providers.h"
#include "media/Cipher.h"
#include "media/Video.h"
#include "sync/ImageLoader.h"
#include "sync/RemoteVideo.h"
#include "sync/SyncService.h"
#include "sync/UploadQueue.h"
#include "sync/VideoCheck.h"
#include "sync/VideoParts.h"
#include <doctest.h>
#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <set>
#include <string>
#include <vector>

using namespace cg;

namespace
{
	std::string clip()
	{
		return std::string(CG_FIXTURES_DIR) + "/video/sample.mp4";
	}

	class FakeSyncProvider final : public HostProvider
	{
		public:
			explicit FakeSyncProvider(std::string id): m_id(std::move(id)) {}
			std::string id() const override { return m_id; }
			std::string displayName() const override { return "Fake " + m_id; }
			bool supportsGalleries() const override { return false; }
			int64_t maxFileSize() const override { return 10 * 1024 * 1024; }
			std::vector<std::string> acceptedExtensions() const override { return {"jpg", "jpeg", "png", "gif", "webp"}; }
			RemoteGallery createGallery(const std::string &) override { return {}; }
			UploadedImage upload(const std::string &localPath, const RemoteGallery *, ProgressFn progress) override
			{
				if (progress)
				{
					progress(fileSize(localPath), fileSize(localPath));
				}
				UploadedImage out;
				out.imageUrl = "https://example.invalid/" + m_id + "/" + fileName(localPath);
				out.thumbUrl = out.imageUrl;
				return out;
			}

		private:
			std::string m_id;
	};

	struct Received
	{
		std::mutex mutex;
		std::vector<std::pair<std::string, Bytes>> files;
	};

	class CapturingProvider final : public HostProvider
	{
		public:
			CapturingProvider(std::string id, Received *received): m_id(std::move(id)), m_received(received) {}
			std::string id() const override { return m_id; }
			std::string displayName() const override { return "Fake " + m_id; }
			bool supportsGalleries() const override { return false; }
			int64_t maxFileSize() const override { return 10 * 1024 * 1024; }
			std::vector<std::string> acceptedExtensions() const override { return {"jpg", "jpeg", "png"}; }
			RemoteGallery createGallery(const std::string &) override { return {}; }
			UploadedImage upload(const std::string &localPath, const RemoteGallery *, ProgressFn) override
			{
				checkLocalFile(localPath);
				{
					std::lock_guard<std::mutex> lock(m_received->mutex);
					m_received->files.push_back({localPath, readFile(localPath).value_or(Bytes{})});
				}
				UploadedImage out;
				out.imageUrl = "https://example.invalid/" + m_id + "/" + fileName(localPath);
				return out;
			}

		private:
			std::string m_id;
			Received *m_received;
	};

	class ExtensionCheckingProvider final : public HostProvider
	{
		public:
			explicit ExtensionCheckingProvider(std::vector<std::string> *received): m_received(received) {}
			std::string id() const override { return "pixhost"; }
			std::string displayName() const override { return "Fake Pixhost"; }
			bool supportsGalleries() const override { return false; }
			int64_t maxFileSize() const override { return 10 * 1024 * 1024; }
			std::vector<std::string> acceptedExtensions() const override { return {"jpg", "jpeg", "png", "gif"}; }
			RemoteGallery createGallery(const std::string &) override { return {}; }
			UploadedImage upload(const std::string &localPath, const RemoteGallery *, ProgressFn) override
			{
				checkLocalFile(localPath);
				m_received->push_back(localPath);
				UploadedImage out;
				out.imageUrl = "https://example.invalid/" + fileName(localPath);
				return out;
			}

		private:
			std::vector<std::string> *m_received;
	};

	class RejectPngProvider final : public HostProvider
	{
		public:
			explicit RejectPngProvider(std::vector<std::string> *received): m_received(received) {}
			std::string id() const override { return "imagebam"; }
			std::string displayName() const override { return "Fake ImageBam"; }
			bool supportsGalleries() const override { return false; }
			int64_t maxFileSize() const override { return 10 * 1024 * 1024; }
			std::vector<std::string> acceptedExtensions() const override { return {"jpg", "jpeg", "png", "gif"}; }
			RemoteGallery createGallery(const std::string &) override { return {}; }
			UploadedImage upload(const std::string &localPath, const RemoteGallery *, ProgressFn) override
			{
				const std::string suffix = fileSuffix(localPath);
				m_received->push_back(suffix);
				if (suffix != "jpg" && suffix != "jpeg")
				{
					throw HostError(id(), HostError::Kind::Rejected, fileName(localPath) + ": type ." + suffix + " not accepted");
				}
				UploadedImage out;
				out.imageUrl = "https://example.invalid/imagebam/" + fileName(localPath);
				return out;
			}

		private:
			std::vector<std::string> *m_received;
	};

	class FakeCatbox final : public HostProvider
	{
		public:
			explicit FakeCatbox(std::shared_ptr<std::vector<Bytes>> uploads): received(std::move(uploads)) {}
			std::string id() const override { return "catbox"; }
			std::string displayName() const override { return "Fake Catbox"; }
			bool supportsGalleries() const override { return false; }
			int64_t maxFileSize() const override { return kVideoPartSize; }
			std::vector<std::string> acceptedExtensions() const override { return {"part"}; }
			bool storesPhotos() const override { return false; }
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

TEST_CASE("folder import lists only images and videos of the folder itself")
{
	namespace fs = std::filesystem;
	const std::string dir = joinPath(std::string("/tmp"), "cg-folder-" + newUuid());
	REQUIRE(makeDirs(joinPath(dir, "sub")));
	for (const char *n : {"img10.jpg", "img2.PNG", "clip.mp4", "notes.txt", "sub/inner.jpg"})
	{
		REQUIRE(writeFileAtomic(joinPath(dir, n), Bytes{1}));
	}
	const auto files = listMediaFiles(dir);
	REQUIRE(files.size() == 3);
	CHECK(fileName(files[0]) == "clip.mp4");
	CHECK(fileName(files[1]) == "img2.PNG");
	CHECK(fileName(files[2]) == "img10.jpg");
	fs::remove_all(dir);
}

namespace
{
	RemotePartsSource::Fetch fileFetch(std::atomic<int> *calls = nullptr)
	{
		return [calls](const std::string &url, int64_t first, int64_t last, std::vector<uint8_t> &out, const std::function<bool()> &)
		{
			if (calls)
			{
				++*calls;
			}
			const auto bytes = readFile(url);
			if (!bytes || last >= int64_t(bytes->size()))
			{
				return false;
			}
			out.assign(bytes->begin() + first, bytes->begin() + last + 1);
			return true;
		};
	}

	std::vector<RemotePart> splitToFiles(const Bytes &data, const std::string &dir, int64_t partSize)
	{
		std::vector<RemotePart> parts;
		for (int64_t off = 0; off < int64_t(data.size()); off += partSize)
		{
			const int64_t n = std::min<int64_t>(partSize, int64_t(data.size()) - off);
			const std::string path = joinPath(dir, "p" + std::to_string(parts.size()));
			writeFileAtomic(path, Bytes(data.begin() + off, data.begin() + off + n));
			parts.push_back({off, n, path});
		}
		return parts;
	}
}

TEST_CASE("a remote video reads the right bytes across parts and blocks")
{
	namespace fs = std::filesystem;
	const std::string dir = joinPath(std::string("/tmp"), "cg-stream-" + newUuid());
	REQUIRE(makeDirs(dir));
	Bytes data(RemotePartsSource::kBlock * 3 + 12345);
	for (size_t i = 0; i < data.size(); ++i)
	{
		data[i] = uint8_t((i * 131) ^ (i >> 9));
	}
	const auto parts = splitToFiles(data, dir, 3'000'001);
	std::atomic<int> calls{0};
	RemotePartsSource src(parts, int64_t(data.size()), fileFetch(&calls));
	CHECK(src.size() == int64_t(data.size()));
	std::vector<uint8_t> buf(70000);
	for (int64_t off : {int64_t(0), int64_t(2'999'990), RemotePartsSource::kBlock - 5, int64_t(data.size()) - 100, int64_t(4'000'000)})
	{
		int got = 0;
		while (got < int(buf.size()) && off + got < int64_t(data.size()))
		{
			const int n = src.read(off + got, buf.data() + got, int(buf.size()) - got);
			REQUIRE(n > 0);
			got += n;
		}
		CHECK(std::equal(buf.begin(), buf.begin() + got, data.begin() + off));
	}
	CHECK(src.read(int64_t(data.size()), buf.data(), 10) == 0);
	src.cancel();
	CHECK(src.read(0, buf.data(), 10) == -1);
	fs::remove_all(dir);
}

TEST_CASE("the player streams a video from its parts")
{
	namespace fs = std::filesystem;
	const std::string dir = joinPath(std::string("/tmp"), "cg-stream-play-" + newUuid());
	REQUIRE(makeDirs(dir));
	const auto bytes = readFile(clip());
	REQUIRE(bytes);
	const auto parts = splitToFiles(*bytes, dir, int64_t(bytes->size() / 3 + 1));
	auto source = std::make_shared<RemotePartsSource>(parts, int64_t(bytes->size()), fileFetch());
	VideoPlayer player;
	std::string error;
	REQUIRE_MESSAGE(player.openSource(source, &error), error);
	CHECK(player.duration() > 0);
	CHECK(player.info().width > 0);
	std::vector<uint8_t> rgba;
	int w = 0, h = 0;
	uint64_t serial = 0;
	bool frame = false;
	for (int i = 0; i < 300 && !frame; ++i)
	{
		frame = player.frame(rgba, w, h, serial);
		if (!frame)
		{
			SDL_Delay(10);
		}
	}
	CHECK(frame);
	CHECK(w > 0);
	player.close();
	fs::remove_all(dir);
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
	REQUIRE_MESSAGE(videoPoster(clip(), 48, bmp, &err), err);
	CHECK(bmp.w == 48);
	CHECK(bmp.valid());
}

TEST_CASE("blank video frames are recognised")
{
	auto solid = [](uint8_t v)
	{
		Bitmap b;
		b.w = 80;
		b.h = 60;
		b.rgba.assign(size_t(b.w) * b.h * 4, v);
		return b;
	};
	CHECK(isBlankFrame(solid(0)));
	CHECK(isBlankFrame(solid(255)));
	CHECK(isBlankFrame(solid(128)));
	Bitmap varied = solid(0);
	for (int y = 0; y < varied.h; ++y)
	{
		for (int x = 0; x < varied.w; ++x)
		{
			uint8_t *px = &varied.rgba[(size_t(y) * varied.w + x) * 4];
			px[0] = uint8_t(40 + x * 2);
			px[1] = uint8_t(40 + y * 2);
			px[2] = uint8_t(60 + (x + y) % 100);
			px[3] = 255;
		}
	}
	CHECK_FALSE(isBlankFrame(varied));
	Bitmap letterbox = solid(0);
	for (int y = 0; y < 10; ++y)
	{
		for (int x = 0; x < 10; ++x)
		{
			std::memset(&letterbox.rgba[(size_t(y) * letterbox.w + x) * 4], 150, 3);
		}
	}
	CHECK(isBlankFrame(letterbox));
	CHECK(frameInterest(varied) > frameInterest(letterbox));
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

TEST_CASE("ImageLoader ensureCached restores staged original")
{
	const std::string dir = joinPath(std::string("/tmp"), "cg-ensure-cached-" + newUuid());
	REQUIRE(makeDirs(dir));
	const std::string source = joinPath(dir, "source.jpg");
	const Bytes original{1, 2, 3, 4};
	REQUIRE(writeFileAtomic(source, original));
	ImageLoader loader(joinPath(dir, "cache"), 1024 * 1024);
	ImageSource src;
	src.sha256 = sha256Hex(original);
	src.stagedPath = source;
	loader.setSource("image", src);
	std::string error;
	CHECK(loader.ensureCached("image", &error));
	CHECK(error.empty());
	const auto cached = readFile(loader.fullPath(src.sha256));
	REQUIRE(cached);
	CHECK(*cached == original);
	std::filesystem::remove_all(dir);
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
	const auto gallery = db.createGallery("Video", {});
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

TEST_CASE("sync checks photo copies on every host and retries recoverable failures")
{
	namespace fs = std::filesystem;
	const std::string dir = joinPath(std::string("/tmp"), "cg-sync-photo-" + newUuid());
	REQUIRE(makeDirs(dir));
	Database db;
	REQUIRE(db.open(joinPath(dir, "test.sqlite"), nullptr));
	const auto gallery = db.createGallery("Sync", {});
	ImageRow img;
	img.galleryId = gallery.id;
	img.originalFilename = "photo.jpg";
	img.sha256 = "photo-sha";
	img.mime = "image/jpeg";
	img.sizeBytes = 3;
	db.insertImage(img, {});

	ImageLoader loader(joinPath(dir, "cache"), 1024 * 1024);
	const Bytes original{1, 2, 3};
	REQUIRE(writeFileAtomic(loader.fullPath(img.sha256), original));
	ProviderRegistry registry;
	UploadQueue queue(db, registry);
	SyncService sync(db, registry, loader, queue);

	const auto ids = registry.photoHostIds();
	REQUIRE(ids.size() >= 2);
	db.ensureImageHost(img.id, ids[0]);
	auto hosts = db.imageHosts(img.id);
	for (auto &h : hosts)
	{
		if (h.hostId == ids[0])
		{
			h.status = HostStatus::Ok;
			h.imageUrl = "https://example.invalid/a.jpg";
			db.saveImageHost(h);
		}
	}
	db.ensureImageHost(img.id, ids[1]);
	hosts = db.imageHosts(img.id);
	for (auto &h : hosts)
	{
		if (h.hostId == ids[1])
		{
			h.status = HostStatus::Failed;
			h.error = "network error: timeout";
			h.attempts = 3;
			h.nextAttemptAt = 12345;
			db.saveImageHost(h);
		}
	}

	const SyncReport report = sync.checkAndQueue();
	CHECK(report.checked == 1);
	CHECK(report.photos == 1);
	CHECK(report.videos == 0);
	CHECK(report.complete == 0);
	CHECK(report.queued + report.retried + report.alreadyPending >= ids.size() - 1);
	CHECK(report.retried >= 1);
	CHECK(report.failed == 0);

	hosts = db.imageHosts(img.id);
	CHECK(hosts.size() == ids.size());
	for (const std::string &id : ids)
	{
		const auto it = std::find_if(hosts.begin(), hosts.end(), [&](const ImageHostRow &h) { return h.hostId == id; });
		REQUIRE(it != hosts.end());
		if (id == ids[0])
		{
			CHECK(it->status == HostStatus::Ok);
		}
		else
		{
			CHECK(it->status == HostStatus::Pending);
			CHECK(it->error.empty());
			CHECK(it->attempts == 0);
			CHECK(it->nextAttemptAt == 0);
		}
	}
	fs::remove_all(dir);
}

TEST_CASE("photos under the copy minimum are queued on the other photo hosts")
{
	namespace fs = std::filesystem;
	const std::string dir = joinPath(std::string("/tmp"), "cg-rebalance-" + newUuid());
	REQUIRE(makeDirs(dir));
	Database db;
	REQUIRE(db.open(joinPath(dir, "test.sqlite"), nullptr));
	const auto gallery = db.createGallery("Rebalance", {"pixhost", "imgbox"});
	auto addPhoto = [&](const std::string &name, const std::vector<std::string> &okHosts)
	{
		ImageRow img;
		img.galleryId = gallery.id;
		img.originalFilename = name;
		img.sha256 = "sha-" + name;
		img.mime = "image/jpeg";
		db.insertImage(img, okHosts);
		for (ImageHostRow h : db.imageHosts(img.id))
		{
			h.status = HostStatus::Ok;
			h.imageUrl = "https://example.invalid/" + h.hostId + "/" + name;
			db.saveImageHost(h);
		}
		return img.id;
	};
	const std::string single = addPhoto("single.jpg", {"pixhost"});
	const std::string twice = addPhoto("twice.jpg", {"pixhost", "imgbox"});

	ImageLoader loader(joinPath(dir, "cache"), 1024 * 1024);
	ProviderRegistry registry;
	UploadQueue queue(db, registry);
	SyncService sync(db, registry, loader, queue);
	const SyncReport report = sync.queueUnderReplicated();
	CHECK(report.checked == 1);
	CHECK(report.queued == 2);
	CHECK(report.failed == 0);

	const auto hosts = db.imageHosts(single);
	REQUIRE(hosts.size() == 3);
	for (const ImageHostRow &h : hosts)
	{
		CHECK(h.hostId != "catbox");
		CHECK(h.status == (h.hostId == "pixhost" ? HostStatus::Ok : HostStatus::Pending));
	}
	CHECK(db.imageHosts(twice).size() == 2);
	fs::remove_all(dir);
}

TEST_CASE("video parts are joined only when every part and the whole file verify")
{
	namespace fs = std::filesystem;
	const std::string dir = joinPath(std::string("/tmp"), "cg-assemble-" + newUuid());
	REQUIRE(makeDirs(dir));
	const std::string source = joinPath(dir, "source.mp4");
	Bytes bytes(2500);
	for (size_t i = 0; i < bytes.size(); ++i)
	{
		bytes[i] = uint8_t((i * 7) % 253);
	}
	REQUIRE(writeFileAtomic(source, bytes));
	const auto parts = splitFileParts("video", source, 1000);
	REQUIRE(parts.size() == 3);
	CHECK(validPartLayout(parts, 2500));
	const std::string whole = sha256Hex(bytes);
	const std::string out = joinPath(dir, whole);
	auto fromSource = [&](const MediaPart &p, const std::string &piece) -> std::string
	{
		return extractFilePart(source, p.offsetBytes, p.sizeBytes, piece) ? std::string() : std::string("read failed");
	};

	SUBCASE("intact parts")
	{
		CHECK(assembleParts(parts, 2500, whole, out, fromSource, {}).empty());
		CHECK(readFile(out) == bytes);
	}
	SUBCASE("parts uploaded with the unique marker")
	{
		std::set<std::string> shas;
		auto marked = [&](const MediaPart &p, const std::string &piece) -> std::string
		{
			if (!extractFilePart(source, p.offsetBytes, p.sizeBytes, piece) || !appendPartMarker(piece))
			{
				return "read failed";
			}
			CHECK(fileSize(piece) > p.sizeBytes);
			CHECK(sha256FileRange(piece, 0, p.sizeBytes) == p.sha256);
			shas.insert(sha256Hex(*readFile(piece)));
			return {};
		};
		CHECK(assembleParts(parts, 2500, whole, out, marked, {}).empty());
		CHECK(readFile(out) == bytes);
		CHECK(shas.size() == parts.size());
	}
	SUBCASE("a changed part is rejected before anything is written")
	{
		auto corrupt = [&](const MediaPart &p, const std::string &piece) -> std::string
		{
			const std::string err = fromSource(p, piece);
			if (p.partIndex == 1)
			{
				Bytes b = *readFile(piece);
				b[10] ^= 0xff;
				writeFileAtomic(piece, b);
			}
			return err;
		};
		const std::string err = assembleParts(parts, 2500, whole, out, corrupt, {});
		CHECK(err.find("SHA-256 mismatch in video part 2") != std::string::npos);
		CHECK_FALSE(fileExists(out));
	}
	SUBCASE("parts that verify but do not make the recorded file are rejected")
	{
		CHECK(assembleParts(parts, 2500, sha256Hex(Bytes{1, 2, 3}), out, fromSource, {}).find("joined video") != std::string::npos);
		CHECK_FALSE(fileExists(out));
	}
	SUBCASE("gaps, overlaps and a wrong total are refused")
	{
		auto gap = parts;
		gap[2].offsetBytes += 1;
		CHECK_FALSE(validPartLayout(gap, 2500));
		CHECK_FALSE(validPartLayout(parts, 2499));
		CHECK_FALSE(validPartLayout({}, 0));
		CHECK_FALSE(assembleParts(gap, 2500, whole, out, fromSource, {}).empty());
	}
	SUBCASE("cancelling leaves nothing behind and reports no error")
	{
		int fetched = 0;
		auto counting = [&](const MediaPart &p, const std::string &piece) -> std::string
		{
			++fetched;
			return fromSource(p, piece);
		};
		CHECK(assembleParts(parts, 2500, whole, out, counting, [&] { return fetched >= 1; }).empty());
		CHECK(fetched == 1);
		CHECK_FALSE(fileExists(out));
	}
	size_t leftovers = 0;
	for (const auto &e : fs::directory_iterator(dir))
	{
		leftovers += e.path().filename().string().find(".tmp-") != std::string::npos;
	}
	CHECK(leftovers == 0);
	fs::remove_all(dir);
}

TEST_CASE("image loader reports host downloads only while they run")
{
	namespace fs = std::filesystem;
	const std::string dir = joinPath(std::string("/tmp"), "cg-loader-" + newUuid());
	REQUIRE(makeDirs(dir));
	ImageLoader loader(joinPath(dir, "cache"), 1024 * 1024);
	ImageSource src;
	src.sha256 = "missing-sha";
	src.urls.push_back({"pixhost", "http://127.0.0.1:9/never.jpg", "missing-sha"});
	loader.setSource("photo", src);
	CHECK_FALSE(loader.downloading("photo"));
	bool done = false;
	std::string error;
	loader.load("photo", 256, true, [&](Bitmap, std::string e)
	{
		done = true;
		error = e;
	});
	for (int i = 0; i < 1000 && !done; ++i)
	{
		MainQueue::drain();
		if (!done)
		{
			SDL_Delay(10);
		}
	}
	REQUIRE(done);
	CHECK(error.find("pixhost") != std::string::npos);
	CHECK_FALSE(loader.downloading("photo"));
	fs::remove_all(dir);
}

TEST_CASE("sync leaves skipped copies alone once a photo has 2 copies")
{
	namespace fs = std::filesystem;
	const std::string dir = joinPath(std::string("/tmp"), "cg-sync-skipped-" + newUuid());
	REQUIRE(makeDirs(dir));
	Database db;
	REQUIRE(db.open(joinPath(dir, "test.sqlite"), nullptr));
	const auto gallery = db.createGallery("Skipped", {"pixhost", "imgbox", "imagebam"});
	auto addPhoto = [&](const std::string &name, int okCopies)
	{
		ImageRow img;
		img.galleryId = gallery.id;
		img.originalFilename = name;
		img.sha256 = "sha-" + name;
		img.mime = "image/jpeg";
		db.insertImage(img, {"pixhost", "imgbox", "imagebam"});
		int ok = 0;
		for (ImageHostRow h : db.imageHosts(img.id))
		{
			if (h.hostId == "imagebam")
			{
				h.status = HostStatus::Skipped;
				h.tooLarge = 1;
				h.error = "Too large for ImageBam – skipped";
			}
			else
			{
				h.status = ok++ < okCopies ? HostStatus::Ok : HostStatus::Failed;
				h.imageUrl = h.status == HostStatus::Ok ? "https://example.invalid/" + name : "";
				h.error = h.status == HostStatus::Failed ? "network error: timeout" : "";
			}
			db.saveImageHost(h);
		}
		return img.id;
	};
	const std::string safe = addPhoto("safe.jpg", 2);
	const std::string single = addPhoto("single.jpg", 1);
	ImageLoader loader(joinPath(dir, "cache"), 1024 * 1024);
	ProviderRegistry registry;
	UploadQueue queue(db, registry);
	SyncService sync(db, registry, loader, queue);
	const SyncReport report = sync.checkAndQueue();
	CHECK(report.skipped == 1);
	CHECK(report.complete == 1);
	for (const ImageHostRow &h : db.imageHosts(safe))
	{
		CHECK(h.status != HostStatus::Pending);
	}
	int pending = 0;
	for (const ImageHostRow &h : db.imageHosts(single))
	{
		pending += h.status == HostStatus::Pending;
	}
	CHECK(pending == 2);
	fs::remove_all(dir);
}

TEST_CASE("an unreachable host does not make the original count as lost")
{
	namespace fs = std::filesystem;
	const std::string dir = joinPath(std::string("/tmp"), "cg-gone-" + newUuid());
	REQUIRE(makeDirs(dir));
	ImageLoader loader(joinPath(dir, "cache"), 1024 * 1024);
	ImageSource src;
	src.sha256 = "sha";
	src.urls.push_back({"pixhost", "http://127.0.0.1:9/a.jpg", "sha"});
	loader.setSource("img", src);
	std::string error;
	CHECK_FALSE(loader.ensureCached("img", &error));
	CHECK(error.find("cannot be downloaded right now") != std::string::npos);
	CHECK(error.find(ImageLoader::kOriginalGone) == std::string::npos);
	fs::remove_all(dir);
}

TEST_CASE("sync restores at most two originals at a time")
{
	namespace fs = std::filesystem;
	const std::string dir = joinPath(std::string("/tmp"), "cg-throttle-" + newUuid());
	REQUIRE(makeDirs(dir));
	Database db;
	REQUIRE(db.open(joinPath(dir, "test.sqlite"), nullptr));
	ProviderRegistry registry;
	UploadQueue queue(db, registry);
	std::atomic<int> running{0}, peak{0}, done{0};
	queue.restoreSource = [&](const std::string &, std::string *)
	{
		const int now = ++running;
		int seen = peak.load();
		while (now > seen && !peak.compare_exchange_weak(seen, now))
		{
		}
		SDL_Delay(30);
		--running;
		++done;
		return true;
	};
	for (int i = 0; i < 6; ++i)
	{
		ImageRow img;
		img.id = "img-" + std::to_string(i);
		img.galleryId = "g";
		img.mime = "image/jpeg";
		img.sha256 = "sha-" + std::to_string(i);
		queue.restoreCache(img);
		CHECK(queue.restoringCount() <= UploadQueue::kMaxRestores);
	}
	for (int i = 0; i < 500 && done < 6; ++i)
	{
		MainQueue::drain();
		SDL_Delay(5);
	}
	CHECK(done == 6);
	CHECK(peak <= UploadQueue::kMaxRestores);
	fs::remove_all(dir);
}

TEST_CASE("an upload uses the best copy when the original is gone")
{
	namespace fs = std::filesystem;
	const std::string dir = joinPath(std::string("/tmp"), "cg-best-copy-" + newUuid());
	REQUIRE(makeDirs(dir));
	Database db;
	REQUIRE(db.open(joinPath(dir, "test.sqlite"), nullptr));
	const auto gallery = db.createGallery("Best", {"pixhost", "imgbox"});
	ImageRow img;
	img.galleryId = gallery.id;
	img.originalFilename = "photo.png";
	img.sha256 = "lost-original";
	img.mime = "image/png";
	db.insertImage(img, {"pixhost", "imgbox"});
	ImageLoader loader(joinPath(dir, "cache"), 64 * 1024 * 1024);
	Bitmap bmp;
	bmp.w = bmp.h = 8;
	bmp.rgba.assign(8 * 8 * 4, 200);
	const Bytes copy = encodeJpeg(bmp, 70);
	const std::string copySha = sha256Hex(copy);
	REQUIRE(writeFileAtomic(loader.fullPath(copySha), copy));
	for (ImageHostRow h : db.imageHosts(img.id))
	{
		if (h.hostId == "pixhost")
		{
			h.status = HostStatus::Ok;
			h.imageUrl = "https://example.invalid/copy.jpg";
			h.variantSha = copySha;
			db.saveImageHost(h);
		}
	}
	ImageSource src;
	src.sha256 = img.sha256;
	src.urls.push_back({"pixhost", "https://example.invalid/copy.jpg", copySha, false});
	loader.setSource(img.id, src);

	ProviderRegistry registry;
	registry.replaceProvider(std::make_unique<FakeSyncProvider>("imgbox"));
	UploadQueue queue(db, registry);
	queue.workDir = dir;
	queue.cachedOriginal = [&](const std::string &sha) { return loader.fullPath(sha); };
	queue.restoreSource = [&](const std::string &id, std::string *error) { return loader.ensureCached(id, error); };
	queue.bestCopy = [&](const std::string &id, std::string *error) { return loader.bestCopy(id, error); };
	queue.start();
	bool done = false;
	for (int i = 0; i < 500 && !done; ++i)
	{
		MainQueue::drain();
		queue.tick();
		for (const ImageHostRow &h : db.imageHosts(img.id))
		{
			done = done || (h.hostId == "imgbox" && h.status == HostStatus::Ok);
		}
		if (!done)
		{
			SDL_Delay(10);
		}
	}
	REQUIRE(done);
	for (const ImageHostRow &h : db.imageHosts(img.id))
	{
		if (h.hostId == "imgbox")
		{
			CHECK(h.variantSha == copySha);
		}
	}
	fs::remove_all(dir);
}

TEST_CASE("video posters survive clearing the cache")
{
	namespace fs = std::filesystem;
	const std::string dir = joinPath(std::string("/tmp"), "cg-poster-" + newUuid());
	REQUIRE(makeDirs(dir));
	const std::string staged = joinPath(dir, "clip.mp4");
	REQUIRE(copyFile(clip(), staged));
	ImageLoader loader(joinPath(dir, "cache"), 64 * 1024 * 1024);
	loader.setPosterDir(joinPath(dir, "posters"));
	ImageSource src;
	src.sha256 = "video-sha";
	src.isVideo = true;
	src.stagedPath = staged;
	loader.setSource("v", src);
	auto loadThumb = [&]
	{
		bool done = false;
		Bitmap out;
		loader.load("v", 256, true, [&](Bitmap b, std::string)
		{
			out = std::move(b);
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
		return out;
	};
	CHECK(loadThumb().valid());
	CHECK(fileExists(joinPath(dir, "posters/video-sha_256.jpg")));
	loader.clearCache();
	removeFile(staged);
	src.stagedPath.clear();
	loader.setSource("v", src);
	CHECK(loadThumb().valid());
	loader.removePosters("video-sha");
	CHECK_FALSE(fileExists(joinPath(dir, "posters/video-sha_256.jpg")));
	fs::remove_all(dir);
}

TEST_CASE("paused uploads wait until resumed")
{
	namespace fs = std::filesystem;
	const std::string dir = joinPath(std::string("/tmp"), "cg-pause-" + newUuid());
	REQUIRE(makeDirs(dir));
	Database db;
	REQUIRE(db.open(joinPath(dir, "test.sqlite"), nullptr));
	const auto gallery = db.createGallery("Pause", {"pixhost"});
	const std::string staged = joinPath(dir, "a.jpg");
	REQUIRE(writeFileAtomic(staged, Bytes{1, 2, 3}));
	ImageRow img;
	img.galleryId = gallery.id;
	img.originalFilename = "a.jpg";
	img.mime = "image/jpeg";
	img.sha256 = sha256Hex(Bytes{1, 2, 3});
	img.stagedPath = staged;
	db.insertImage(img, {"pixhost"});
	ProviderRegistry registry;
	registry.replaceProvider(std::make_unique<FakeSyncProvider>("pixhost"));
	UploadQueue queue(db, registry);
	queue.workDir = dir;
	queue.setPaused(true);
	queue.start();
	auto run = [&](int ms)
	{
		for (int i = 0; i < ms / 10; ++i)
		{
			MainQueue::drain();
			queue.tick();
			SDL_Delay(10);
		}
		return db.imageHosts(img.id).front().status;
	};
	CHECK(run(300) == HostStatus::Pending);
	CHECK_FALSE(queue.busy());
	queue.setPaused(false);
	std::string status;
	for (int i = 0; i < 50 && status != HostStatus::Ok; ++i)
	{
		status = run(100);
	}
	CHECK(status == HostStatus::Ok);
	fs::remove_all(dir);
}

TEST_CASE("sync actually uploads missing photo copies")
{
	namespace fs = std::filesystem;
	const std::string dir = joinPath(std::string("/tmp"), "cg-sync-upload-" + newUuid());
	REQUIRE(makeDirs(dir));
	Database db;
	REQUIRE(db.open(joinPath(dir, "test.sqlite"), nullptr));
	const auto gallery = db.createGallery("Sync upload", {});
	ImageRow img;
	img.galleryId = gallery.id;
	img.originalFilename = "photo.jpg";
	img.sha256 = sha256Hex(Bytes{1, 2, 3});
	img.mime = "image/jpeg";
	img.sizeBytes = 3;
	db.insertImage(img, {});
	ImageLoader loader(joinPath(dir, "cache"), 1024 * 1024);
	REQUIRE(writeFileAtomic(loader.fullPath(img.sha256), Bytes{1, 2, 3}));

	ProviderRegistry registry;
	const auto ids = registry.photoHostIds();
	for (const std::string &id : ids)
	{
		registry.replaceProvider(std::make_unique<FakeSyncProvider>(id));
	}
	UploadQueue queue(db, registry);
	queue.cachedOriginal = [&loader](const std::string &sha) { return loader.fullPath(sha); };
	queue.start();
	SyncService sync(db, registry, loader, queue);
	const SyncReport report = sync.checkAndQueue();
	CHECK(report.queued + report.retried + report.alreadyPending >= ids.size());

	bool done = false;
	for (int i = 0; i < 500 && !done; ++i)
	{
		MainQueue::drain();
		queue.tick();
		const auto hosts = db.imageHosts(img.id);
		done = hosts.size() == ids.size() && std::all_of(hosts.begin(), hosts.end(), [](const ImageHostRow &h) { return h.status == HostStatus::Ok; });
		if (!done)
		{
			SDL_Delay(10);
		}
	}
	if (!done)
	{
		for (const ImageHostRow &h : db.imageHosts(img.id))
		{
			CHECK_MESSAGE(h.status == HostStatus::Ok, (h.hostId + ": " + h.status + " " + h.error));
		}
	}
	REQUIRE(done);
	fs::remove_all(dir);
}

TEST_CASE("extensionless cached originals get a correctly suffixed provider copy")
{
	namespace fs = std::filesystem;
	const std::string dir = joinPath(std::string("/tmp"), "cg-suffix-" + newUuid());
	REQUIRE(makeDirs(dir));
	Database db;
	REQUIRE(db.open(joinPath(dir, "test.sqlite"), nullptr));
	const auto gallery = db.createGallery("Suffix", {"pixhost"});
	const Bytes original{1, 2, 3};
	const std::string sha = sha256Hex(original);
	const std::string cached = joinPath(dir, sha);
	REQUIRE(writeFileAtomic(cached, original));

	ImageRow img;
	img.galleryId = gallery.id;
	img.originalFilename = "0259.jpg";
	img.mime = "image/jpeg";
	img.sha256 = sha;
	img.sizeBytes = int64_t(original.size());
	db.insertImage(img, {"pixhost"});

	ProviderRegistry registry;
	std::vector<std::string> received;
	registry.replaceProvider(std::make_unique<ExtensionCheckingProvider>(&received));
	UploadQueue queue(db, registry);
	queue.workDir = dir;
	queue.cachedOriginal = [&](const std::string &) { return cached; };
	queue.start();
	queue.kick();

	bool done = false;
	for (int i = 0; i < 500 && !done; ++i)
	{
		MainQueue::drain();
		queue.tick();
		const auto hosts = db.imageHosts(img.id);
		done = !hosts.empty() && hosts.front().status == HostStatus::Ok;
		if (!done)
		{
			SDL_Delay(10);
		}
	}
	if (!done)
	{
		const auto hosts = db.imageHosts(img.id);
		REQUIRE(!hosts.empty());
		CHECK_MESSAGE(hosts.front().status == HostStatus::Ok, (hosts.front().error));
	}
	REQUIRE(done);
	REQUIRE(received.size() == 1);
	CHECK(fileSuffix(received.front()) == "jpg");
	CHECK(fileName(received.front()).find(".source.jpg") != std::string::npos);
	CHECK(readFile(received.front()) == std::nullopt);
	CHECK(readFile(cached) == original);
	fs::remove_all(dir);
}

TEST_CASE("ImageBam type rejection retries with per-host JPEG without changing original")
{
	namespace fs = std::filesystem;
	const std::string dir = joinPath(std::string("/tmp"), "cg-format-" + newUuid());
	REQUIRE(makeDirs(dir));
	const std::string source = joinPath(dir, "original.png");
	Bitmap bmp;
	bmp.w = bmp.h = 8;
	bmp.rgba.resize(size_t(bmp.w) * bmp.h * 4);
	for (size_t i = 0; i < bmp.rgba.size(); i += 4)
	{
		bmp.rgba[i] = 255;
		bmp.rgba[i + 3] = 255;
	}
	const Bytes originalPng = encodePng(bmp);
	REQUIRE(!originalPng.empty());
	REQUIRE(writeFileAtomic(source, originalPng));

	Database db;
	REQUIRE(db.open(joinPath(dir, "test.sqlite"), nullptr));
	const auto gallery = db.createGallery("Format", {"imagebam"});
	ImageRow img;
	img.galleryId = gallery.id;
	img.originalFilename = "original.png";
	img.mime = "image/png";
	img.sizeBytes = int64_t(originalPng.size());
	img.sha256 = sha256Hex(originalPng);
	img.stagedPath = source;
	db.insertImage(img, {"imagebam"});

	ProviderRegistry registry;
	std::vector<std::string> received;
	registry.replaceProvider(std::make_unique<RejectPngProvider>(&received));
	UploadQueue queue(db, registry);
	queue.workDir = dir;
	queue.cachedOriginal = [&](const std::string &sha) { return joinPath(dir, sha); };
	queue.start();
	queue.kick();

	bool done = false;
	for (int i = 0; i < 500 && !done; ++i)
	{
		MainQueue::drain();
		queue.tick();
		const auto hosts = db.imageHosts(img.id);
		done = !hosts.empty() && hosts.front().status == HostStatus::Ok;
		if (!done)
		{
			SDL_Delay(10);
		}
	}
	if (!done)
	{
		const auto hosts = db.imageHosts(img.id);
		REQUIRE(!hosts.empty());
		CHECK_MESSAGE(hosts.front().status == HostStatus::Ok, (hosts.front().error));
	}
	REQUIRE(done);
	CHECK(std::find(received.begin(), received.end(), "png") != received.end());
	CHECK(std::find(received.begin(), received.end(), "jpg") != received.end());
	CHECK(received.size() == 2);
	const auto originalBytes = readFile(source);
	REQUIRE(originalBytes);
	CHECK(*originalBytes == originalPng);
	const auto hosts = db.imageHosts(img.id);
	REQUIRE(!hosts.empty());
	CHECK(!hosts.front().variantSha.empty());
	fs::remove_all(dir);
}

TEST_CASE("sync retries and uploads missing video parts from local source")
{
	namespace fs = std::filesystem;
	const std::string dir = joinPath(std::string("/tmp"), "cg-sync-video-upload-" + newUuid());
	REQUIRE(makeDirs(dir));
	const std::string source = joinPath(dir, "source.mp4");
	Bytes bytes(1024);
	for (size_t i = 0; i < bytes.size(); ++i)
	{
		bytes[i] = uint8_t(i % 251);
	}
	REQUIRE(writeFileAtomic(source, bytes));

	Database db;
	REQUIRE(db.open(joinPath(dir, "test.sqlite"), nullptr));
	const auto gallery = db.createGallery("Video sync upload", {});
	ImageLoader loader(joinPath(dir, "cache"), 1024 * 1024);
	ProviderRegistry registry;
	auto received = std::make_shared<std::vector<Bytes>>();
	registry.replaceProvider(std::make_unique<FakeCatbox>(received));
	UploadQueue queue(db, registry);
	queue.workDir = dir;
	queue.cachedOriginal = [&loader](const std::string &sha) { return loader.fullPath(sha); };
	queue.start();
	SyncService sync(db, registry, loader, queue);

	ImageRow video;
	video.galleryId = gallery.id;
	video.originalFilename = "clip.mp4";
	video.mime = "video/mp4";
	video.sha256 = sha256Hex(bytes);
	video.sizeBytes = int64_t(bytes.size());
	video.stagedPath = source;
	std::vector<MediaPart> parts(1);
	parts[0].partIndex = 0;
	parts[0].offsetBytes = 0;
	parts[0].sizeBytes = int64_t(bytes.size());
	parts[0].sha256 = sha256FileRange(source, 0, int64_t(bytes.size()));
	db.insertVideo(video, parts);
	REQUIRE(db.mediaParts(video.id).size() == 1);
	const std::string partId = db.mediaParts(video.id).front().id;

	auto failed = db.partHosts(partId);
	REQUIRE(failed.size() == 1);
	auto h = failed.front();
	h.status = HostStatus::Failed;
	h.error = "network error: timeout";
	h.attempts = 1;
	h.nextAttemptAt = 12345;
	db.savePartHost(h);

	const SyncReport report = sync.checkAndQueue();
	CHECK(report.retried == 1);
	CHECK(report.queued == 0);
	bool done = false;
	for (int i = 0; i < 500 && !done; ++i)
	{
		MainQueue::drain();
		queue.tick();
		const auto links = db.partHosts(partId);
		done = !links.empty() && links.front().status == HostStatus::Ok && !links.front().url.empty();
		if (!done)
		{
			SDL_Delay(10);
		}
	}
	if (!done)
	{
		for (const PartHostRow &h : db.partHosts(partId))
		{
			CHECK_MESSAGE(h.status == HostStatus::Ok, (h.hostId + ": " + h.status + " " + h.error));
		}
	}
	REQUIRE(done);
	REQUIRE(received->size() == 1);
	CHECK(received->front() == bytes);
	fs::remove_all(dir);
}

TEST_CASE("sync scans complete and recoverable/permanently rejected video parts")
{
	namespace fs = std::filesystem;
	const std::string dir = joinPath(std::string("/tmp"), "cg-sync-video-" + newUuid());
	REQUIRE(makeDirs(dir));
	Database db;
	REQUIRE(db.open(joinPath(dir, "test.sqlite"), nullptr));
	const auto gallery = db.createGallery("Video sync", {});
	ImageLoader loader(joinPath(dir, "cache"), 1024 * 1024);
	ProviderRegistry registry;
	UploadQueue queue(db, registry);
	SyncService sync(db, registry, loader, queue);

	ImageRow video;
	video.galleryId = gallery.id;
	video.originalFilename = "clip.mp4";
	video.mime = "video/mp4";
	video.sha256 = "video-sha";
	MediaPart part;
	part.id = "part-id";
	part.imageId = video.id;
	part.partIndex = 0;
	part.offsetBytes = 0;
	part.sizeBytes = 4;
	part.sha256 = "part-sha";
	video.id = newUuid();
	part.imageId = video.id;
	std::vector<MediaPart> parts{part};
	db.insertVideo(video, parts);
	REQUIRE(db.mediaParts(video.id).size() == 1);
	const std::string partId = db.mediaParts(video.id).front().id;

	auto links = db.partHostsForImage(video.id);
	REQUIRE(links.size() == 1);
	auto h = links.front();
	h.status = HostStatus::Ok;
	h.url = "https://files.catbox.moe/a.part";
	db.savePartHost(h);
	SyncReport completeReport = sync.checkAndQueue();
	CHECK(completeReport.videos == 1);
	CHECK(completeReport.complete == 1);
	CHECK(completeReport.queued == 0);
	CHECK(completeReport.retried == 0);

	h.status = HostStatus::Failed;
	h.url.clear();
	h.error = "network error: timeout";
	h.attempts = UploadQueue::kMaxAttempts;
	h.nextAttemptAt = 12345;
	db.savePartHost(h);
	SyncReport retryReport = sync.checkAndQueue();
	CHECK(retryReport.retried == 1);
	links = db.partHostsForImage(video.id);
	REQUIRE(links.size() == 1);
	CHECK(links.front().partId == partId);
	CHECK(links.front().status == HostStatus::Pending);
	CHECK(links.front().attempts == 0);
	CHECK(links.front().nextAttemptAt == 0);
	CHECK(links.front().error.empty());
	CHECK(retryReport.failed >= 1);

	h.status = HostStatus::Failed;
	h.error = "catbox: rejected: type .part not accepted";
	db.savePartHost(h);
	const SyncReport permanentReport = sync.checkAndQueue();
	CHECK(permanentReport.retried == 0);
	links = db.partHostsForImage(video.id);
	REQUIRE(links.size() == 1);
	CHECK(links.front().status == HostStatus::Failed);
	fs::remove_all(dir);
}

TEST_CASE("sync retry classification avoids permanently rejected uploads")
{
	CHECK(SyncService::retryableFailure("network error: timeout"));
	CHECK(SyncService::retryableFailure("HTTP 500 from /upload"));
	CHECK(SyncService::retryableFailure("rate limited (HTTP 429)"));
	CHECK_FALSE(SyncService::retryableFailure("x: type .foo not accepted"));
	CHECK_FALSE(SyncService::retryableFailure("File type not allowed."));
	CHECK_FALSE(SyncService::retryableFailure("host changed its page/response format; provider needs an update"));
	CHECK_FALSE(SyncService::retryableFailure("cannot read local copy"));
	CHECK_FALSE(SyncService::retryableFailure("unknown host"));
}

TEST_CASE("unique uploads send marked bytes and keep the original")
{
	namespace fs = std::filesystem;
	const std::string dir = joinPath(std::string("/tmp"), "cg-unique-upload-" + newUuid());
	REQUIRE(makeDirs(dir));
	Database db;
	REQUIRE(db.open(joinPath(dir, "test.sqlite"), nullptr));
	const auto gallery = db.createGallery("Unique", {});
	Bitmap bmp;
	bmp.w = bmp.h = 8;
	bmp.rgba.assign(8 * 8 * 4, 128);
	const Bytes original = encodeJpeg(bmp, 90);
	Received received;
	ProviderRegistry registry;
	const auto ids = registry.photoHostIds();
	for (const std::string &id : ids)
	{
		registry.replaceProvider(std::make_unique<CapturingProvider>(id, &received));
	}
	ImageRow img;
	img.galleryId = gallery.id;
	img.originalFilename = "photo.jpg";
	img.sha256 = sha256Hex(original);
	img.mime = "image/jpeg";
	img.sizeBytes = int64_t(original.size());
	img.stagedPath = joinPath(dir, "staged.jpg");
	REQUIRE(writeFileAtomic(img.stagedPath, original));
	db.insertImage(img, ids);

	UploadQueue queue(db, registry);
	queue.setUniqueUploads(true, false);
	queue.start();
	bool done = false;
	for (int i = 0; i < 500 && !done; ++i)
	{
		MainQueue::drain();
		queue.tick();
		const auto hosts = db.imageHosts(img.id);
		done = !hosts.empty() && std::all_of(hosts.begin(), hosts.end(), [](const ImageHostRow &h) { return h.status == HostStatus::Ok; });
		if (!done)
		{
			SDL_Delay(10);
		}
	}
	REQUIRE(done);
	std::lock_guard<std::mutex> lock(received.mutex);
	REQUIRE(received.files.size() == db.imageHosts(img.id).size());
	std::set<std::string> shas;
	for (auto &[path, bytes] : received.files)
	{
		CHECK(bytes != original);
		shas.insert(sha256Hex(bytes));
		CHECK(stripUniqueMarker(bytes));
		CHECK(bytes == original);
		CHECK_FALSE(fileExists(path));
	}
	CHECK(shas.size() == received.files.size());
	for (const ImageHostRow &h : db.imageHosts(img.id))
	{
		CHECK(h.variantSha.empty());
	}
	CHECK(readFile(img.stagedPath) == original);
	fs::remove_all(dir);
}

namespace
{
	struct EncryptedUpload
	{
		std::string dir = joinPath(std::string("/tmp"), "cg-encrypted-" + newUuid());
		Database db;
		Received received;
		ProviderRegistry registry;
		ImageRow img;
		Bytes original;
		EncryptedUpload(const std::string &key, int side)
		{
			REQUIRE(makeDirs(dir));
			REQUIRE(db.open(joinPath(dir, "test.sqlite"), nullptr));
			Bitmap bmp;
			bmp.w = bmp.h = side;
			bmp.rgba.resize(size_t(side) * size_t(side) * 4);
			for (size_t i = 0; i < bmp.rgba.size(); ++i)
			{
				bmp.rgba[i] = i % 4 == 3 ? 255 : uint8_t(i * 7919 >> 5);
			}
			original = encodeJpeg(bmp, 95);
			for (const char *id : {"pixhost", "imgbox"})
			{
				registry.replaceProvider(std::make_unique<CapturingProvider>(id, &received));
			}
			img.galleryId = db.createGallery("Encrypted", {}).id;
			img.originalFilename = "secret name.jpg";
			img.sha256 = sha256Hex(original);
			img.mime = "image/jpeg";
			img.sizeBytes = int64_t(original.size());
			img.stagedPath = joinPath(dir, "staged.jpg");
			img.encKey = key;
			REQUIRE(writeFileAtomic(img.stagedPath, original));
			db.insertImage(img, {"pixhost", "imgbox"});
		}
		~EncryptedUpload() { std::filesystem::remove_all(dir); }
		bool run(UploadQueue &queue, const std::string &status)
		{
			queue.workDir = dir;
			queue.start();
			for (int i = 0; i < 1000; ++i)
			{
				MainQueue::drain();
				queue.tick();
				const auto hosts = db.imageHosts(img.id);
				if (std::all_of(hosts.begin(), hosts.end(), [&](const ImageHostRow &h) { return h.status == status; }))
				{
					return true;
				}
				SDL_Delay(10);
			}
			return false;
		}
	};
}

TEST_CASE("encrypted uploads never send the photo itself")
{
	EncryptedUpload t(newPhotoKey(), 8);
	UploadQueue queue(t.db, t.registry);
	queue.setUniqueUploads(true, false);
	queue.checkEncrypted = [&](const std::string &url, const std::string &key, const std::string &sha) -> std::optional<bool>
	{
		if (url.find("imgbox") != std::string::npos)
		{
			return std::nullopt;
		}
		return key == t.img.encKey && sha == t.img.sha256;
	};
	CHECK(t.run(queue, HostStatus::Ok));
	std::lock_guard<std::mutex> lock(t.received.mutex);
	CHECK(t.received.files.size() == 2);
	for (const auto &[path, bytes] : t.received.files)
	{
		Bytes plain;
		CHECK(path.find("secret") == std::string::npos);
		CHECK(fileSuffix(path) == "png");
		CHECK(decryptPhoto(bytes, t.img.encKey, plain));
		CHECK(plain == t.original);
		CHECK_FALSE(fileExists(path));
	}
	CHECK(readFile(t.img.stagedPath) == t.original);
}

TEST_CASE("a photo that cannot be encrypted is not uploaded")
{
	EncryptedUpload t("broken key", 8);
	UploadQueue queue(t.db, t.registry);
	CHECK(t.run(queue, HostStatus::Failed));
	std::lock_guard<std::mutex> lock(t.received.mutex);
	CHECK(t.received.files.empty());
}

TEST_CASE("an encrypted copy the host re-encoded is replaced by a smaller one")
{
	EncryptedUpload t(newPhotoKey(), 400);
	UploadQueue queue(t.db, t.registry);
	queue.checkEncrypted = [&](const std::string &url, const std::string &, const std::string &sha)
	{
		return std::optional<bool>(url.find("imgbox") == std::string::npos || sha != t.img.sha256);
	};
	CHECK(t.run(queue, HostStatus::Ok));
	for (const ImageHostRow &h : t.db.imageHosts(t.img.id))
	{
		CHECK(h.variantSha.empty() == (h.hostId == "pixhost"));
	}
	std::lock_guard<std::mutex> lock(t.received.mutex);
	CHECK(t.received.files.size() == 3);
	for (const auto &[path, bytes] : t.received.files)
	{
		Bytes plain;
		CHECK(decryptPhoto(bytes, t.img.encKey, plain));
	}
}

namespace
{
	struct RemoteVideoFixture
	{
		std::string dir = joinPath(std::string("/tmp"), "cg-video-check-" + newUuid());
		Database db;
		std::unique_ptr<ImageLoader> loader;
		ImageRow video;
		Bytes bytes;
		std::vector<RemotePart> files;
		std::map<std::string, long> answers;
		std::map<std::string, int64_t> sizes;
		std::atomic<bool> cancelled{false};
		RemoteVideoFixture()
		{
			REQUIRE(makeDirs(dir));
			REQUIRE(db.open(joinPath(dir, "test.sqlite"), nullptr));
			loader = std::make_unique<ImageLoader>(joinPath(dir, "cache"), 64 * 1024 * 1024);
			loader->setPosterDir(joinPath(dir, "posters"));
			bytes = readFile(clip()).value_or(Bytes{});
			files = splitToFiles(bytes, dir, int64_t(bytes.size() / 3 + 1));
			video.galleryId = db.createGallery("Videos", {}).id;
			video.originalFilename = "clip.mp4";
			video.mime = "video/mp4";
			video.sha256 = sha256Hex(bytes);
			video.sizeBytes = int64_t(bytes.size());
			std::vector<MediaPart> parts;
			for (const RemotePart &f : files)
			{
				parts.push_back({{}, {}, int(parts.size()), f.offset, f.size, "sha"});
			}
			db.insertVideo(video, parts);
			for (const MediaPart &p : db.mediaParts(video.id))
			{
				PartHostRow h = db.partHosts(p.id).front();
				h.status = HostStatus::Ok;
				h.url = files[size_t(p.partIndex)].url;
				db.savePartHost(h);
			}
		}
		~RemoteVideoFixture() { std::filesystem::remove_all(dir); }
		VideoCheckResult check()
		{
			const VideoCheckJob job = makeVideoCheck(db, *loader, *db.image(video.id));
			const VideoCheckResult r = runVideoCheck(job, *loader, cancelled, [this](const std::string &url, int64_t *size, bool *ranges)
			{
				HttpResponse a;
				a.status = answers.count(url) ? answers[url] : 206;
				*ranges = a.status == 206;
				*size = sizes.count(url) ? sizes[url] : fileSize(url);
				return a;
			}, fileFetch());
			applyVideoCheck(db, job, r);
			return r;
		}
		std::string status(size_t part) const { return db.partHosts(db.mediaParts(video.id)[part].id).front().status; }
	};
}

TEST_CASE("a remote video gets its thumbnail without being downloaded")
{
	RemoteVideoFixture t;
	REQUIRE(t.files.size() == 3);
	const VideoCheckResult r = t.check();
	CHECK(r.present.size() == 3);
	CHECK(r.gone.empty());
	CHECK_MESSAGE(r.posterAdded, r.posterError);
	CHECK(t.loader->hasPoster(t.video.sha256));
	CHECK_FALSE(fileExists(t.loader->fullPath(t.video.sha256)));
	CHECK(decodeImage(readFile(joinPath(t.dir, "posters/" + t.video.sha256 + "_256.jpg")).value_or(Bytes{})).valid());
	CHECK_FALSE(t.check().posterAdded);
}

TEST_CASE("a missing video part is reported and comes back after an outage")
{
	RemoteVideoFixture t;
	const std::string url = t.files[1].url;
	t.answers[url] = 404;
	const VideoCheckResult r = t.check();
	CHECK(r.gone.size() == 1);
	CHECK_FALSE(r.posterAdded);
	CHECK_FALSE(r.posterError.empty());
	CHECK(t.status(0) == HostStatus::Ok);
	CHECK(t.status(1) == HostStatus::Failed);
	CHECK(t.db.partHosts(t.db.mediaParts(t.video.id)[1].id).front().url == url);

	ProviderRegistry registry;
	UploadQueue queue(t.db, registry);
	SyncService(t.db, registry, *t.loader, queue).checkAndQueue();
	CHECK(t.status(1) == HostStatus::Failed);

	t.answers.clear();
	CHECK(t.check().posterAdded);
	CHECK(t.status(1) == HostStatus::Ok);

	t.sizes[url] = 5;
	CHECK(t.check().gone.size() == 1);
	CHECK(t.status(1) == HostStatus::Failed);
}

TEST_CASE("sync downloads only complete videos missing on this computer")
{
	RemoteVideoFixture t;
	auto wanted = [&t](bool download)
	{
		VideoCheckJob job = makeVideoCheck(t.db, *t.loader, *t.db.image(t.video.id));
		job.download = download;
		return canDownload(job, t.check());
	};
	CHECK(wanted(true));
	CHECK_FALSE(wanted(false));
	t.answers[t.files[1].url] = 503;
	CHECK_FALSE(wanted(true));
	t.answers[t.files[1].url] = 404;
	CHECK_FALSE(wanted(true));
	t.answers.clear();
	REQUIRE(writeFileAtomic(t.loader->fullPath(t.video.sha256), t.bytes));
	CHECK_FALSE(wanted(true));
}

TEST_CASE("a part emptied on the host is not reported as available")
{
	RemoteVideoFixture t;
	t.answers[t.files[0].url] = 200;
	t.sizes[t.files[0].url] = 0;
	const VideoCheckResult r = t.check();
	CHECK(r.gone.size() == 1);
	CHECK(r.present.size() == 2);
	CHECK(t.status(0) == HostStatus::Failed);
	CHECK(t.status(1) == HostStatus::Ok);
}

TEST_CASE("a missing part of a local video is uploaded again")
{
	RemoteVideoFixture t;
	REQUIRE(writeFileAtomic(t.loader->fullPath(t.video.sha256), t.bytes));
	t.answers[t.files[2].url] = 404;
	const VideoCheckResult r = t.check();
	CHECK(r.gone.size() == 1);
	CHECK(r.posterAdded);
	CHECK(t.status(1) == HostStatus::Ok);
	CHECK(t.status(2) == HostStatus::Pending);
}

TEST_CASE("an unreachable video host changes nothing")
{
	for (const long answer : {0L, 200L, 403L, 429L, 503L})
	{
		RemoteVideoFixture t;
		t.answers[t.files[0].url] = answer;
		t.sizes[t.files[0].url] = 5;
		const VideoCheckResult r = t.check();
		CHECK(r.gone.empty());
		CHECK(r.unknown > 0);
		CHECK(r.hostDown == (answer == 0 || answer >= 429));
		for (size_t i = 0; i < 3; ++i)
		{
			CHECK(t.status(i) == HostStatus::Ok);
		}
	}
}

TEST_CASE("sync can be limited to one gallery")
{
	RemoteVideoFixture t;
	const std::string other = t.db.createGallery("Other", {}).id;
	ProviderRegistry registry;
	UploadQueue queue(t.db, registry);
	SyncService sync(t.db, registry, *t.loader, queue);
	CHECK(sync.checkAndQueue(other).checked == 0);
	CHECK(sync.checkAndQueue(t.video.galleryId).checked == 1);
	CHECK(sync.checkAndQueue().checked == 1);
}
