#include "app/Settings.h"
#include "core/Log.h"
#include "core/Tasks.h"
#include "core/Util.h"
#include "db/Database.h"
#include "media/Cipher.h"
#include "media/Image.h"
#include "net/Http.h"
#include "sync/ImageLoader.h"
#include <doctest.h>
#include <SDL3/SDL.h>
#include <sqlite3.h>
#include <algorithm>
#include <filesystem>
#include <thread>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace cg;

namespace
{
	struct TempDir
	{
		std::string path;
		TempDir()
		{
			path = (std::filesystem::temp_directory_path() / ("cg-test-" + newUuid())).string();
			makeDirs(path);
		}
		~TempDir()
		{
			std::error_code ec;
			std::filesystem::remove_all(path, ec);
		}
		std::string file(const std::string &n) const { return joinPath(path, n); }
	};

	Bitmap gradient(int w, int h, bool noisy = false)
	{
		Bitmap b;
		b.w = w;
		b.h = h;
		b.rgba.resize(size_t(w) * h * 4);
		for (int y = 0; y < h; ++y)
		{
			for (int x = 0; x < w; ++x)
			{
				uint8_t *p = &b.rgba[(size_t(y) * w + x) * 4];
				p[0] = uint8_t(x * 255 / w);
				p[1] = uint8_t(noisy ? (x * y / 7 + x * 13) & 255 : y * 255 / h);
				p[2] = uint8_t(noisy ? (x ^ (y * 3)) & 255 : 128);
				p[3] = 255;
			}
		}
		return b;
	}

	Bytes withExif(const Bytes &jpeg)
	{
		std::string payload("Exif\0\0", 6);
		payload += "GPS-SECRET-LOCATION";
		Bytes seg = {0xFF, 0xE1, uint8_t((payload.size() + 2) >> 8), uint8_t((payload.size() + 2) & 0xFF)};
		seg.insert(seg.end(), payload.begin(), payload.end());
		Bytes out(jpeg.begin(), jpeg.begin() + 2);
		out.insert(out.end(), seg.begin(), seg.end());
		out.insert(out.end(), jpeg.begin() + 2, jpeg.end());
		return out;
	}

	bool contains(const Bytes &b, const std::string &needle)
	{
		return std::search(b.begin(), b.end(), needle.begin(), needle.end()) != b.end();
	}
}

namespace
{
	struct FileServer
	{
		int fd = -1;
		int port = 0;
		std::thread thread;
		FileServer(const Bytes &body, int requests)
		{
			fd = socket(AF_INET, SOCK_STREAM, 0);
			sockaddr_in addr{};
			addr.sin_family = AF_INET;
			addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr);
			socklen_t len = sizeof addr;
			getsockname(fd, reinterpret_cast<sockaddr *>(&addr), &len);
			port = ntohs(addr.sin_port);
			listen(fd, 4);
			thread = std::thread([this, body, requests]
			{
				for (int i = 0; i < requests; ++i)
				{
					const int c = accept(fd, nullptr, nullptr);
					if (c < 0)
					{
						return;
					}
					char buf[4096];
					(void)recv(c, buf, sizeof buf, 0);
					const std::string head = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
					(void)send(c, head.data(), head.size(), MSG_NOSIGNAL);
					(void)send(c, body.data(), body.size(), MSG_NOSIGNAL);
					close(c);
				}
			});
		}
		~FileServer()
		{
			shutdown(fd, SHUT_RDWR);
			close(fd);
			thread.join();
		}
		std::string url() const { return "http://127.0.0.1:" + std::to_string(port) + "/file"; }
	};
}

TEST_CASE("download to file reports progress and cancellation")
{
	TempDir dir;
	HttpSession http;
	const std::string source = std::string(CG_FIXTURES_DIR) + "/video/sample.mp4";
	FileServer server(*readFile(source), 2);
	const std::string output = dir.file("downloaded.mp4");
	int progressCalls = 0;
	int64_t lastSent = 0;
	const HttpResponse r = http.getToFile(server.url(), output, {}, 30'000, {}, [&](int64_t sent, int64_t)
	{
		++progressCalls;
		lastSent = sent;
	});
	REQUIRE_MESSAGE(r.error.empty(), (r.error + "; HTTP " + std::to_string(r.status)));
	CHECK(progressCalls > 0);
	CHECK(lastSent == fileSize(source));
	CHECK(r.receivedBytes == fileSize(source));
	CHECK(readFile(output) == readFile(source));

	const HttpResponse cancelled = http.getToFile(server.url(), dir.file("cancelled.mp4"), {}, 30'000, [] { return true; });
	CHECK_FALSE(cancelled.ok());
}

TEST_CASE("a host copy with the unique marker restores the exact original")
{
	TempDir dir;
	const Bytes original = encodeJpeg(gradient(16, 16), 90);
	Bytes marked;
	REQUIRE(addUniqueMarker(original, marked));
	FileServer server(marked, 2);
	ImageLoader loader(dir.file("cache"), 64 * 1024 * 1024);
	ImageSource src;
	src.sha256 = sha256Hex(original);
	src.width = src.height = 16;
	src.urls.push_back({"imgbox", server.url(), src.sha256});
	loader.setSource("img", src);

	std::string error;
	CHECK(loader.ensureCached("img", &error));
	CHECK(readFile(loader.fullPath(src.sha256)) == original);
	CHECK(loader.verifyCopies("img").empty());
}

TEST_CASE("a re-encoded host copy is shown but never restored as the original")
{
	TempDir dir;
	const Bytes original = encodePng(gradient(16, 16));
	const Bytes reencoded = encodeJpeg(gradient(16, 16), 80);
	REQUIRE(sha256Hex(original) != sha256Hex(reencoded));
	FileServer server(reencoded, 3);
	ImageLoader loader(dir.file("cache"), 64 * 1024 * 1024);
	std::string modifiedHost, modifiedSha;
	loader.onModifiedCopy = [&](const std::string &, const std::string &host, const std::string &sha)
	{
		modifiedHost = host;
		modifiedSha = sha;
	};
	ImageSource src;
	src.sha256 = sha256Hex(original);
	src.width = src.height = 16;
	src.urls.push_back({"imgbox", server.url(), src.sha256});
	loader.setSource("img", src);

	std::string error;
	CHECK_FALSE(loader.ensureCached("img", &error));
	CHECK(error.find("exact original is not on any host") != std::string::npos);
	CHECK(error.find("re-encoded") != std::string::npos);
	CHECK_FALSE(fileExists(loader.fullPath(src.sha256)));
	CHECK(modifiedHost == "imgbox");
	CHECK(modifiedSha == sha256Hex(reencoded));

	bool done = false;
	Bitmap shown;
	loader.load("img", 0, false, [&](Bitmap b, std::string)
	{
		shown = std::move(b);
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
	CHECK(shown.w == 16);

	src.width = 32;
	loader.setSource("img", src);
	CHECK_FALSE(loader.ensureCached("img", &error));
	CHECK(error.find("host returned different data") != std::string::npos);
}

TEST_CASE("cache clearing by kind keeps protected originals")
{
	TempDir dir;
	ImageLoader loader(dir.file("cache"), 64 * 1024 * 1024);
	for (const char *sha : {"photo", "video", "only-here", "orphan"})
	{
		REQUIRE(writeFileAtomic(loader.fullPath(sha), Bytes{1, 2, 3}));
		REQUIRE(writeFileAtomic(joinPath(dir.file("cache"), std::string("thumbs/") + sha + "_256.jpg"), Bytes{4}));
	}
	CHECK(loader.usageOf({"photo", "video"}) == 6);
	CHECK(loader.clearCache({"video"}, {}) == 1);
	CHECK_FALSE(fileExists(loader.fullPath("video")));
	CHECK_FALSE(fileExists(dir.file("cache/thumbs/video_256.jpg")));
	CHECK(fileExists(loader.fullPath("photo")));
	CHECK(loader.clearCache({}, {"only-here"}) == 2);
	CHECK(fileExists(loader.fullPath("only-here")));
	CHECK_FALSE(fileExists(loader.fullPath("photo")));
	CHECK_FALSE(fileExists(loader.fullPath("orphan")));
}

TEST_CASE("Sync caches only full-size copies; uploads may use any best copy")
{
	TempDir dir;
	const Bytes compressed = encodeJpeg(gradient(8, 8), 60);
	FileServer server(compressed, 2);
	ImageLoader loader(dir.file("cache"), 64 * 1024 * 1024);
	ImageSource src;
	src.sha256 = "original-sha";
	src.width = src.height = 16;
	src.urls.push_back({"pixhost", server.url(), sha256Hex(compressed), false});
	loader.setSource("img", src);
	std::string error;
	CHECK_FALSE(loader.cacheBest("img", &error));
	CHECK_FALSE(fileExists(loader.fullPath(sha256Hex(compressed))));
	CHECK(loader.bestCopy("img", &error) == sha256Hex(compressed));
	CHECK(fileExists(loader.fullPath(sha256Hex(compressed))));
}

TEST_CASE("clearing failed uploads stops retrying them")
{
	TempDir dir;
	Database db;
	REQUIRE(db.open(dir.file("clear.sqlite"), nullptr));
	const auto g = db.createGallery("G", {"pixhost", "imgbox"});
	ImageRow img;
	img.galleryId = g.id;
	img.originalFilename = "a.jpg";
	img.sha256 = "sha";
	db.insertImage(img, {"pixhost", "imgbox"});
	for (ImageHostRow h : db.imageHosts(img.id))
	{
		h.status = h.hostId == "imgbox" ? HostStatus::Failed : HostStatus::Ok;
		db.saveImageHost(h);
	}
	REQUIRE(db.statusCounts(2).failed == 1);
	CHECK(db.clearFailed() == 1);
	CHECK(db.statusCounts(2).failed == 0);
	CHECK(db.statusCounts(2).pending == 0);
	CHECK(db.retryFailed() == 0);
	for (const ImageHostRow &h : db.imageHosts(img.id))
	{
		CHECK(h.status == (h.hostId == "imgbox" ? HostStatus::Skipped : HostStatus::Ok));
	}
}

TEST_CASE("switching an image host in the settings applies to every gallery")
{
	TempDir dir;
	Database db;
	REQUIRE(db.open(dir.file("hosts.sqlite"), nullptr));
	const auto g = db.createGallery("G", {"pixhost", "imgbox"});
	ImageRow photo;
	photo.galleryId = g.id;
	photo.originalFilename = "a.jpg";
	photo.sha256 = "a";
	photo.mime = "image/jpeg";
	db.insertImage(photo, {"pixhost", "imgbox"});
	ImageRow video;
	video.galleryId = g.id;
	video.originalFilename = "v.mp4";
	video.sha256 = "v";
	video.mime = "video/mp4";
	db.insertImage(video, {});
	for (ImageHostRow h : db.imageHosts(photo.id))
	{
		h.status = h.hostId == "pixhost" ? HostStatus::Ok : HostStatus::Failed;
		h.imageUrl = "https://x/" + h.hostId;
		db.saveImageHost(h);
	}

	const auto other = db.createGallery("Other", {});
	ImageRow second;
	second.galleryId = other.id;
	second.originalFilename = "b.jpg";
	second.sha256 = "b";
	second.mime = "image/jpeg";
	db.insertImage(second, {"pixhost"});

	CHECK(db.setImageHostEnabled("imagebam", true) == 2);
	CHECK(db.setImageHostEnabled("imagebam", true) == 0);
	CHECK(db.imageHosts(video.id).empty());
	bool queued = false;
	for (const ImageHostRow &h : db.imageHosts(photo.id))
	{
		queued = queued || (h.hostId == "imagebam" && h.status == HostStatus::Pending);
	}
	CHECK(queued);

	CHECK(db.setImageHostEnabled("imgbox", false) == 0);
	CHECK(db.setImageHostEnabled("pixhost", false) == 0);
	std::vector<std::string> left;
	for (const ImageHostRow &h : db.imageHosts(photo.id))
	{
		left.push_back(h.hostId + ":" + h.status);
	}
	std::sort(left.begin(), left.end());
	CHECK(left == std::vector<std::string>{"imagebam:pending", "pixhost:ok"});
}

TEST_CASE("a failed extra host is a warning, fewer than 2 copies a failure")
{
	TempDir dir;
	Database db;
	REQUIRE(db.open(dir.file("warn.sqlite"), nullptr));
	const std::vector<std::string> hosts = {"pixhost", "imgbox", "imagebam"};
	const auto g = db.createGallery("G", hosts);
	auto add = [&](const std::string &name, int okHosts)
	{
		ImageRow img;
		img.galleryId = g.id;
		img.originalFilename = name;
		img.sha256 = name;
		db.insertImage(img, hosts);
		int n = 0;
		for (ImageHostRow h : db.imageHosts(img.id))
		{
			h.status = n++ < okHosts ? HostStatus::Ok : HostStatus::Failed;
			db.saveImageHost(h);
		}
		return img.id;
	};
	add("two.jpg", 2);
	StatusCounts c = db.statusCounts(2);
	CHECK(c.failed == 0);
	CHECK(c.warning == 1);
	CHECK(db.gallery(g.id)->failedCount == 0);
	CHECK(db.gallery(g.id)->warningCount == 1);
	add("one.jpg", 1);
	c = db.statusCounts(2);
	CHECK(c.failed == 2);
	CHECK(c.warning == 1);
	CHECK(c.pending == 0);
	CHECK(db.gallery(g.id)->failedCount == 2);
	CHECK(db.gallery(g.id)->warningCount == 1);

	ImageRow img;
	img.galleryId = g.id;
	img.originalFilename = "queued.jpg";
	img.sha256 = "queued";
	db.insertImage(img, hosts);
	ImageHostRow first = db.imageHosts(img.id).front();
	first.status = HostStatus::Failed;
	db.saveImageHost(first);
	c = db.statusCounts(2);
	CHECK(c.pending == 2);
	CHECK(c.failed == 2);
	CHECK(c.warning == 2);
}

TEST_CASE("gallery lifecycle")
{
	TempDir dir;
	Database db;
	std::string err;
	REQUIRE(db.open(dir.file("t.sqlite"), &err));

	const auto g = db.createGallery("Dovolená", {"pixhost", "imgbox"});
	CHECK(db.galleries().size() == 1);
	CHECK(db.galleryHostIds(g.id) == std::vector<std::string>{"pixhost", "imgbox"});

	ImageRow a;
	a.galleryId = g.id;
	a.originalFilename = "a.jpg";
	a.sha256 = "aa";
	ImageRow b;
	b.galleryId = g.id;
	b.originalFilename = "b.jpg";
	b.sha256 = "bb";
	db.insertImage(a, {"pixhost", "imgbox"});
	db.insertImage(b, {"pixhost", "imgbox"});
	CHECK(a.position == 0);
	CHECK(b.position == 1);
	CHECK(db.gallery(g.id)->coverImageId == a.id);
	CHECK(db.queueJobs().size() == 4);
	for (const QueueJob &j : db.queueJobs())
	{
		CHECK(j.image.id == j.row.imageId);
		CHECK(j.image.galleryId == j.galleryId);
		CHECK_FALSE(j.image.originalFilename.empty());
	}

	auto jobs = db.imageHosts(a.id);
	jobs[0].status = HostStatus::Uploading;
	db.saveImageHost(jobs[0]);
	jobs[1].status = HostStatus::Failed;
	jobs[1].error = "boom";
	db.saveImageHost(jobs[1]);
	db.resetInterrupted();
	CHECK(db.imageHosts(a.id)[0].status == HostStatus::Pending);
	CHECK(db.gallery(g.id)->failedCount == 1);
	CHECK(db.retryFailed(g.id) == 1);

	db.setImageOrder(g.id, {b.id, a.id});
	CHECK(db.images(g.id).front().id == b.id);
	db.renameGallery(g.id, "Léto 2026");
	CHECK(db.gallery(g.id)->name == "Léto 2026");

	db.removeImage(a.id);
	CHECK(db.gallery(g.id)->coverImageId == b.id);
	CHECK(db.imageHosts(a.id).empty());

	db.saveGalleryHost({g.id, "imgbox", "https://imgbox.com/g/x", "edit", Json{{"token_id", "1"}}});
	CHECK(db.galleryHost(g.id, "imgbox")->created());
	CHECK_FALSE(db.galleryHost(g.id, "pixhost")->created());

	auto h = db.imageHosts(b.id).front();
	h.tooLarge = 2;
	h.variantSha = "v";
	h.variantPath = "/tmp/x.jpg";
	db.saveImageHost(h);
	CHECK(db.imageHosts(b.id).front().tooLarge == 2);
	CHECK(db.imageHosts(b.id).front().variantSha == "v");

	std::vector<ImageRow> batch(3);
	for (size_t i = 0; i < batch.size(); ++i)
	{
		batch[i].galleryId = g.id;
		batch[i].originalFilename = "batch" + std::to_string(i) + ".jpg";
		batch[i].sha256 = "s" + std::to_string(i);
	}
	db.insertImages(batch, {"pixhost", "imgbox"});
	CHECK(batch[0].position == 1);
	CHECK(batch[2].position == 3);
	CHECK(db.images(g.id).size() == 4);
	const auto queue = db.queueJobs();
	CHECK(queue.size() == 8);
	CHECK(std::all_of(queue.begin(), queue.end(), [&](const QueueJob &j) { return j.galleryId == g.id; }));
	auto failed = db.imageHosts(batch[1].id).front();
	failed.status = HostStatus::Failed;
	db.saveImageHost(failed);
	const StatusCounts counts = db.statusCounts(2);
	CHECK(counts.pending == 7);
	CHECK(counts.failed == 1);

	db.deleteGallery(g.id);
	CHECK(db.galleries().empty());
	CHECK(db.queueJobs().empty());
}

TEST_CASE("the scheduler reads due jobs per host, a page at a time")
{
	TempDir dir;
	Database db;
	REQUIRE(db.open(dir.file("due.sqlite"), nullptr));
	const auto g = db.createGallery("G", {"pixhost", "imgbox"});
	std::vector<ImageRow> rows(5);
	for (size_t i = 0; i < rows.size(); ++i)
	{
		rows[i].galleryId = g.id;
		rows[i].originalFilename = "f" + std::to_string(i) + ".jpg";
		rows[i].sha256 = "s" + std::to_string(i);
	}
	db.insertImages(rows, {"pixhost", "imgbox"});
	const int64_t now = nowMs();

	ImageHostRow later = db.imageHosts(rows[0].id).front();
	later.nextAttemptAt = now + 60'000;
	db.saveImageHost(later);
	ImageHostRow running = db.imageHosts(rows[1].id).front();
	running.status = HostStatus::Uploading;
	db.saveImageHost(running);

	const auto first = db.dueJobs("pixhost", now, 2, 0);
	REQUIRE(first.size() == 2);
	CHECK(first[0].row.imageId == rows[2].id);
	CHECK(first[1].row.imageId == rows[3].id);
	CHECK(first[0].galleryId == g.id);
	CHECK(first[0].image.originalFilename == "f2.jpg");
	const auto second = db.dueJobs("pixhost", now, 2, first.back().rowid);
	REQUIRE(second.size() == 1);
	CHECK(second[0].row.imageId == rows[4].id);
	CHECK(db.dueJobs("imgbox", now, 100, 0).size() == 5);
	CHECK(db.nextRetryAt("pixhost", now) == now + 60'000);
	CHECK(db.nextRetryAt("imgbox", now) == 0);
	CHECK(db.dueJobs("imgbox", now, 100, 0, {g.id}).empty());

	CHECK(db.failJobsOfOtherHosts({"pixhost"}, "gone") == 5);
	CHECK(db.dueJobs("imgbox", now, 100, 0).empty());
	CHECK(db.imageHosts(rows[0].id).back().error == "gone");
}

TEST_CASE("split-part storage for videos")
{
	TempDir dir;
	Database db;
	std::string err;
	REQUIRE(db.open(dir.file("video.sqlite"), &err));
	CHECK(Database::kSchemaVersion == 8);

	const auto g = db.createGallery("Videos", {});
	ImageRow video;
	video.galleryId = g.id;
	video.originalFilename = "clip.mp4";
	video.sha256 = "whole";
	video.mime = "video/mp4";
	db.insertImage(video, {});

	std::vector<MediaPart> parts;
	parts.push_back({newUuid(), video.id, 0, 0, 190 * 1024 * 1024, "part0"});
	parts.push_back({newUuid(), video.id, 1, 190 * 1024 * 1024, 1234, "part1"});
	db.insertMediaParts(parts);

	const auto stored = db.mediaParts(video.id);
	REQUIRE(stored.size() == 2);
	CHECK(stored[0].partIndex == 0);
	CHECK(stored[1].partIndex == 1);
	CHECK(stored[1].offsetBytes == 190 * 1024 * 1024);
	CHECK(stored[1].sizeBytes == 1234);
	CHECK(stored[0].sha256 == "part0");
	CHECK(db.mediaPart(parts[1].id)->sha256 == "part1");

	db.addPartHost(parts[0].id, "catbox");
	db.addPartHost(parts[1].id, "catbox");
	CHECK(db.openPartJobs().size() == 2);
	CHECK(db.partHosts(parts[0].id).size() == 1);

	PartHostRow host;
	host.partId = parts[0].id;
	host.hostId = "catbox";
	host.url = "https://files.catbox.moe/a.mp4";
	host.pageUrl = host.url;
	host.status = HostStatus::Ok;
	host.attempts = 1;
	db.savePartHost(host);
	const auto forImage = db.partHostsForImage(video.id);
	REQUIRE(forImage.size() == 2);
	CHECK(forImage[0].url == "https://files.catbox.moe/a.mp4");
	CHECK(forImage[0].status == HostStatus::Ok);
	CHECK(forImage[1].status == HostStatus::Pending);
	CHECK(db.openPartJobs().size() == 1);

	db.removeImage(video.id);
	CHECK(db.mediaParts(video.id).empty());
	CHECK(db.partHosts(parts[0].id).empty());
	CHECK(db.partHostsForImage(video.id).empty());
}

TEST_CASE("insert a split video without photo host copies")
{
	TempDir dir;
	Database db;
	REQUIRE(db.open(dir.file("insert-video.sqlite"), nullptr));
	const auto g = db.createGallery("Video", {});
	ImageRow video;
	video.galleryId = g.id;
	video.originalFilename = "clip.mp4";
	video.sha256 = "whole-video";
	video.mime = "video/mp4";
	video.width = 1920;
	video.height = 1080;
	video.sizeBytes = 42;
	video.stagedPath = dir.file("clip.mp4");

	std::vector<MediaPart> parts;
	parts.push_back({newUuid(), "", 0, 0, 30, "a"});
	parts.push_back({newUuid(), "", 1, 30, 12, "b"});
	db.insertVideo(video, parts);

	CHECK(video.position == 0);
	CHECK(!video.id.empty());
	const auto stored = db.mediaParts(video.id);
	REQUIRE(stored.size() == 2);
	CHECK(stored[0].imageId == video.id);
	CHECK(stored[1].offsetBytes == 30);
	CHECK(db.imageHosts(video.id).empty());
	CHECK(db.partHostsForImage(video.id).size() == 2);
	CHECK(db.openPartJobs().size() == 2);
	CHECK(db.queueJobs().empty());
	CHECK(db.image(video.id)->mime == "video/mp4");
}

TEST_CASE("schema v5 turns size refusals of images already on 2 hosts into skipped")
{
	TempDir dir;
	std::string imgId, smallId;
	{
		Database db;
		REQUIRE(db.open(dir.file("t.sqlite"), nullptr));
		const auto g = db.createGallery("G", {"pixhost", "imgbox", "imagebam"});
		ImageRow big;
		big.galleryId = g.id;
		big.originalFilename = "big.jpg";
		big.sha256 = "b1";
		ImageRow one;
		one.galleryId = g.id;
		one.originalFilename = "one.jpg";
		one.sha256 = "o1";
		db.insertImage(big, {"pixhost", "imgbox", "imagebam"});
		db.insertImage(one, {"pixhost", "imgbox", "imagebam"});
		imgId = big.id;
		smallId = one.id;
		for (auto h : db.imageHosts(big.id))
		{
			if (h.hostId == "imagebam")
			{
				h.status = HostStatus::Failed;
				h.tooLarge = 1;
				h.error = "Local copy for upload is missing";
			}
			else
			{
				h.status = HostStatus::Ok;
			}
			db.saveImageHost(h);
		}
		for (auto h : db.imageHosts(one.id))
		{
			if (h.hostId == "pixhost")
			{
				h.status = HostStatus::Ok;
			}
			else
			{
				h.status = HostStatus::Failed;
				h.tooLarge = 1;
			}
			db.saveImageHost(h);
		}
		REQUIRE(sqlite3_exec(db.handle(), "ALTER TABLE images DROP COLUMN enc_key; UPDATE schema_version SET v = 4", nullptr, nullptr, nullptr) == SQLITE_OK);
	}
	Database db;
	REQUIRE(db.open(dir.file("t.sqlite"), nullptr));
	for (const auto &h : db.imageHosts(imgId))
	{
		if (h.hostId == "imagebam")
		{
			CHECK(h.status == HostStatus::Skipped);
			CHECK(h.error.find("skipped") != std::string::npos);
		}
	}
	int failed = 0;
	for (const auto &h : db.imageHosts(smallId))
	{
		failed += h.status == HostStatus::Failed;
	}
	CHECK(failed == 2);
	CHECK(db.retryFailed("") == 2);
	for (const auto &h : db.imageHosts(imgId))
	{
		if (h.hostId == "imagebam")
		{
			CHECK(h.status == HostStatus::Skipped);
		}
	}
}

TEST_CASE("moving images between galleries keeps their copies and fixes covers")
{
	TempDir dir;
	Database db;
	REQUIRE(db.open(dir.file("move.sqlite"), nullptr));
	const auto a = db.createGallery("A", {"pixhost", "imgbox"});
	const auto b = db.createGallery("B", {"pixhost", "imgbox"});
	std::vector<std::string> ids;
	for (const char *n : {"1.jpg", "2.jpg", "3.jpg"})
	{
		ImageRow img;
		img.galleryId = a.id;
		img.originalFilename = n;
		img.sha256 = n;
		db.insertImage(img, {"pixhost", "imgbox"});
		ids.push_back(img.id);
	}
	REQUIRE(db.gallery(a.id)->coverImageId == ids[0]);
	CHECK(db.moveImages({ids[0], ids[1]}, b.id) == 2);
	CHECK(db.images(a.id).size() == 1);
	const auto moved = db.images(b.id);
	REQUIRE(moved.size() == 2);
	CHECK(moved[0].position < moved[1].position);
	CHECK(db.imageHosts(ids[0]).size() == 2);
	CHECK(db.gallery(a.id)->coverImageId == ids[2]);
	CHECK(db.gallery(b.id)->coverImageId == ids[0]);
	CHECK(db.moveImages({ids[0]}, b.id) == 0);
	CHECK(db.moveImages({ids[2]}, "missing") == 0);
}

TEST_CASE("images with the same content are found in every gallery")
{
	TempDir dir;
	Database db;
	REQUIRE(db.open(dir.file("sha.sqlite"), nullptr));
	const auto a = db.createGallery("A", {"pixhost", "imgbox"});
	const auto b = db.createGallery("B", {"pixhost", "imgbox"});
	for (const auto &[gallery, name] : std::vector<std::pair<std::string, std::string>>{{a.id, "x.jpg"}, {b.id, "copy of x.jpg"}, {b.id, "other.jpg"}})
	{
		ImageRow img;
		img.galleryId = gallery;
		img.originalFilename = name;
		img.sha256 = name == "other.jpg" ? "sha-other" : "sha-x";
		db.insertImage(img, {});
	}
	CHECK(db.imagesWithSha("sha-x").size() == 2);
	CHECK(db.imagesWithSha("sha-other").size() == 1);
	CHECK(db.imagesWithSha("none").empty());
}

TEST_CASE("renaming an image changes only its name in the app")
{
	TempDir dir;
	Database db;
	REQUIRE(db.open(dir.file("rename.sqlite"), nullptr));
	const auto g = db.createGallery("G", {"pixhost", "imgbox"});
	ImageRow img;
	img.galleryId = g.id;
	img.originalFilename = "IMG_0001.jpg";
	img.sha256 = "sha";
	img.mime = "image/jpeg";
	db.insertImage(img, {"pixhost", "imgbox"});
	const int64_t before = db.gallery(g.id)->updatedAt;
	db.renameImage(img.id, "Beach.jpg");
	const auto renamed = db.image(img.id);
	REQUIRE(renamed);
	CHECK(renamed->originalFilename == "Beach.jpg");
	CHECK(renamed->sha256 == "sha");
	CHECK(db.imageHosts(img.id).size() == 2);
	CHECK(db.gallery(g.id)->updatedAt >= before);
	db.renameImage("missing", "x.jpg");
}

TEST_CASE("gallery order: new galleries at the bottom")
{
	TempDir dir;
	Database db;
	REQUIRE(db.open(dir.file("t.sqlite"), nullptr));
	const auto a = db.createGallery("A", {"pixhost", "imgbox"});
	const auto b = db.createGallery("B", {"pixhost", "imgbox"});
	CHECK(db.galleries().back().id == b.id);
	db.setGalleryOrder({b.id, a.id});
	CHECK(db.galleries().front().id == b.id);
	const auto c = db.createGallery("C", {"pixhost", "imgbox"});
	CHECK(db.galleries().back().id == c.id);
}

TEST_CASE("export / import round trip")
{
	TempDir dir;
	Database a;
	REQUIRE(a.open(dir.file("a.sqlite"), nullptr));
	const auto g = a.createGallery("Trip", {"pixhost", "imgbox"});
	a.saveGalleryHost({g.id, "imgbox", "https://imgbox.com/g/x", "https://imgbox.com/upload/edit/1/SECRET", Json{{"token_secret", "SECRET"}}});
	ImageRow i1;
	i1.galleryId = g.id;
	i1.originalFilename = "1.jpg";
	i1.sha256 = "s1";
	ImageRow i2;
	i2.galleryId = g.id;
	i2.originalFilename = "2.jpg";
	i2.sha256 = "s2";
	a.insertImage(i1, {"pixhost", "imgbox"});
	a.insertImage(i2, {"pixhost", "imgbox"});
	for (auto h : a.imageHosts(i1.id))
	{
		h.status = HostStatus::Ok;
		h.imageUrl = "https://" + h.hostId + "/1.jpg";
		h.deleteUrl = "https://" + h.hostId + "/delete/SECRET";
		a.saveImageHost(h);
	}
	int count = 0;
	const Json withSecrets = a.exportData(true, &count);
	CHECK(count == 1);
	CHECK(withSecrets.dump().find("SECRET") != std::string::npos);
	CHECK(a.exportData(false).dump().find("SECRET") == std::string::npos);

	Database b;
	REQUIRE(b.open(dir.file("b.sqlite"), nullptr));
	ImportStats st;
	std::string err;
	REQUIRE(b.importData(withSecrets, &st, &err));
	CHECK(st.galleriesAdded == 1);
	CHECK(st.imagesAdded == 1);
	CHECK(st.linksAdded == 2);
	CHECK(b.galleries().front().name == "Trip");
	CHECK(b.galleryHost(g.id, "imgbox")->galleryUrl == "https://imgbox.com/g/x");
	CHECK(b.queueJobs().empty());

	REQUIRE(b.importData(withSecrets, &st, &err));
	CHECK(st.galleriesAdded == 0);
	CHECK(st.imagesAdded == 0);
	CHECK(st.linksAdded == 0);

	Json legacy = withSecrets;
	legacy["format"] = "bambox-export";
	CHECK(b.importData(legacy, &st, &err));
	CHECK_FALSE(b.importData(Json{{"format", "something-else"}}, &st, &err));
}

TEST_CASE("split-video export / import round trip")
{
	TempDir dir;
	Database a;
	REQUIRE(a.open(dir.file("video-a.sqlite"), nullptr));
	const auto g = a.createGallery("Video", {});
	ImageRow video;
	video.galleryId = g.id;
	video.originalFilename = "clip.mp4";
	video.sha256 = "whole-video-sha";
	video.mime = "video/mp4";
	video.width = 1920;
	video.height = 1080;
	video.sizeBytes = 10;
	video.stagedPath = dir.file("clip.mp4");

	std::vector<MediaPart> parts;
	MediaPart first;
	first.id = newUuid();
	first.partIndex = 0;
	first.offsetBytes = 0;
	first.sizeBytes = 6;
	first.sha256 = "part-0-sha";
	parts.push_back(first);
	MediaPart second;
	second.id = newUuid();
	second.partIndex = 1;
	second.offsetBytes = 6;
	second.sizeBytes = 4;
	second.sha256 = "part-1-sha";
	parts.push_back(second);
	a.insertVideo(video, parts);
	for (const MediaPart &part : parts)
	{
		PartHostRow h;
		h.partId = part.id;
		h.hostId = "catbox";
		h.url = "https://files.catbox.moe/" + std::to_string(part.partIndex) + ".part";
		h.pageUrl = h.url;
		h.status = HostStatus::Ok;
		h.attempts = 1;
		h.extra = Json{{"part", part.partIndex}};
		a.savePartHost(h);
	}

	int count = 0;
	const Json exported = a.exportData(true, &count);
	CHECK(exported["version"] == 2);
	CHECK(exported["schema"] == Database::kSchemaVersion);
	CHECK(count == 1);
	REQUIRE(exported["galleries"].is_array());
	const Json &im = exported["galleries"][0]["images"][0];
	CHECK(im["mime"] == "video/mp4");
	CHECK(im["size_bytes"] == 10);
	CHECK(im["hosts"].empty());
	REQUIRE(im["parts"].size() == 2);
	CHECK(im["parts"][0]["part_index"] == 0);
	CHECK(im["parts"][0]["offset_bytes"] == 0);
	CHECK(im["parts"][0]["size_bytes"] == 6);
	CHECK(im["parts"][0]["sha256"] == "part-0-sha");
	CHECK(im["parts"][0]["hosts"][0]["url"] == "https://files.catbox.moe/0.part");
	CHECK(im["parts"][1]["part_index"] == 1);
	CHECK(im["parts"][1]["offset_bytes"] == 6);
	CHECK(im["parts"][1]["hosts"][0]["host_id"] == "catbox");

	Database b;
	REQUIRE(b.open(dir.file("video-b.sqlite"), nullptr));
	ImportStats stats;
	std::string error;
	REQUIRE_MESSAGE(b.importData(exported, &stats, &error), error);
	CHECK(stats.imagesAdded == 1);
	CHECK(stats.linksAdded == 2);
	const auto restoredParts = b.mediaParts(video.id);
	REQUIRE(restoredParts.size() == 2);
	CHECK(restoredParts[0].imageId == video.id);
	CHECK(restoredParts[0].sizeBytes == 6);
	CHECK(restoredParts[1].offsetBytes == 6);
	CHECK(restoredParts[1].sha256 == "part-1-sha");
	const auto restoredLinks = b.partHostsForImage(video.id);
	REQUIRE(restoredLinks.size() == 2);
	CHECK(restoredLinks[0].url == "https://files.catbox.moe/0.part");
	CHECK(restoredLinks[1].url == "https://files.catbox.moe/1.part");
	CHECK(restoredLinks[0].extra["part"] == 0);

	REQUIRE(b.importData(exported, &stats, &error));
	CHECK(stats.imagesAdded == 0);
	CHECK(stats.linksAdded == 0);
}

TEST_CASE("schema v5 removes Catbox photo copies and keeps video parts")
{
	TempDir dir;
	const std::string path = dir.file("upgrade.sqlite");
	std::string photoId, videoId, partId, galleryId;
	{
		Database db;
		REQUIRE(db.open(path, nullptr));
		CHECK(db.upgradedFrom() == 0);
		const auto g = db.createGallery("Mixed", {"pixhost", "catbox"});
		galleryId = g.id;
		ImageRow photo;
		photo.galleryId = g.id;
		photo.originalFilename = "a.jpg";
		photo.sha256 = "photo-sha";
		photo.mime = "image/jpeg";
		db.insertImage(photo, {"pixhost", "catbox", "imgbox"});
		photoId = photo.id;
		for (ImageHostRow h : db.imageHosts(photo.id))
		{
			h.status = h.hostId == "imgbox" ? HostStatus::Failed : HostStatus::Ok;
			h.tooLarge = h.hostId == "imgbox" ? 1 : 0;
			h.imageUrl = "https://example.invalid/" + h.hostId;
			db.saveImageHost(h);
		}
		ImageRow video;
		video.galleryId = g.id;
		video.originalFilename = "clip.mp4";
		video.sha256 = "video-sha";
		video.mime = "video/mp4";
		db.insertVideo(video, {MediaPart{"", "", 0, 0, 4, "p0"}});
		videoId = video.id;
		partId = db.mediaParts(video.id).front().id;
		CHECK(db.ensureImageHost(video.id, "pixhost"));
		REQUIRE(sqlite3_exec(db.handle(), "ALTER TABLE images DROP COLUMN enc_key; UPDATE schema_version SET v = 4", nullptr, nullptr, nullptr) == SQLITE_OK);
	}

	Database db;
	std::string err;
	REQUIRE_MESSAGE(db.open(path, &err), err);
	CHECK(db.upgradedFrom() == 4);
	const auto hosts = db.imageHosts(photoId);
	REQUIRE(hosts.size() == 2);
	CHECK(std::none_of(hosts.begin(), hosts.end(), [](const ImageHostRow &h) { return h.hostId == "catbox"; }));
	const auto imgbox = std::find_if(hosts.begin(), hosts.end(), [](const ImageHostRow &h) { return h.hostId == "imgbox"; });
	REQUIRE(imgbox != hosts.end());
	CHECK(imgbox->status == HostStatus::Failed);
	CHECK(db.galleryHostIds(galleryId) == std::vector<std::string>{"pixhost"});
	CHECK(db.imageHosts(videoId).empty());
	const auto parts = db.partHosts(partId);
	REQUIRE(parts.size() == 1);
	CHECK(parts.front().hostId == "catbox");

	Database again;
	REQUIRE(again.open(path, nullptr));
	CHECK(again.upgradedFrom() == -1);
}

TEST_CASE("library transfer never carries Catbox photo links")
{
	TempDir dir;
	Database a;
	REQUIRE(a.open(dir.file("export.sqlite"), nullptr));
	const auto g = a.createGallery("G", {"pixhost", "imgbox"});
	ImageRow photo;
	photo.galleryId = g.id;
	photo.originalFilename = "a.jpg";
	photo.sha256 = "sha-a";
	photo.mime = "image/jpeg";
	a.insertImage(photo, {"pixhost"});
	for (const char *host : {"pixhost", "catbox"})
	{
		a.ensureImageHost(photo.id, host);
		ImageHostRow h;
		h.imageId = photo.id;
		h.hostId = host;
		h.status = HostStatus::Ok;
		h.imageUrl = std::string("https://example.invalid/") + host;
		a.saveImageHost(h);
	}
	const Json exported = a.exportData(false);
	const Json &links = exported["galleries"][0]["images"][0]["hosts"];
	REQUIRE(links.size() == 1);
	CHECK(links[0]["host_id"] == "pixhost");

	const Json old = {
		{"format", "cloud-gallery-export"},
		{"version", 2},
		{"galleries", Json::array({{
			{"id", "g1"}, {"name", "Old"}, {"created_at", 1}, {"updated_at", 1},
			{"hosts", Json::array({{{"host_id", "catbox"}}, {{"host_id", "imgbox"}, {"gallery_url", "https://imgbox.com/g/x"}}})},
			{"images", Json::array({
				{{"id", "both"}, {"original_filename", "b.jpg"}, {"sha256", "sha-b"}, {"mime", "image/jpeg"},
					{"hosts", Json::array({{{"host_id", "catbox"}, {"image_url", "https://files.catbox.moe/b.jpg"}}, {{"host_id", "imgbox"}, {"image_url", "https://images2.imgbox.com/b.jpg"}}})}},
				{{"id", "catbox-only"}, {"original_filename", "c.jpg"}, {"sha256", "sha-c"}, {"mime", "image/jpeg"},
					{"hosts", Json::array({{{"host_id", "catbox"}, {"image_url", "https://files.catbox.moe/c.jpg"}}})}},
				{{"id", "video"}, {"original_filename", "v.mp4"}, {"sha256", "sha-v"}, {"mime", "video/mp4"}, {"hosts", Json::array()},
					{"parts", Json::array({{{"id", "p0"}, {"part_index", 0}, {"offset_bytes", 0}, {"size_bytes", 4}, {"sha256", "p0-sha"},
						{"hosts", Json::array({{{"host_id", "catbox"}, {"url", "https://files.catbox.moe/p0.part"}}, {{"host_id", "pixhost"}, {"url", "https://example.invalid/p0"}}})}}})}},
			})},
		}})},
	};
	Database b;
	REQUIRE(b.open(dir.file("import.sqlite"), nullptr));
	ImportStats st;
	std::string err;
	REQUIRE_MESSAGE(b.importData(old, &st, &err), err);
	CHECK(st.imagesAdded == 2);
	CHECK_FALSE(b.image("catbox-only"));
	const auto hosts = b.imageHosts("both");
	REQUIRE(hosts.size() == 1);
	CHECK(hosts.front().hostId == "imgbox");
	CHECK(b.galleryHostIds("g1") == std::vector<std::string>{"imgbox"});
	const auto partLinks = b.partHosts("p0");
	REQUIRE(partLinks.size() == 1);
	CHECK(partLinks.front().hostId == "catbox");
	CHECK(partLinks.front().url == "https://files.catbox.moe/p0.part");
}

TEST_CASE("a failed import leaves the library unchanged and the database writable")
{
	TempDir dir;
	Database db;
	REQUIRE(db.open(dir.file("rollback.sqlite"), nullptr));
	const Json broken = {
		{"format", "cloud-gallery-export"},
		{"version", 2},
		{"galleries", Json::array({{
			{"id", "g1"}, {"name", "Broken"},
			{"images", Json::array({{{"id", "v"}, {"original_filename", "v.mp4"}, {"sha256", "s"}, {"mime", "video/mp4"},
				{"parts", Json::array({{{"id", "a"}, {"part_index", 0}, {"size_bytes", 1}, {"sha256", "x"}}, {{"id", "b"}, {"part_index", 0}, {"size_bytes", 1}, {"sha256", "y"}}})}}})},
		}})},
	};
	ImportStats st;
	std::string err;
	CHECK_FALSE(db.importData(broken, &st, &err));
	CHECK_FALSE(err.empty());
	CHECK(db.galleries().empty());
	CHECK_FALSE(db.image("v"));
	const auto g = db.createGallery("After", {"pixhost", "imgbox"});
	Database reopened;
	REQUIRE(reopened.open(dir.file("rollback.sqlite"), nullptr));
	REQUIRE(reopened.galleries().size() == 1);
	CHECK(reopened.galleries().front().id == g.id);
}

TEST_CASE("jpeg metadata stripping is lossless")
{
	const Bytes clean = encodeJpeg(gradient(32, 24), 90);
	const Bytes dirty = withExif(clean);
	CHECK(contains(dirty, "GPS-SECRET"));
	const Bytes stripped = stripJpegMetadata(dirty);
	CHECK_FALSE(contains(stripped, "GPS-SECRET"));
	CHECK(stripped == clean);
	CHECK(stripJpegMetadata(Bytes{'n', 'o'}).empty());
}

TEST_CASE("unique upload marker changes the bytes but not the picture")
{
	for (const Bytes &plain : {encodeJpeg(gradient(32, 24), 90), encodePng(gradient(32, 24))})
	{
		Bytes a, b;
		REQUIRE(addUniqueMarker(plain, a));
		REQUIRE(addUniqueMarker(plain, b));
		CHECK(a != plain);
		CHECK(a != b);
		CHECK(detectFormat(a) == detectFormat(plain));
		const Bitmap shown = decodeImage(a);
		const Bitmap expected = decodeImage(plain);
		REQUIRE(shown.valid());
		CHECK(shown.w == expected.w);
		CHECK(shown.h == expected.h);
		CHECK(shown.rgba == expected.rgba);
		CHECK(stripUniqueMarker(a));
		CHECK(a == plain);
		CHECK_FALSE(stripUniqueMarker(a));
	}
	Bytes out;
	CHECK_FALSE(addUniqueMarker(Bytes{'G', 'I', 'F', '8', '9', 'a'}, out));
}

TEST_CASE("prepare strips metadata and hashes")
{
	TempDir dir;
	const Bytes jpeg = withExif(encodeJpeg(gradient(40, 30), 90));
	REQUIRE(writeFileAtomic(dir.file("photo.jpg"), jpeg));
	const auto p = prepareImage(dir.file("photo.jpg"), "", dir.file("staging"), "id1", {});
	REQUIRE_MESSAGE(p.ok, p.error);
	CHECK(p.width == 40);
	CHECK(p.height == 30);
	CHECK(p.mime == "image/jpeg");
	CHECK_FALSE(p.converted);
	const auto staged = readFile(p.stagedPath);
	REQUIRE(staged);
	CHECK_FALSE(contains(*staged, "GPS-SECRET"));
	CHECK(sha256Hex(*staged) == p.sha256);
}

TEST_CASE("prepare converts and shrinks")
{
	TempDir dir;
	const Bytes png = encodePng(gradient(1200, 900, true));
	REQUIRE(writeFileAtomic(dir.file("big.png"), png));
	ImportOptions opts;
	opts.maxBytes = 200'000;
	const auto p = prepareImage(dir.file("big.png"), "", dir.file("staging"), "id2", opts);
	REQUIRE_MESSAGE(p.ok, p.error);
	CHECK(p.converted);
	CHECK(p.sizeBytes <= opts.maxBytes);
	CHECK_FALSE(prepareImage(dir.file("missing.jpg"), "", dir.path, "x", {}).ok);
}

TEST_CASE("compressToFit is minimal")
{
	TempDir dir;
	REQUIRE(writeFileAtomic(dir.file("big.jpg"), encodeJpeg(gradient(1600, 1200, true), 98)));
	const int64_t srcSize = fileSize(dir.file("big.jpg"));
	const int64_t target = srcSize * 6 / 10;
	const auto r = compressToFit(dir.file("big.jpg"), target, dir.file("out.jpg"));
	REQUIRE_MESSAGE(r.ok, r.error);
	CHECK(r.sizeBytes <= target);
	CHECK(r.width == 1600);
	const auto tiny = compressToFit(dir.file("big.jpg"), 40'000, dir.file("tiny.jpg"));
	REQUIRE_MESSAGE(tiny.ok, tiny.error);
	CHECK(tiny.sizeBytes <= 40'000);
	CHECK(tiny.width < 1600);
}

TEST_CASE("exif orientation")
{
	Bytes jpeg = encodeJpeg(gradient(20, 10), 90);
	const uint8_t tiff[] = {'M', 'M', 0, 42, 0, 0, 0, 8, 0, 1, 0x01, 0x12, 0, 3, 0, 0, 0, 1, 0, 6, 0, 0, 0, 0, 0, 0, 0, 0};
	std::string payload("Exif\0\0", 6);
	payload.append(reinterpret_cast<const char *>(tiff), sizeof tiff);
	Bytes seg = {0xFF, 0xE1, uint8_t((payload.size() + 2) >> 8), uint8_t((payload.size() + 2) & 0xFF)};
	seg.insert(seg.end(), payload.begin(), payload.end());
	jpeg.insert(jpeg.begin() + 2, seg.begin(), seg.end());
	CHECK(jpegOrientation(jpeg) == 6);
	int w = 0, h = 0;
	REQUIRE(probeSize(jpeg, w, h));
	CHECK(w == 10);
	CHECK(h == 20);
	const Bitmap bmp = decodeImage(jpeg);
	CHECK(bmp.w == 10);
	CHECK(bmp.h == 20);
}

TEST_CASE("failed upload log is separate and includes the reason")
{
	TempDir dir;
	cg::log::init(dir.path);
	cg::log::fail("upload", "photo.jpg → Pixhost: rejected – type not accepted");
	const auto bytes = readFile(cg::log::failedLogPath());
	REQUIRE(bytes);
	const std::string text(bytes->begin(), bytes->end());
	CHECK(text.find("photo.jpg → Pixhost") != std::string::npos);
	CHECK(text.find("type not accepted") != std::string::npos);
	CHECK(cg::log::failedLogPath().find("failed-uploads.log") != std::string::npos);
}

TEST_CASE("cache limit defaults to 20 GB and accepts up to 200 GB")
{
	TempDir dir;
	const std::string path = dir.file("settings.json");
	const Json tooLarge = {{"cacheLimitMb", Settings::kCacheMaxMb + 1}};
	const std::string serialized = tooLarge.dump();
	REQUIRE(writeFileAtomic(path, serialized.data(), serialized.size()));
	Settings s;
	s.load(path, {});
	CHECK(s.cacheLimitMb == Settings::kCacheMaxMb);
	CHECK(Settings::kCacheMaxMb == 200 * 1024);
	CHECK(Settings().cacheLimitMb == 20 * 1024);
	CHECK(Settings().viewMode == "list");
	CHECK(Settings().textScale == 120);
	CHECK(Settings().thumbSize == 120);
	CHECK(Settings().uploadsPerHost == 2);
	CHECK(Settings().uploadPauseSec == 1);
	CHECK(Settings::kCacheMinMb == 100);
}

TEST_CASE("settings drop Catbox from the photo hosts and from the saved file")
{
	TempDir dir;
	const std::string path = dir.file("settings.json");
	const Json old = {{"hostOrder", {"catbox", "imgbox", "pixhost", "imagebam"}}, {"enabledHosts", {"catbox", "imgbox"}}};
	const std::string serialized = old.dump();
	REQUIRE(writeFileAtomic(path, serialized.data(), serialized.size()));
	const std::vector<std::string> photoHosts = {"pixhost", "imgbox", "imagebam"};
	Settings s;
	s.load(path, photoHosts);
	CHECK(s.hostOrder == std::vector<std::string>{"imgbox", "pixhost", "imagebam"});
	CHECK(s.enabledHosts == std::vector<std::string>{"pixhost", "imgbox"});
	const auto saved = readFile(path);
	REQUIRE(saved);
	const Json savedJson = Json::parse(saved->begin(), saved->end());
	CHECK(savedJson["hostOrder"].dump().find("catbox") == std::string::npos);
	CHECK(savedJson["enabledHosts"].dump().find("catbox") == std::string::npos);
	CHECK(s.enabledVideoHosts == std::vector<std::string>{"catbox"});
	CHECK_FALSE(s.setVideoHostEnabled("catbox", false));
	CHECK(s.enabledVideoHosts == std::vector<std::string>{"catbox"});
	CHECK_FALSE(s.videoCache);
	s.videoCache = true;
	REQUIRE(s.save());
	Settings reloaded;
	reloaded.load(path, photoHosts);
	CHECK(reloaded.videoCache);
	CHECK_FALSE(s.setHostEnabled("imgbox", false));
	CHECK(s.setHostEnabled("imagebam", true));
	CHECK(s.setHostEnabled("imgbox", false));
	CHECK_FALSE(s.setHostEnabled("pixhost", false));
}

TEST_CASE("file helpers take UTF-8 paths")
{
	TempDir dir;
	const std::string folder = dir.file("Lukáš – fotky");
	REQUIRE(makeDirs(folder));
	const std::string file = joinPath(folder, "léto.jpg");
	REQUIRE(writeFileAtomic(file, Bytes{1, 2, 3}));
	CHECK(fileExists(file));
	CHECK(fileSize(file) == 3);
	CHECK(copyFile(file, joinPath(folder, "kopie.jpg")));
	CHECK(pathToUtf8(u8path(file)) == file);
	std::FILE *f = openFile(file, "rb");
	REQUIRE(f);
	std::fclose(f);
	CHECK(removeFile(file));
	CHECK_FALSE(fileExists(file));
}

TEST_CASE("utilities")
{
	CHECK(naturalCompare("img2.jpg", "img10.jpg") < 0);
	CHECK(urlHost("https://Images4.imgbox.com/a/b.png") == "images4.imgbox.com");
	CHECK(urlPath("https://imgbox.com/upload/process?x=1") == "/upload/process");
	CHECK(htmlUnescape("a &amp; b &#39;c&#39; &lt;") == "a & b 'c' <");
	CHECK(sha256Hex(std::string("abc")) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
	CHECK(newUuid().size() == 36);
}

TEST_CASE("links in pasted text")
{
	CHECK(isLink("HTTPS://example.com/a.jpg"));
	CHECK_FALSE(isLink("/home/me/a.jpg"));
	CHECK(findLinks("https://a.com/1.jpg https://b.com/2.png").size() == 2);
	const auto glued = findLinks("https://a.com/1.jpghttps://b.com/2.mp4");
	REQUIRE(glued.size() == 2);
	CHECK(glued[0] == "https://a.com/1.jpg");
	CHECK(glued[1] == "https://b.com/2.mp4");
	CHECK(findLinks("see <a href=\"http://x.org/p.gif\">here</a>") == std::vector<std::string>{"http://x.org/p.gif"});
	CHECK(findLinks("https://a.com/1.jpg\nhttps://a.com/1.jpg").size() == 1);
	CHECK(findLinks("no links, just https:// alone").empty());
	CHECK(findLinks("(see https://a.com/x.jpg).") == std::vector<std::string>{"https://a.com/x.jpg"});
	CHECK(findLinks("https://en.wikipedia.org/wiki/Foo_(bar), ok") == std::vector<std::string>{"https://en.wikipedia.org/wiki/Foo_(bar)"});
	CHECK(findLinks("<a href=\"https://x.org/p?a=1&amp;b=2\">") == std::vector<std::string>{"https://x.org/p?a=1&b=2"});
}

TEST_CASE("encrypted photos are noise that only their key opens")
{
	const std::string key = newPhotoKey(), other = newPhotoKey();
	REQUIRE(key.size() == 64);
	CHECK(key != other);
	for (const size_t size : {size_t(1), size_t(2), size_t(3), size_t(12'251), size_t(12'252), size_t(12'253), size_t(65'535), size_t(1'000'003)})
	{
		Bytes original(size);
		for (size_t i = 0; i < size; ++i)
		{
			original[i] = uint8_t(i * 31 + i / 256);
		}
		Bytes picture, again, plain;
		REQUIRE(encryptPhoto(original, key, picture));
		REQUIRE(encryptPhoto(original, key, again));
		CHECK(picture != again);
		CHECK(detectFormat(picture) == ImageFormat::Png);
		CHECK(picture.size() < size + 16 * 1024);
		REQUIRE(decryptPhoto(picture, key, plain));
		CHECK(plain == original);
		CHECK_FALSE(decryptPhoto(picture, other, plain));
		CHECK_FALSE(decryptPhoto(picture, "", plain));
		CHECK(decryptPhoto(encodePng(decodeImage(picture)), key, plain));
		CHECK(plain == original);
		CHECK_FALSE(decryptPhoto(encodeJpeg(decodeImage(picture), 95), key, plain));
	}
	Bytes out;
	CHECK_FALSE(encryptPhoto({1, 2, 3}, "", out));
	CHECK_FALSE(encryptPhoto({1, 2, 3}, std::string(64, 'x'), out));
}

TEST_CASE("an encrypted host copy restores the exact original")
{
	TempDir dir;
	const Bytes original = encodeJpeg(gradient(200, 100), 90);
	const std::string key = newPhotoKey(), sha = sha256Hex(original);
	Bytes picture;
	REQUIRE(encryptPhoto(original, key, picture));
	for (const bool intact : {true, false})
	{
		FileServer server(intact ? picture : encodeJpeg(decodeImage(picture), 90), 3);
		ImageLoader loader(dir.file(intact ? "cache1" : "cache2"), 64 * 1024 * 1024);
		ImageSource src;
		src.sha256 = sha;
		src.width = 200;
		src.height = 100;
		src.encKey = key;
		src.urls.push_back({"imgbox", server.url(), sha});
		loader.setSource("img", src);
		std::string error;
		CHECK(loader.ensureCached("img", &error) == intact);
		CHECK((readFile(loader.fullPath(sha)) == original) == intact);
		CHECK(loader.verifyCopies("img").size() == (intact ? 0 : 1));
		CHECK(loader.checkEncrypted(server.url(), key, sha) == std::optional<bool>(intact));
	}
}

TEST_CASE("photo keys are stored, exported and imported")
{
	TempDir dir;
	Database a, b;
	REQUIRE(a.open(dir.file("a.sqlite"), nullptr));
	REQUIRE(b.open(dir.file("b.sqlite"), nullptr));
	const auto g = a.createGallery("Keys", {});
	ImageRow img;
	img.galleryId = g.id;
	img.originalFilename = "a.jpg";
	img.sha256 = "sha";
	img.mime = "image/jpeg";
	img.encKey = newPhotoKey();
	a.insertImage(img, {"pixhost"});
	CHECK(a.image(img.id)->encKey == img.encKey);
	const auto due = a.dueJobs("pixhost", nowMs(), 10);
	REQUIRE(due.size() == 1);
	CHECK(due.front().image.encKey == img.encKey);
	CHECK(due.front().rowid > 0);
	CHECK(a.queueJobs().front().image.encKey == img.encKey);
	ImageHostRow h = a.imageHosts(img.id).front();
	h.status = HostStatus::Ok;
	h.imageUrl = "https://example.invalid/a.png";
	a.saveImageHost(h);
	const Json exported = a.exportData(false);
	CHECK(exported["version"] == Database::kExportVersion);
	REQUIRE(b.importData(exported, nullptr, nullptr));
	CHECK(b.image(img.id)->encKey == img.encKey);
}

TEST_CASE("a v7 library opens with its photos unencrypted")
{
	TempDir dir;
	std::string id;
	{
		Database db;
		REQUIRE(db.open(dir.file("old.sqlite"), nullptr));
		const auto g = db.createGallery("Old", {});
		ImageRow img;
		img.galleryId = g.id;
		img.originalFilename = "old.jpg";
		img.sha256 = "sha";
		db.insertImage(img, {"pixhost"});
		id = img.id;
		REQUIRE(sqlite3_exec(db.handle(), "ALTER TABLE images DROP COLUMN enc_key; UPDATE schema_version SET v = 7", nullptr, nullptr, nullptr) == SQLITE_OK);
	}
	Database db;
	REQUIRE(db.open(dir.file("old.sqlite"), nullptr));
	REQUIRE(db.image(id));
	CHECK(db.image(id)->originalFilename == "old.jpg");
	CHECK(db.image(id)->encKey.empty());
	CHECK_FALSE(Settings().encryptPhotos);
}

TEST_CASE("a copy on an unreachable host is neither gone nor confirmed")
{
	TempDir dir;
	ImageLoader loader(dir.file("cache"), 64 * 1024 * 1024);
	ImageSource src;
	src.sha256 = "sha";
	src.urls.push_back({"imgbox", "http://127.0.0.1:1/a.png", src.sha256});
	loader.setSource("img", src);
	int unknown = 0;
	CHECK(loader.verifyCopies("img", &unknown).empty());
	CHECK(unknown == 1);
}

TEST_CASE("disk claims keep a reserve and count files written at the same time")
{
	CHECK(diskReserve(500'000'000'000) == 5'000'000'000);
	CHECK(diskReserve(20'000'000'000) == 1'000'000'000);
	CHECK(usableSpace(".").has_value());
	CHECK_FALSE(usableSpace("/no/such/folder").has_value());
	const std::string path = pathToUtf8(std::filesystem::temp_directory_path() / ("cg-claim-" + newUuid()));
	{
		const DiskClaim first(path, 60, 100);
		CHECK(first.ok());
		CHECK_FALSE(DiskClaim(path + "2", 41, 100).ok());
		CHECK(DiskClaim(path + "2", 40, 100).ok());
		const Bytes written(50, 1);
		REQUIRE(writeFileAtomic(path, written));
		CHECK(DiskClaim(path + "2", 40, 50).ok());
		CHECK_FALSE(DiskClaim(path + "2", 41, 50).ok());
	}
	CHECK(DiskClaim(path + "2", 100, 100).ok());
	CHECK_FALSE(DiskClaim(path + "2", 0, -1).ok());
	CHECK(DiskClaim(path + "2", 100, std::nullopt).ok());
	std::filesystem::remove(u8path(path));
}
