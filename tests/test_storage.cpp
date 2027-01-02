#include "app/Settings.h"
#include "core/Tasks.h"
#include "core/Util.h"
#include "hosts/Providers.h"
#include "media/Cipher.h"
#include "media/Image.h"
#include "media/Video.h"
#include "sync/HostHealth.h"
#include "sync/ImageLoader.h"
#include "sync/RemoteVideo.h"
#include "sync/SyncService.h"
#include "sync/UploadQueue.h"
#include "sync/VideoCheck.h"
#include "sync/VideoParts.h"
#include <doctest.h>
#include <SDL3/SDL.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace cg;

namespace
{
	constexpr int64_t kTestPiece = 2 * kSealBlock;

	struct Folder
	{
		std::string path = (std::filesystem::temp_directory_path() / ("cg-b2-" + newUuid())).string();
		Folder() { makeDirs(path); }
		~Folder()
		{
			std::error_code ec;
			std::filesystem::remove_all(path, ec);
		}
		std::string file(const std::string &n) const { return joinPath(path, n); }
	};

	// the parts of the B2 Native API v4 the app uses
	class FakeB2
	{
		public:
			struct File
			{
				std::string name, type;
				Bytes data;
			};
			std::map<std::string, File> files;
			std::map<std::string, std::map<int, Bytes>> open;
			std::map<std::string, Bytes> raw; // plain downloads, stands in for Catbox
			std::map<std::string, Bytes> zone; // Bunny files
			std::atomic<bool> ignoreRanges{false};
			std::atomic<int> failUploads{0}, authorizations{0}, cancelled{0};
			std::atomic<bool> capReached{false}, offline{false};
			int buckets = 1;
			std::string token = "token-1";
			std::mutex mutex;

			FakeB2()
			{
				m_fd = socket(AF_INET, SOCK_STREAM, 0);
				sockaddr_in addr{};
				addr.sin_family = AF_INET;
				addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
				bind(m_fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr);
				socklen_t len = sizeof addr;
				getsockname(m_fd, reinterpret_cast<sockaddr *>(&addr), &len);
				m_port = ntohs(addr.sin_port);
				listen(m_fd, 16);
				m_thread = std::thread([this]
				{
					for (;;)
					{
						const int c = accept(m_fd, nullptr, nullptr);
						if (c < 0)
						{
							return;
						}
						m_clients.emplace_back([this, c]
						{
							serve(c);
							close(c);
						});
					}
				});
			}
			~FakeB2()
			{
				shutdown(m_fd, SHUT_RDWR);
				close(m_fd);
				m_thread.join();
				for (std::thread &t : m_clients)
				{
					t.join();
				}
			}
			std::string url() const { return "http://127.0.0.1:" + std::to_string(m_port); }
			std::unique_ptr<BackblazeProvider> provider() const
			{
				auto p = std::make_unique<BackblazeProvider>(url(), kTestPiece, 1);
				p->setKey("key-id", "secret");
				return p;
			}

		private:
			struct Reply
			{
				int status = 200;
				std::string body, headers;
			};
			static Reply error(int status, const std::string &code) { return {status, Json{{"status", status}, {"code", code}, {"message", "test"}}.dump()}; }

			void serve(int c)
			{
				std::string in;
				char buf[65536];
				size_t head = std::string::npos;
				while ((head = in.find("\r\n\r\n")) == std::string::npos)
				{
					const ssize_t n = recv(c, buf, sizeof buf, 0);
					if (n <= 0)
					{
						return;
					}
					in.append(buf, size_t(n));
				}
				std::map<std::string, std::string> h;
				const auto lines = split(in.substr(0, head), '\n');
				for (size_t i = 1; i < lines.size(); ++i)
				{
					const size_t colon = lines[i].find(':');
					h[toLower(lines[i].substr(0, colon))] = trim(lines[i].substr(colon + 1));
				}
				std::string body = in.substr(head + 4);
				const size_t length = h.count("content-length") ? size_t(std::stoll(h["content-length"])) : 0;
				if (h.count("expect"))
				{
					const std::string go = "HTTP/1.1 100 Continue\r\n\r\n";
					(void)send(c, go.data(), go.size(), MSG_NOSIGNAL);
				}
				while (body.size() < length)
				{
					const ssize_t n = recv(c, buf, sizeof buf, 0);
					if (n <= 0)
					{
						return;
					}
					body.append(buf, size_t(n));
				}
				if (offline)
				{
					return;
				}
				const std::string target = split(lines[0], ' ')[1];
				Reply r;
				{
					std::lock_guard l(mutex);
					const std::string method = split(lines[0], ' ')[0];
					r = startsWith(target, "/my-zone/") ? bunny(method, target.substr(9), h, body) : answer(target, h, body);
				}
				const std::string out = "HTTP/1.1 " + std::to_string(r.status) + " X\r\nContent-Length: " + std::to_string(r.body.size()) + "\r\n" + r.headers + "Connection: close\r\n\r\n" + r.body;
				for (size_t at = 0; at < out.size();)
				{
					const ssize_t n = send(c, out.data() + at, out.size() - at, MSG_NOSIGNAL);
					if (n <= 0)
					{
						return;
					}
					at += size_t(n);
				}
			}

			Reply bunny(const std::string &method, const std::string &path, std::map<std::string, std::string> &h, const std::string &body)
			{
				if (h["accesskey"] != "password")
				{
					return {401, R"({"HttpCode":401,"Message":"Unauthorized"})"};
				}
				if (method == "PUT")
				{
					if (failUploads > 0)
					{
						--failUploads;
						return {400, R"({"HttpCode":400,"Message":"Unable to process request"})"};
					}
					zone[path] = Bytes(body.begin(), body.end());
					return {201, R"({"HttpCode":201,"Message":"File uploaded."})"};
				}
				if (!zone.count(path))
				{
					return {404, R"({"HttpCode":404,"Message":"Object Not Found"})"};
				}
				if (method == "DELETE")
				{
					zone.erase(path);
					return {200, "{}"};
				}
				return ranged(zone[path], ignoreRanges ? std::string() : h["range"]);
			}

			Json info(const std::string &id) const
			{
				const File &f = files.at(id);
				return {{"fileId", id}, {"fileName", f.name}, {"contentLength", f.data.size()}, {"contentType", f.type}};
			}

			Reply ranged(const Bytes &data, const std::string &range)
			{
				if (startsWith(range, "bytes="))
				{
					const auto parts = split(range.substr(6), '-');
					const size_t first = size_t(std::stoll(parts[0])), last = std::min(data.size() - 1, size_t(std::stoll(parts[1])));
					if (first > 0 || last + 1 < data.size())
					{
						return {206, std::string(data.begin() + std::ptrdiff_t(first), data.begin() + std::ptrdiff_t(last) + 1), "Content-Range: bytes " + std::to_string(first) + "-" + std::to_string(last) + "/" + std::to_string(data.size()) + "\r\n"};
					}
				}
				return {200, std::string(data.begin(), data.end())};
			}

			Reply answer(const std::string &target, std::map<std::string, std::string> &h, const std::string &body)
			{
				const std::string path = target.substr(0, target.find('?'));
				const std::string query = target.find('?') == std::string::npos ? "" : target.substr(target.find('=') + 1);
				if (startsWith(path, "/raw/"))
				{
					const auto it = raw.find(path.substr(5));
					return it == raw.end() ? Reply{404, ""} : ranged(it->second, h["range"]);
				}
				const std::string call = path.substr(std::string("/b2api/v4/").size());
				if (call == "b2_authorize_account")
				{
					++authorizations;
					if (h["authorization"] != "Basic a2V5LWlkOnNlY3JldA==")
					{
						return error(401, "unauthorized");
					}
					Json list = Json::array();
					for (int i = 0; i < buckets; ++i)
					{
						list.push_back({{"id", "bucket"}, {"name", "photos"}});
					}
					return {200, Json{{"accountId", "acc"}, {"authorizationToken", token}, {"apiInfo", {{"storageApi", {{"apiUrl", url()}, {"downloadUrl", url()},
						{"allowed", {{"buckets", list}, {"capabilities", {"readFiles", "writeFiles", "deleteFiles"}}, {"namePrefix", nullptr}}}}}}}}.dump()};
				}
				if (startsWith(call, "upload/"))
				{
					if (h["authorization"] != "upload-token")
					{
						return error(401, "bad_auth_token");
					}
					if (failUploads > 0)
					{
						--failUploads;
						return error(503, "service_unavailable");
					}
					if (h["x-bz-content-sha1"].size() != 40)
					{
						return error(400, "bad_request");
					}
					const Bytes data(body.begin(), body.end());
					const std::string where = call.substr(7);
					if (where == "file")
					{
						const std::string id = "file-" + std::to_string(++m_next);
						files[id] = {h["x-bz-file-name"], h["content-type"], data};
						return {200, info(id).dump()};
					}
					open[where][std::stoi(h["x-bz-part-number"])] = data;
					return {200, Json{{"fileId", where}}.dump()};
				}
				if (h["authorization"] != token)
				{
					return error(401, "expired_auth_token");
				}
				if (call == "b2_download_file_by_id" || call == "b2_get_file_info")
				{
					if (!files.count(query))
					{
						return error(404, "not_found");
					}
					return call == "b2_get_file_info" ? Reply{200, info(query).dump()} : ranged(files[query].data, h["range"]);
				}
				const Json q = Json::parse(body, nullptr, false);
				if (call == "b2_get_upload_url")
				{
					return capReached ? error(403, "storage_cap_exceeded") : Reply{200, Json{{"uploadUrl", url() + "/b2api/v4/upload/file"}, {"authorizationToken", "upload-token"}}.dump()};
				}
				const std::string id = q.value("fileId", "");
				if (call == "b2_start_large_file")
				{
					const std::string large = "large-" + std::to_string(++m_next);
					open[large];
					m_names[large] = {q["fileName"], q["contentType"], {}};
					return {200, Json{{"fileId", large}}.dump()};
				}
				if (call == "b2_get_upload_part_url")
				{
					return {200, Json{{"uploadUrl", url() + "/b2api/v4/upload/" + id}, {"authorizationToken", "upload-token"}}.dump()};
				}
				if (call == "b2_cancel_large_file")
				{
					++cancelled;
					return open.erase(id) ? Reply{200, "{}"} : error(400, "bad_request");
				}
				if (call == "b2_finish_large_file")
				{
					File f = m_names[id];
					int expected = 1;
					for (const auto &[n, data] : open[id])
					{
						if (n != expected++)
						{
							return error(400, "bad_request");
						}
						f.data.insert(f.data.end(), data.begin(), data.end());
					}
					if (q["partSha1Array"].size() != open[id].size())
					{
						return error(400, "bad_request");
					}
					open.erase(id);
					files[id] = f;
					return {200, info(id).dump()};
				}
				if (call == "b2_delete_file_version")
				{
					return files.erase(id) ? Reply{200, "{}"} : error(400, "file_not_present");
				}
				return error(400, "unknown_call");
			}

			int m_fd = -1, m_port = 0, m_next = 0;
			std::map<std::string, File> m_names;
			std::thread m_thread;
			std::vector<std::thread> m_clients;
	};

	class LocalCatbox final : public HostProvider
	{
		public:
			explicit LocalCatbox(FakeB2 &server): m_server(server) {}
			std::string id() const override { return kVideoHostId; }
			std::string displayName() const override { return "Catbox"; }
			bool supportsGalleries() const override { return false; }
			int64_t maxFileSize() const override { return kVideoPartSize; }
			std::vector<std::string> acceptedExtensions() const override { return {"part"}; }
			bool storesPhotos() const override { return false; }
			RemoteGallery createGallery(const std::string &) override { return {}; }
			UploadedImage upload(const std::string &path, const RemoteGallery *, ProgressFn) override
			{
				std::lock_guard l(m_server.mutex);
				const std::string name = newUuid();
				m_server.raw[name] = readFile(path).value_or(Bytes{});
				UploadedImage up;
				up.imageUrl = m_server.url() + "/raw/" + name;
				return up;
			}

		private:
			FakeB2 &m_server;
	};

	Bytes pattern(int64_t size)
	{
		Bytes b(static_cast<size_t>(size));
		uint32_t x = 12345;
		for (uint8_t &v : b)
		{
			x = x * 1664525 + 1013904223;
			v = uint8_t(x >> 24);
		}
		return b;
	}

	BackblazeProvider::Reader from(const Bytes &data)
	{
		return [&data](int64_t at, int64_t n) { return Bytes(data.begin() + at, data.begin() + at + n); };
	}

	struct Library
	{
		FakeB2 server;
		Folder dir;
		Database db;
		ProviderRegistry registry;
		std::unique_ptr<ImageLoader> loader;
		std::unique_ptr<UploadQueue> queue;
		GalleryRow gallery;
		std::vector<std::string> complete;

		Library()
		{
			REQUIRE(db.open(dir.file("test.sqlite"), nullptr));
			gallery = db.createGallery("B2", {});
			registry.replaceProvider(server.provider());
			auto bunny = std::make_unique<BunnyProvider>(server.url());
			bunny->setKey("my-zone", "local", "password");
			registry.replaceProvider(std::move(bunny));
			registry.replaceProvider(std::make_unique<LocalCatbox>(server));
			loader = std::make_unique<ImageLoader>(dir.file("cache"), 64 * 1024 * 1024);
			loader->setStorages(&registry);
			queue = std::make_unique<UploadQueue>(db, registry);
			queue->workDir = dir.file("work");
			queue->cachedOriginal = [this](const std::string &sha) { return loader->fullPath(sha); };
			queue->onImageComplete = [this](const ImageRow &img) { complete.push_back(img.id); };
			queue->setEncryptStorages(true);
			queue->start();
		}

		ImageRow addVideo(const Bytes &bytes, const std::vector<std::string> &hosts, int64_t partSize)
		{
			ImageRow v;
			v.galleryId = gallery.id;
			v.originalFilename = "clip.mp4";
			v.mime = "video/mp4";
			v.sha256 = sha256Hex(bytes);
			v.sizeBytes = int64_t(bytes.size());
			v.stagedPath = dir.file("staged-" + newUuid() + ".mp4");
			REQUIRE(writeFileAtomic(v.stagedPath, bytes));
			db.insertVideo(v, splitFileParts("", v.stagedPath, partSize), hosts);
			return v;
		}

		void forgetLocal(const ImageRow &v)
		{
			removeFile(v.stagedPath);
			db.clearStaged(v.id);
		}

		ImageHostRow b2Row(const std::string &id)
		{
			for (const ImageHostRow &h : db.imageHosts(id))
			{
				if (h.hostId == kB2HostId)
				{
					return h;
				}
			}
			return {};
		}

		bool wait(const std::function<bool()> &done)
		{
			for (int i = 0; i < 1500; ++i)
			{
				MainQueue::drain();
				queue->tick();
				if (done())
				{
					return true;
				}
				SDL_Delay(5);
			}
			return false;
		}
	};
}

TEST_CASE("sealed blocks open only at their place and unchanged")
{
	const std::string key = newPhotoKey();
	const Bytes plain = pattern(kSealBlock * 2 + 100);
	const int64_t size = int64_t(plain.size());
	Bytes sealed, back;
	REQUIRE(sealBlocks(plain, key, 0, size, sealed));
	CHECK(int64_t(sealed.size()) == sealedSize(size));
	REQUIRE(openBlocks(sealed, key, 0, size, back));
	CHECK(back == plain);
	const Bytes second(sealed.begin() + kSealBlock + kSealTag, sealed.begin() + 2 * (kSealBlock + kSealTag));
	CHECK(openBlocks(second, key, 1, size, back));
	CHECK_FALSE(openBlocks(second, key, 0, size, back));
	CHECK_FALSE(openBlocks(second, key, 1, size + 1, back));
	CHECK_FALSE(openBlocks(sealed, newPhotoKey(), 0, size, back));
	sealed[10] ^= 1;
	CHECK_FALSE(openBlocks(sealed, key, 0, size, back));
}

TEST_CASE("backblaze stores, reads, checks and deletes small and large files")
{
	FakeB2 server;
	Folder dir;
	const auto b2 = server.provider();
	CHECK(b2->check() == "photos");
	for (const int64_t size : {int64_t(1), int64_t(1000), kSealBlock, kTestPiece, kTestPiece + 1, kTestPiece * 2 + 77})
	{
		for (const bool encrypt : {false, true})
		{
			CAPTURE(size);
			CAPTURE(encrypt);
			const Bytes data = pattern(size);
			BackblazeProvider::StoreRequest q;
			q.size = size;
			q.sha256 = sha256Hex(data);
			q.encrypt = encrypt;
			q.suffix = "mp4";
			q.contentType = "video/mp4";
			q.tempDir = dir.path;
			server.failUploads = 2;
			const UploadedImage up = b2->store(q, from(data), {});
			const StoredCopy copy = StorageProvider::copyOf(kB2HostId, up.imageUrl, up.extra);
			REQUIRE(copy.valid());
			CHECK(copy.key.empty() != encrypt);
			CHECK((server.files[copy.fileId].data == data) != encrypt);
			CHECK(server.files[copy.fileId].type == (encrypt ? "application/octet-stream" : "video/mp4"));
			CHECK(endsWith(copy.name, ".mp4") != encrypt);
			Bytes out;
			std::string error;
			for (const auto &[first, last] : std::vector<std::pair<int64_t, int64_t>>{{0, size - 1}, {size / 2, size - 1}, {0, 0}, {size - 1, size - 1}, {size / 3, size / 2}})
			{
				REQUIRE_MESSAGE(b2->read(copy, first, last, out, &error), error);
				CHECK(out == Bytes(data.begin() + first, data.begin() + last + 1));
			}
			REQUIRE_MESSAGE(b2->download(copy, dir.file("out"), &error), error);
			CHECK(readFile(dir.file("out")) == data);
			CHECK(b2->probe(copy) == BackblazeProvider::Presence::Present);
			CHECK(b2->remove(copy, &error));
			CHECK(b2->probe(copy) == BackblazeProvider::Presence::Gone);
			CHECK(b2->remove(copy, &error));
		}
	}
	CHECK(server.open.empty());
	CHECK(std::filesystem::directory_iterator(dir.path) != std::filesystem::directory_iterator());
	removeFile(dir.file("out"));
	CHECK(std::filesystem::is_empty(dir.path));
}

TEST_CASE("backblaze renews an expired token and refuses bad keys, caps and changed files")
{
	FakeB2 server;
	Folder dir;
	const auto b2 = server.provider();
	const Bytes data = pattern(kTestPiece + 10);
	BackblazeProvider::StoreRequest q;
	q.size = int64_t(data.size());
	q.sha256 = sha256Hex(data);
	q.tempDir = dir.path;
	const UploadedImage up = b2->store(q, from(data), {});
	{
		std::lock_guard l(server.mutex);
		server.token = "token-2";
	}
	Bytes out;
	CHECK(b2->read(StorageProvider::copyOf(kB2HostId, up.imageUrl, up.extra), 0, 9, out));
	CHECK(server.authorizations == 2);

	auto kind = [&](const BackblazeProvider::StoreRequest &request)
	{
		try
		{
			b2->store(request, from(data), {});
		}
		catch (const HostError &e)
		{
			return e.kind();
		}
		return HostError::Kind::Http;
	};
	auto changed = q;
	changed.sha256 = sha256Hex(Bytes{1});
	CHECK(kind(changed) == HostError::Kind::LocalFile);
	CHECK(server.cancelled == 1);
	CHECK(server.open.empty());
	CHECK(server.files.size() == 1);

	server.failUploads = BackblazeProvider::kPieceAttempts;
	CHECK(kind(q) == HostError::Kind::Transient);
	CHECK(server.open.empty());

	auto small = q;
	small.size = 10;
	small.sha256 = sha256Hex(Bytes(data.begin(), data.begin() + 10));
	server.capReached = true;
	CHECK(kind(small) == HostError::Kind::Rejected);

	server.buckets = 2;
	CHECK_THROWS_AS(b2->check(), HostError);
	b2->setKey("key-id", "wrong");
	CHECK_THROWS_AS(b2->check(), HostError);
	server.offline = true;
	CHECK(b2->probe(StorageProvider::copyOf(kB2HostId, up.imageUrl, up.extra)) == BackblazeProvider::Presence::Unknown);
}

TEST_CASE("a video goes to backblaze as one file and back to catbox in parts")
{
	Library t;
	const Bytes bytes = pattern(300'000);
	const ImageRow v = t.addVideo(bytes, {kB2HostId}, 120'000);
	CHECK(t.db.partHostsForImage(v.id).empty());
	REQUIRE(t.wait([&] { return t.b2Row(v.id).status == HostStatus::Ok; }));
	CHECK(t.server.files.size() == 1);
	CHECK(t.complete == std::vector<std::string>{v.id});
	const ImageHostRow row = t.b2Row(v.id);
	CHECK_FALSE(row.extra.contains("large_file"));
	const StoredCopy copy = StorageProvider::copyOf(kB2HostId, row.imageUrl, row.extra);
	CHECK_FALSE(copy.key.empty());

	t.forgetLocal(v);
	SyncService sync(t.db, t.registry, *t.loader, *t.queue);
	sync.setCatbox(false);
	CHECK(sync.checkAndQueue().queued == 0);
	sync.setCatbox(true);
	const SyncReport report = sync.checkAndQueue();
	CHECK(report.queued == 3);
	CHECK(report.failed == 0);
	REQUIRE(t.wait([&]
	{
		const auto links = t.db.partHostsForImage(v.id);
		return links.size() == 3 && std::all_of(links.begin(), links.end(), [](const PartHostRow &h) { return h.status == HostStatus::Ok; });
	}));
	Bytes joined;
	for (const PartHostRow &h : t.db.partHostsForImage(v.id))
	{
		const Bytes &part = t.server.raw[h.url.substr(h.url.rfind('/') + 1)];
		joined.insert(joined.end(), part.begin(), part.end());
	}
	CHECK(joined == bytes);
}

TEST_CASE("a video only on catbox is copied to backblaze part by part")
{
	Library t;
	const Bytes bytes = pattern(300'000);
	const ImageRow v = t.addVideo(bytes, {kVideoHostId}, 120'000);
	REQUIRE(t.wait([&] { return !t.complete.empty(); }));
	t.forgetLocal(v);
	t.db.ensureImageHost(v.id, kB2HostId);
	t.queue->kick();
	REQUIRE(t.wait([&] { return t.b2Row(v.id).status == HostStatus::Ok; }));
	const ImageHostRow row = t.b2Row(v.id);
	std::string error;
	REQUIRE(t.registry.b2()->download(StorageProvider::copyOf(kB2HostId, row.imageUrl, row.extra), t.dir.file("back"), &error));
	CHECK(readFile(t.dir.file("back")) == bytes);

	SUBCASE("an emptied part cannot be used")
	{
		const ImageRow broken = t.addVideo(pattern(250'000), {kVideoHostId}, 120'000);
		REQUIRE(t.wait([&] { return t.complete.size() >= 3; }));
		t.forgetLocal(broken);
		{
			std::lock_guard l(t.server.mutex);
			t.server.raw[fileName(t.db.partHostsForImage(broken.id)[1].url)].clear();
		}
		t.db.ensureImageHost(broken.id, kB2HostId);
		t.queue->kick();
		REQUIRE(t.wait([&] { return t.b2Row(broken.id).status == HostStatus::Failed; }));
		CHECK(t.b2Row(broken.id).error.find("damaged") != std::string::npos);
		CHECK(t.server.open.empty());
	}
}

TEST_CASE("the original waits for every video host and is released when one is switched off")
{
	Library t;
	t.server.capReached = true;
	const ImageRow v = t.addVideo(pattern(50'000), {kVideoHostId, kB2HostId}, 120'000);
	REQUIRE(t.wait([&]
	{
		return t.b2Row(v.id).status == HostStatus::Failed && t.db.partHostsForImage(v.id).front().status == HostStatus::Ok;
	}));
	CHECK(t.complete.empty());
	CHECK(t.db.dropOpenCopies(kB2HostId, false) == 0);
	CHECK(t.db.dropOpenCopies(kB2HostId, true) == 1);
	t.queue->recheckStaged();
	CHECK(t.complete == std::vector<std::string>{v.id});
}

TEST_CASE("the video check finds and repairs copies on both hosts")
{
	Library t;
	const Bytes bytes = *readFile(std::string(CG_FIXTURES_DIR) + "/video/sample.mp4");
	const ImageRow v = t.addVideo(bytes, {kVideoHostId, kB2HostId}, 64 * 1024);
	REQUIRE(t.wait([&] { return !t.complete.empty(); }));
	t.forgetLocal(v);
	const std::atomic<bool> cancelled{false};
	auto check = [&](bool catbox)
	{
		const VideoCheckJob job = makeVideoCheck(t.db, *t.loader, *t.db.image(v.id), catbox, &t.registry);
		const VideoCheckResult result = runVideoCheck(job, *t.loader, cancelled, {}, {}, &t.registry);
		applyVideoCheck(t.db, job, result);
		return result;
	};

	SUBCASE("a part gone from catbox comes back from backblaze")
	{
		{
			std::lock_guard l(t.server.mutex);
			t.server.raw.clear();
		}
		const VideoCheckResult r = check(true);
		CHECK(r.storedPresent.size() == 1);
		CHECK_FALSE(r.gone.empty());
		CHECK(r.posterAdded);
		for (const PartHostRow &h : t.db.partHostsForImage(v.id))
		{
			CHECK(h.status == HostStatus::Pending);
		}
		t.queue->kick();
		REQUIRE(t.wait([&]
		{
			const auto links = t.db.partHostsForImage(v.id);
			return std::all_of(links.begin(), links.end(), [](const PartHostRow &h) { return h.status == HostStatus::Ok; });
		}));
		CHECK(check(true).gone.empty());
	}
	SUBCASE("a switched off catbox gets nothing again")
	{
		{
			std::lock_guard l(t.server.mutex);
			t.server.raw.clear();
		}
		check(false);
		CHECK(t.db.partHostsForImage(v.id).front().status == HostStatus::Failed);
	}
	SUBCASE("a copy gone from backblaze is uploaded again")
	{
		{
			std::lock_guard l(t.server.mutex);
			t.server.files.clear();
		}
		CHECK(check(true).storedGone.size() == 1);
		CHECK(t.b2Row(v.id).status == HostStatus::Pending);
		t.queue->kick();
		REQUIRE(t.wait([&] { return t.b2Row(v.id).status == HostStatus::Ok; }));
		CHECK(check(true).storedPresent.size() == 1);
	}
	SUBCASE("an outage changes nothing")
	{
		t.server.offline = true;
		const VideoCheckResult r = check(true);
		CHECK(r.storedGone.empty());
		CHECK(r.gone.empty());
		CHECK(t.b2Row(v.id).status == HostStatus::Ok);
	}
}

TEST_CASE("an encrypted video plays from backblaze without downloading it first")
{
	Library t;
	const Bytes bytes = *readFile(std::string(CG_FIXTURES_DIR) + "/video/sample.mp4");
	const ImageRow v = t.addVideo(bytes, {kB2HostId}, 64 * 1024 * 1024);
	REQUIRE(t.wait([&] { return !t.complete.empty(); }));
	const ImageHostRow row = t.b2Row(v.id);
	const StoredCopy copy = StorageProvider::copyOf(kB2HostId, row.imageUrl, row.extra);
	auto source = std::make_shared<RemotePartsSource>(std::vector<RemotePart>{{0, copy.size, {}}}, copy.size, storageFetch(t.registry.b2(), copy));
	Bitmap frame;
	std::string error;
	REQUIRE_MESSAGE(videoPoster(source, 128, frame, &error), error);
	CHECK(frame.valid());
}

TEST_CASE("a photo lost on the image hosts is restored from backblaze")
{
	Library t;
	const Bytes photo = pattern(90'000);
	ImageRow img;
	img.galleryId = t.gallery.id;
	img.originalFilename = "photo.jpg";
	img.mime = "image/jpeg";
	img.sha256 = sha256Hex(photo);
	img.sizeBytes = int64_t(photo.size());
	img.stagedPath = t.dir.file("photo.jpg");
	REQUIRE(writeFileAtomic(img.stagedPath, photo));
	t.db.insertImage(img, {kB2HostId});
	t.queue->kick();
	REQUIRE(t.wait([&] { return t.b2Row(img.id).status == HostStatus::Ok; }));
	const ImageHostRow row = t.b2Row(img.id);
	ImageSource src;
	src.sha256 = img.sha256;
	src.encKey = newPhotoKey();
	src.urls.push_back({kB2HostId, row.imageUrl, img.sha256, true, StorageProvider::copyOf(kB2HostId, row.imageUrl, row.extra)});
	t.loader->setSource(img.id, src);
	std::string error;
	REQUIRE_MESSAGE(t.loader->ensureCached(img.id, &error), error);
	CHECK(readFile(t.loader->fullPath(img.sha256)) == photo);

	int unknown = 0;
	CHECK(t.loader->verifyCopies(img.id, &unknown).empty());
	CHECK(unknown == 0);
	t.server.offline = true;
	CHECK(t.loader->verifyCopies(img.id, &unknown).empty());
	CHECK(unknown == 1);
	t.server.offline = false;
	{
		std::lock_guard l(t.server.mutex);
		t.server.files.clear();
	}
	CHECK(t.loader->verifyCopies(img.id, &unknown).size() == 1);
}

TEST_CASE("exports keep the way to backblaze copies but never the application key")
{
	Folder dir;
	Library t;
	const ImageRow v = t.addVideo(pattern(50'000), {kVideoHostId, kB2HostId}, 120'000);
	REQUIRE(t.wait([&] { return !t.complete.empty(); }));
	const Json data = t.db.exportData(true);
	CHECK(data.dump().find("\"secret\"") == std::string::npos);
	Database other;
	REQUIRE(other.open(dir.file("other.sqlite"), nullptr));
	std::string error;
	REQUIRE(other.importData(data, nullptr, &error));
	REQUIRE(other.importData(data, nullptr, &error));
	const auto hosts = other.imageHosts(v.id);
	REQUIRE(hosts.size() == 1);
	CHECK(hosts.front().imageUrl == t.b2Row(v.id).imageUrl);
	CHECK(hosts.front().extra == t.b2Row(v.id).extra);
	CHECK(other.partHostsForImage(v.id).size() == 1);
}

TEST_CASE("backblaze counts as a host only with its key")
{
	Folder dir;
	Settings s;
	const std::vector<std::string> photo{"pixhost", "imgbox", "imagebam"}, video{kVideoHostId, kB2HostId};
	s.load(dir.file("settings.json"), photo, video);
	CHECK(s.activePhotoStorages().empty());
	CHECK(s.activeVideoHosts() == std::vector<std::string>{kVideoHostId});
	CHECK(s.setVideoHostEnabled(kB2HostId, true));
	CHECK(s.activeVideoHosts() == std::vector<std::string>{kVideoHostId});
	CHECK_FALSE(s.setVideoHostEnabled(kVideoHostId, false));
	s.b2KeyId = "id";
	s.b2Key = "key";
	s.storagePhotos = {kB2HostId, kBunnyHostId};
	CHECK(s.activePhotoStorages() == std::vector<std::string>{kB2HostId});
	CHECK(s.activeVideoHosts() == video);
	CHECK(s.setVideoHostEnabled(kVideoHostId, false));
	CHECK(s.activeVideoHosts() == std::vector<std::string>{kB2HostId});
	CHECK_FALSE(s.setVideoHostEnabled(kB2HostId, false));

	Settings again;
	again.load(dir.file("settings.json"), photo, video);
	CHECK(again.activeVideoHosts() == std::vector<std::string>{kB2HostId});
	CHECK(again.b2Key == "key");
	again.b2Key.clear();
	CHECK(again.activeVideoHosts() == std::vector<std::string>{kVideoHostId});
}

TEST_CASE("bunny stores, reads, checks and deletes files")
{
	FakeB2 server;
	Folder dir;
	BunnyProvider bunny(server.url());
	bunny.setKey("my-zone", "local", "password");
	CHECK(bunny.check() == "my-zone");
	CHECK(server.zone.empty());
	for (const int64_t size : {int64_t(1), int64_t(1000), kSealBlock, StorageProvider::kReadStep, StorageProvider::kReadStep * 2 + 77})
	{
		for (const bool encrypt : {false, true})
		{
			CAPTURE(size);
			CAPTURE(encrypt);
			const Bytes data = pattern(size);
			StorageProvider::StoreRequest q;
			q.size = size;
			q.sha256 = sha256Hex(data);
			q.encrypt = encrypt;
			q.suffix = "mp4";
			int64_t sent = 0;
			const UploadedImage up = bunny.store(q, from(data), [&](int64_t n, int64_t) { sent = n; });
			const StoredCopy copy = StorageProvider::copyOf(kBunnyHostId, up.imageUrl, up.extra);
			REQUIRE(copy.valid());
			CHECK((server.zone[copy.fileId] == data) != encrypt);
			CHECK(endsWith(copy.fileId, ".mp4") != encrypt);
			Bytes out;
			std::string error;
			for (const auto &[first, last] : std::vector<std::pair<int64_t, int64_t>>{{0, size - 1}, {size / 2, size - 1}, {0, 0}, {size - 1, size - 1}, {size / 3, size / 2}})
			{
				REQUIRE_MESSAGE(bunny.read(copy, first, last, out, &error), error);
				CHECK(out == Bytes(data.begin() + first, data.begin() + last + 1));
			}
			REQUIRE_MESSAGE(bunny.download(copy, dir.file("out"), &error), error);
			CHECK(readFile(dir.file("out")) == data);
			CHECK(bunny.probe(copy) == StorageProvider::Presence::Present);
			CHECK(bunny.remove(copy, &error));
			CHECK(bunny.probe(copy) == StorageProvider::Presence::Gone);
			CHECK(bunny.remove(copy, &error));
		}
	}
}

TEST_CASE("bunny refuses changed files, wrong access and unsafe names")
{
	FakeB2 server;
	BunnyProvider bunny(server.url());
	bunny.setKey("my-zone", "local", "password");
	const Bytes data = pattern(StorageProvider::kReadStep + 5);
	StorageProvider::StoreRequest q;
	q.size = int64_t(data.size());
	q.sha256 = sha256Hex(Bytes{1});
	CHECK_THROWS_AS(bunny.store(q, from(data), {}), HostError);
	CHECK(server.zone.empty());

	std::string error;
	server.zone["cloud-gallery/a"] = data;
	for (const std::string name : {"", "cloud-gallery/", "cloud-gallery/a", "other/00000000-0000-0000-0000-000000000000", "cloud-gallery/../00000000-0000-0000-0000-000000000000"})
	{
		StoredCopy copy;
		copy.fileId = name;
		CHECK_FALSE(bunny.remove(copy, &error));
	}
	CHECK(server.zone.size() == 1);

	server.ignoreRanges = true;
	CHECK_THROWS_AS(bunny.check(), HostError);
	CHECK(server.zone.size() == 1);
	bunny.setKey("my-zone", "local", "wrong");
	CHECK_THROWS_AS(bunny.check(), HostError);

	BunnyProvider real;
	for (const std::string host : {"example.com", "example.com/.bunnycdn.com", "user@example.com#.bunnycdn.com", "https://storage.bunnycdn.com"})
	{
		real.setKey("zone", host, "password");
		CHECK_THROWS_WITH_AS(real.check(), doctest::Contains("hostname"), HostError);
	}
}

TEST_CASE("a video is copied between storages and from catbox to bunny")
{
	Library t;
	const Bytes bytes = pattern(StorageProvider::kReadStep + 300'000);
	auto row = [&](const std::string &imageId)
	{
		for (const ImageHostRow &h : t.db.imageHosts(imageId))
		{
			if (h.hostId == kBunnyHostId)
			{
				return h;
			}
		}
		return ImageHostRow{};
	};
	for (const std::string first : {kB2HostId, kVideoHostId})
	{
		CAPTURE(first);
		const size_t before = t.complete.size();
		const ImageRow v = t.addVideo(bytes, {first}, 1'500'000);
		t.queue->kick();
		REQUIRE(t.wait([&] { return t.complete.size() > before; }));
		t.forgetLocal(v);
		t.server.failUploads = 0;
		t.db.ensureImageHost(v.id, kBunnyHostId);
		t.queue->kick();
		REQUIRE(t.wait([&] { return row(v.id).status == HostStatus::Ok; }));
		const ImageHostRow h = row(v.id);
		std::string error;
		REQUIRE(t.registry.bunny()->download(StorageProvider::copyOf(h.hostId, h.imageUrl, h.extra), t.dir.file("back"), &error));
		CHECK(readFile(t.dir.file("back")) == bytes);
	}
}

TEST_CASE("the old copy of a replaced photo waits until the new one is stored")
{
	Library t;
	ImageRow img;
	img.galleryId = t.gallery.id;
	img.originalFilename = "photo.jpg";
	img.mime = "image/jpeg";
	img.sha256 = "new";
	img.stagedPath = "/tmp/staged";
	t.db.insertImage(img, {kBunnyHostId, kB2HostId});
	CHECK_FALSE(UploadQueue::replacementStored(t.db, img.id, kBunnyHostId));
	for (ImageHostRow h : t.db.imageHosts(img.id))
	{
		if (h.hostId == kBunnyHostId)
		{
			h.status = HostStatus::Ok;
			t.db.saveImageHost(h);
		}
	}
	CHECK(UploadQueue::replacementStored(t.db, img.id, kBunnyHostId));
	CHECK_FALSE(UploadQueue::replacementStored(t.db, img.id, kB2HostId));
	t.db.clearStaged(img.id);
	CHECK(UploadQueue::replacementStored(t.db, img.id, kB2HostId));
	CHECK(UploadQueue::replacementStored(t.db, "removed", kB2HostId));
}

TEST_CASE("an export carries the settings, access data only with secrets")
{
	Folder dir;
	const std::vector<std::string> photo{"pixhost", "imgbox", "imagebam"}, video{kVideoHostId, kB2HostId, kBunnyHostId};
	Settings a, b;
	a.load(dir.file("a.json"), photo, video);
	a.enabledHosts = {"imgbox", "imagebam"};
	a.enabledVideoHosts = {kVideoHostId, kBunnyHostId};
	a.storagePhotos = {kBunnyHostId};
	a.encryptPhotos = true;
	a.darkTheme = false;
	a.lastDir = "/home/me";
	a.windowW = 999;
	a.bunnyZone = "zone";
	a.bunnyKey = "hidden";
	const Json open = a.portable(false), full = a.portable(true);
	CHECK(open.dump().find("hidden") == std::string::npos);
	CHECK_FALSE(open.contains("bunnyZone"));
	CHECK_FALSE(full.contains("lastDir"));
	CHECK_FALSE(full.contains("windowW"));
	CHECK_FALSE(full.contains("b2Key"));

	b.load(dir.file("b.json"), photo, video);
	b.b2KeyId = "mine";
	b.b2Key = "mine";
	b.bunnyKey = "old";
	CHECK(b.applyPortable(open));
	CHECK(b.bunnyKey == "old");
	CHECK(b.applyPortable(full));
	Settings c;
	c.load(dir.file("b.json"), photo, video);
	CHECK(c.encryptPhotos);
	CHECK_FALSE(c.darkTheme);
	CHECK(c.enabledHosts == a.enabledHosts);
	CHECK(c.activePhotoStorages() == std::vector<std::string>{kBunnyHostId});
	CHECK(c.videoHostOn(kBunnyHostId));
	CHECK(c.bunnyKey == "hidden");
	CHECK(c.b2Key == "mine");
	CHECK(c.windowW == 1280);

	CHECK_FALSE(c.applyPortable(Json::array()));
	CHECK(c.applyPortable({{"enabledHosts", {"pixhost", "pixhost", "unknown"}}, {"cacheLimitMb", "text"}, {"textScale", 9000}}));
	CHECK(c.enabledHosts == std::vector<std::string>{"pixhost", "imgbox"});
	CHECK(c.textScale == 130);
}

TEST_CASE("bunny copies are read before backblaze ones")
{
	auto row = [](const std::string &host, const std::string &status)
	{
		ImageHostRow h;
		h.hostId = host;
		h.imageUrl = host + ":file";
		h.extra = {{"name", "file"}, {"size", 5}};
		h.status = status;
		return h;
	};
	const auto both = StorageProvider::copies({row("pixhost", HostStatus::Ok), row(kB2HostId, HostStatus::Ok), row(kBunnyHostId, HostStatus::Ok)});
	REQUIRE(both.size() == 2);
	CHECK(both[0].hostId == kBunnyHostId);
	CHECK(both[1].hostId == kB2HostId);
	const auto one = StorageProvider::copies({row(kB2HostId, HostStatus::Ok), row(kBunnyHostId, HostStatus::Failed)});
	REQUIRE(one.size() == 1);
	CHECK(one[0].hostId == kB2HostId);
}

TEST_CASE("the host check tells a working host from a broken one")
{
	FakeB2 server;
	LocalCatbox host(server);
	using State = HostHealth::State;
	const std::string up = server.url() + "/my-zone/anything", nowhere = "http://127.0.0.1:1/";
	CHECK(checkHost(host, up, "", 0).state == State::Live);
	CHECK(checkHost(host, up, up, 0).state == State::Live);
	CHECK(checkHost(host, up, nowhere, 0).state == State::Problem);
	CHECK(checkHost(host, nowhere, up, 0).state == State::Problem);
	CHECK(checkHost(host, nowhere, nowhere, 0).state == State::Down);
	CHECK(checkHost(host, nowhere, "", 0).state == State::Down);

	BunnyProvider bunny(server.url());
	bunny.setKey("my-zone", "local", "password");
	CHECK(checkHost(bunny, "", "").state == State::Live);
	bunny.setKey("my-zone", "local", "wrong");
	const HostHealth bad = checkHost(bunny, "", "");
	CHECK(bad.state == State::Down);
	CHECK(bad.detail.find("401") != std::string::npos);
}
