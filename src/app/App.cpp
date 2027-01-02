#include "app/App.h"
#include "app/Views.h"
#include "core/Log.h"
#include "core/Tasks.h"
#include "core/Util.h"
#include "hosts/Providers.h"
#include "media/Cipher.h"
#include "media/Video.h"
#include "net/Html.h"
#include "net/Http.h"
#include "sync/RemoteVideo.h"
#include "sync/SyncService.h"
#include "sync/VideoParts.h"
#include <algorithm>
#include <atomic>
#include <ctime>
#include <limits>
#include <filesystem>
#include <mutex>
#ifdef SDL_PLATFORM_ANDROID
#include <jni.h>
#endif

namespace cg
{
	constexpr int64_t kHostCheckMs = 5 * 60'000;

	struct ImportResult
	{
		PreparedImage p;
		std::string id, source;
		std::vector<MediaPart> parts;
		std::string mediaUrl, rawSha;
		bool ranges = false;
		bool noSpace = false;
	};

	namespace
	{
		// also for content: addresses on Android
		int64_t sourceSize(const std::string &path)
		{
			SDL_IOStream *in = SDL_IOFromFile(path.c_str(), "rb");
			const int64_t size = in ? SDL_GetIOSize(in) : 0;
			if (in)
			{
				SDL_CloseIO(in);
			}
			return std::max<int64_t>(0, size);
		}

		bool copySourceFile(const std::string &source, const std::string &destination)
		{
			// flushed every 64 MB, fsync elsewhere stalls otherwise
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

		std::string linkFileName(const std::string &url)
		{
			const std::string path = url.substr(0, url.find_first_of("?#"));
			const size_t scheme = path.find("://");
			const size_t firstSlash = path.find('/', scheme == std::string::npos ? 0 : scheme + 3);
			if (firstSlash == std::string::npos)
			{
				return {};
			}
			std::string name = percentDecode(path.substr(path.find_last_of('/') + 1));
			for (char &c : name)
			{
				if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|' || static_cast<unsigned char>(c) < 32)
				{
					c = '_';
				}
			}
			return trim(name);
		}

		std::string displayNameOf(const std::string &path)
		{
			if (isLink(path))
			{
				const std::string name = linkFileName(path);
				return name.empty() ? std::string("link") : name;
			}
			std::string display = fileName(path);
			if (startsWith(path, "content:"))
			{
				display = fileName(percentDecode(path)), display = display.substr(display.find_last_of(':') + 1);
			}
			return display;
		}

		std::string resolveLink(const std::string &base, const std::string &ref)
		{
			if (isLink(ref))
			{
				return ref;
			}
			const size_t scheme = base.find("://");
			if (scheme == std::string::npos)
			{
				return ref;
			}
			if (startsWith(ref, "//"))
			{
				return base.substr(0, scheme + 1) + ref;
			}
			const std::string clean = base.substr(0, base.find_first_of("?#"));
			const size_t hostEnd = clean.find('/', scheme + 3);
			const std::string origin = hostEnd == std::string::npos ? clean : clean.substr(0, hostEnd);
			if (startsWith(ref, "/"))
			{
				return origin + ref;
			}
			const size_t lastSlash = clean.find_last_of('/');
			return (hostEnd == std::string::npos || lastSlash < hostEnd ? origin + "/" : clean.substr(0, lastSlash + 1)) + ref;
		}

		std::string suffixForType(const std::string &type)
		{
			static const std::pair<const char *, const char *> types[] = {{"image/jpeg", "jpg"}, {"image/jpg", "jpg"}, {"image/pjpeg", "jpg"}, {"image/png", "png"}, {"image/gif", "gif"},
				{"image/webp", "webp"}, {"image/bmp", "bmp"}, {"image/x-ms-bmp", "bmp"}, {"video/mp4", "mp4"}, {"video/webm", "webm"}, {"video/quicktime", "mov"},
				{"video/x-matroska", "mkv"}, {"video/x-msvideo", "avi"}, {"video/x-m4v", "m4v"}, {"video/mpeg", "mpg"}, {"video/mp2t", "ts"}, {"video/3gpp", "3gp"},
				{"video/x-flv", "flv"}, {"video/x-ms-wmv", "wmv"}, {"video/ogg", "ogv"}};
			for (const auto &[t, s] : types)
			{
				if (type == t)
				{
					return s;
				}
			}
			return {};
		}

		bool isImgboxGallery(const std::string &url)
		{
			const std::string host = urlHost(url);
			return (host == "imgbox.com" || host == "www.imgbox.com") && startsWith(urlPath(url), "/g/") && urlPath(url).size() > 3;
		}

		std::vector<std::string> expandGallery(const std::string &url, std::string &error)
		{
			HttpSession http;
			const HttpResponse r = http.get(url);
			if (!r.ok())
			{
				error = r.networkFailed() ? "cannot open the gallery: " + r.error : "cannot open the gallery: HTTP " + std::to_string(r.status);
				return {};
			}
			std::vector<std::string> pages;
			for (const auto &[page, thumb] : ImgboxProvider::parseGalleryPage(r.body))
			{
				if (std::find(pages.begin(), pages.end(), page) == pages.end())
				{
					pages.push_back(page);
				}
			}
			if (pages.empty())
			{
				error = "the gallery is empty or no longer exists";
			}
			return pages;
		}

		struct LinkTarget
		{
			std::string url, type, name, error;
			int64_t size = -1;
			bool ranges = false;
		};

		LinkTarget resolveMedia(HttpSession &http, const std::string &url, const std::string &id)
		{
			LinkTarget t;
			std::string current = url, pageName;
			for (int hop = 0; hop < 2; ++hop)
			{
				const HttpResponse r = http.probe(current, &t.size, &t.ranges);
				if (!r.ok())
				{
					t.error = r.networkFailed() ? "cannot open the link: " + r.error : "cannot open the link: HTTP " + std::to_string(r.status);
					return t;
				}
				const std::string type = toLower(trim(r.contentType.substr(0, r.contentType.find(';'))));
				if (type == "text/html" || type == "application/xhtml+xml")
				{
					if (hop > 0)
					{
						break;
					}
					const HttpResponse page = http.get(current);
					if (!page.ok())
					{
						t.error = page.networkFailed() ? "cannot open the page: " + page.error : "cannot open the page: HTTP " + std::to_string(page.status);
						return t;
					}
					const HtmlDocument doc(page.body);
					std::string media;
					for (const char *key : {"og:video:secure_url", "og:video:url", "og:video", "og:image:secure_url", "og:image:url", "og:image", "twitter:image"})
					{
						media = trim(doc.metaContent(key));
						if (!media.empty())
						{
							break;
						}
					}
					if (media.empty())
					{
						t.error = "the link opens a web page, not a photo or video";
						return t;
					}
					const auto shown = doc.root().findFirst([&media](const HtmlDocument::Node &n) { return (n.tag() == "img" || n.tag() == "video") && n.attr("src") == media && !n.attr("title").empty(); });
					if (!shown.isNull())
					{
						const std::string title = linkFileName("https://x/" + shown.attr("title"));
						if (isImageFile(title) || isVideoFile(title))
						{
							pageName = title;
						}
					}
					current = resolveLink(page.url.empty() ? current : page.url, media);
					log::info("import", "page " + url + " shares " + current);
					continue;
				}
				t.url = current;
				t.type = type;
				std::string name = pageName.empty() ? linkFileName(current) : pageName;
				if (name.empty())
				{
					name = linkFileName(r.url);
				}
				if (name.empty())
				{
					name = "link-" + id.substr(0, 8);
				}
				const std::string typed = suffixForType(type);
				if (!typed.empty() && !isImageFile(name) && !isVideoFile(name))
				{
					name += "." + typed;
				}
				t.name = name;
				return t;
			}
			t.error = "the link opens a web page, not a photo or video";
			return t;
		}

		std::string downloadMedia(HttpSession &http, const LinkTarget &t, const std::string &dir, const std::string &id, std::string &error, bool &noSpace)
		{
			const std::string folder = joinPath(dir, "links");
			makeDirs(folder);
			const std::string tmp = joinPath(folder, id);
			const DiskClaim room(tmp, t.size);
			if (!room.ok())
			{
				noSpace = true;
				return {};
			}
			const HttpResponse r = http.getToFile(t.url, tmp, {}, 0, [&]
			{
				// the site did not tell the size
				noSpace = noSpace || (t.size < 0 && usableSpace(folder).value_or(0) < 0);
				return noSpace;
			});
			if (!r.ok())
			{
				removeFile(tmp);
				error = r.networkFailed() ? "download failed: " + r.error : "download failed: HTTP " + std::to_string(r.status);
				return {};
			}
			return tmp;
		}

		std::string linkChecksum(const std::string &url)
		{
			const std::string key = "link:" + url;
			return sha256Hex(reinterpret_cast<const uint8_t *>(key.data()), key.size());
		}
	}

	struct ImportBatch
	{
		std::string galleryId;
		bool linkOnly = false;
		bool encrypt = false;
		std::vector<std::string> hosts;
		int total = 0, done = 0, added = 0, videos = 0, converted = 0;
		int alreadyThere = 0;
		int replaced = 0;
		int noSpace = 0;
		std::map<std::string, std::vector<std::string>> replaces;
		std::vector<std::string> duplicates;
		std::map<std::string, std::string> shas;
		std::set<std::string> names;
		std::vector<std::string> errors;
		std::mutex mutex;
		std::vector<ImportResult> ready;
	};

	bool ImageItem::linkOnly() const
	{
		return std::any_of(hosts.begin(), hosts.end(), [](const ImageHostRow &h) { return h.hostId == kLinkHostId; });
	}

	bool ImageItem::hostedVideo() const
	{
		return isVideoMime(row.mime) && !linkOnly();
	}

	std::vector<ImageItem::VideoCopy> ImageItem::videoCopies() const
	{
		std::vector<VideoCopy> out;
		for (const std::string &hostId : videoHosts)
		{
			VideoCopy c;
			c.hostId = hostId;
			if (hostId != kVideoHostId)
			{
				const auto h = std::find_if(hosts.begin(), hosts.end(), [&](const ImageHostRow &r) { return r.hostId == hostId; });
				if (h != hosts.end())
				{
					c.status = h->status;
					c.error = h->error;
				}
				out.push_back(std::move(c));
				continue;
			}
			int failed = 0, uploading = 0, pending = 0, skipped = 0;
			c.total = int(parts.size());
			for (const PartHostRow &h : partHosts)
			{
				if (h.hostId != hostId)
				{
					continue;
				}
				c.done += h.status == HostStatus::Ok ? 1 : 0;
				failed += h.status == HostStatus::Failed ? 1 : 0;
				uploading += h.status == HostStatus::Uploading ? 1 : 0;
				pending += h.status == HostStatus::Pending ? 1 : 0;
				skipped += h.status == HostStatus::Skipped ? 1 : 0;
				if (c.error.empty())
				{
					c.error = h.error;
				}
			}
			c.status = c.total > 0 && c.done == c.total ? HostStatus::Ok : uploading > 0 ? HostStatus::Uploading : pending > 0 ? HostStatus::Pending : failed > 0 ? HostStatus::Failed : skipped > 0 ? HostStatus::Skipped : std::string();
			out.push_back(std::move(c));
		}
		return out;
	}

	int ImageItem::hostCount() const
	{
		return hostedVideo() ? int(videoHosts.size()) : int(hosts.size());
	}

	int ImageItem::okHosts() const
	{
		if (hostedVideo())
		{
			const auto copies = videoCopies();
			return int(std::count_if(copies.begin(), copies.end(), [](const VideoCopy &c) { return c.status == HostStatus::Ok; }));
		}
		return int(std::count_if(hosts.begin(), hosts.end(), [](const ImageHostRow &h) { return h.status == HostStatus::Ok; }));
	}

	std::string ImageItem::state() const
	{
		if (hostedVideo())
		{
			std::map<std::string, int> n;
			const auto copies = videoCopies();
			for (const VideoCopy &c : copies)
			{
				++n[c.status];
			}
			const int ok = n[HostStatus::Ok];
			if (ok == int(copies.size()))
			{
				return "ok";
			}
			if (n[HostStatus::Uploading] > 0 || n[HostStatus::Pending] > 0)
			{
				return n[HostStatus::Uploading] > 0 ? "uploading" : "pending";
			}
			return ok > 0 ? "partial" : n[HostStatus::Failed] > 0 ? "failed" : n[HostStatus::Skipped] > 0 ? "cancelled" : "missing";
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
			if (ok < std::min(UploadQueue::kMinCopies, total))
			{
				const bool cancelled = failed == 0 && std::any_of(hosts.begin(), hosts.end(), [](const ImageHostRow &h) { return h.status == HostStatus::Skipped && h.error == UploadQueue::kCancelled; });
				return cancelled ? "cancelled" : "failed";
			}
			return failed > 0 ? "partial" : "ok";
		}
		return ok >= UploadQueue::kMinCopies ? "ok" : "pending";
	}

	std::string ImageItem::errors() const
	{
		std::vector<std::string> out;
		if (hostedVideo())
		{
			for (const VideoCopy &c : videoCopies())
			{
				if (!c.error.empty())
				{
					out.push_back(c.hostId + ": " + c.error);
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
		*m_videoChecks.cancel = true;
		HttpSession::abortAll();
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
		m_importPool.reset();
		m_videoCheckPool.reset();
		m_hostPool.reset();
		m_preparePool.reset();
		m_queue.reset();
		m_loader.reset();
	}

	bool App::init(std::string *error)
	{
		makeDirs(m_dataDir);
		m_registry = std::make_unique<ProviderRegistry>();
		m_settings.load(joinPath(m_dataDir, "settings.json"), m_registry->photoHostIds(), std::vector<std::string>{kVideoHostId, kB2HostId, kBunnyHostId});
		setStorageKeys();
		ImageItem::videoHosts = m_settings.activeVideoHosts();
		m_registry->setRating(m_settings.adultContent ? ContentRating::Adult : ContentRating::Family);
		const std::string dbPath = joinPath(m_dataDir, "cloud-gallery.sqlite");
		if (!m_db.open(dbPath, error))
		{
			return false;
		}
		m_loader = std::make_unique<ImageLoader>(m_cacheDir, int64_t(m_settings.cacheLimitMb) * 1024 * 1024);
		m_loader->setStorages(m_registry.get());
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
				for (ImageHostRow h : m_db.imageHosts(imageId))
				{
					if (h.hostId == hostId && h.variantSha.empty())
					{
						h.variantSha = sha;
						h.extra["full_size"] = true;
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
		m_preparePool = std::make_unique<ThreadPool>(2, false, true);
		m_importPool = std::make_unique<ThreadPool>(2, false, true);
		m_videoCheckPool = std::make_unique<ThreadPool>(2, false, true);
		m_hostPool = std::make_unique<ThreadPool>(3, false, true);
		m_hostsCheckedAt = nowMs() - kHostCheckMs + 5000; // first check soon after the start
		m_queue->cachedOriginal = [this](const std::string &sha)
		{
			return m_loader->fullPath(sha);
		};
		m_queue->restoreBest = [this](const std::string &imageId, std::string *error)
		{
			return m_loader->cacheBest(imageId, error);
		};
		m_queue->bestCopy = [this](const std::string &imageId, std::string *error)
		{
			return m_loader->bestCopy(imageId, error);
		};
		m_queue->verifyCopies = [this](const std::string &imageId)
		{
			int unknown = 0;
			auto gone = m_loader->verifyCopies(imageId, &unknown);
			m_syncUnknown += unknown;
			return gone;
		};
		m_queue->onCopiesGone = [this](const ImageRow &img, const std::vector<GoneCopy> &gone)
		{
			copiesGone(img, gone);
		};
		m_queue->onVerifyDone = [this]
		{
			const int gone = m_syncGone, unknown = m_syncUnknown;
			std::string msg = gone == 0 && unknown == 0 ? "Photos checked: every copy is on the hosts" : "Photos checked";
			if (gone > 0)
			{
				msg += "\n" + std::to_string(gone) + (gone == 1 ? " missing copy is" : " missing copies are") + " uploaded again";
			}
			if (unknown > 0)
			{
				msg += "\n" + std::to_string(unknown) + (unknown == 1 ? " copy" : " copies") + " could not be checked, the host does not answer";
			}
			toast(msg);
			m_syncUnknown = 0;
			m_syncGone = 0;
		};
		m_queue->restoreSource = [this](const std::string &imageId, std::string *error)
		{
			return m_loader->ensureCached(imageId, error);
		};
		m_queue->checkEncrypted = [this](const std::string &url, const std::string &key, const std::string &sha256)
		{
			return m_loader->checkEncrypted(url, key, sha256);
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
						m_loader->adoptFile(h.variantSha, h.variantPath);
					}
					else
					{
						removeFile(h.variantPath);
					}
				}
				h.variantPath.clear();
				m_db.saveImageHost(h);
			}
			// released only once cached, otherwise thumbnails come from a host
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
				if (std::any_of(m_trash.begin(), m_trash.end(), [&id](const Trash &f) { return f.after == id; }))
				{
					drainTrash();
				}
			};
			if (!img.stagedPath.empty() && fileExists(img.stagedPath))
			{
				if (!isVideoMime(img.mime) || m_settings.videoCache)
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
			if (!m_trashBusy && std::any_of(m_trash.begin(), m_trash.end(), [&](const Trash &f) { return f.after == imageId && UploadQueue::replacementStored(m_db, imageId, f.copy.hostId); }))
			{
				drainTrash();
			}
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
#ifdef SDL_PLATFORM_ANDROID
		m_maxTexture = std::min(m_maxTexture, 4096); // a 50 MP photo would take 200 MB, 4096 still holds 4x zoom
#endif
		m_queue->setPaused(m_settings.uploadsPaused);
		applyUploadPacing();
		m_queue->start();
		applyHosts(false);
		if (const auto saved = readFile(joinPath(m_dataDir, "storage-delete.json")))
		{
			const Json list = Json::parse(saved->begin(), saved->end(), nullptr, false);
			for (const Json &f : list.is_array() ? list : Json::array())
			{
				StoredCopy c;
				c.hostId = f.value("host", "");
				c.name = f.value("name", "");
				c.fileId = f.value("id", "");
				m_trash.push_back({std::move(c), f.value("after", "")});
			}
			drainTrash();
		}
		if (m_db.upgradedFrom() > 0 && m_db.upgradedFrom() < 5)
		{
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
		return restoring || m_videoChecks.left > 0 || !m_downloadVideos.empty() || m_queue->busy() || m_importing > 0 || m_listingFolders > 0 || m_viewer.playing || m_viewer.slideshow
			|| std::any_of(m_textures.begin(), m_textures.end(), [](const auto &kv) { return kv.second.loading; });
	}

	bool App::hostInUse(const std::string &id) const
	{
		if (isStorageHost(id))
		{
			return m_settings.storageReady(id) && (m_settings.storageWanted(id, false) || m_settings.storageWanted(id, true));
		}
		const auto &on = m_settings.enabledHosts;
		return id == kVideoHostId ? m_settings.videoHostOn(id) : std::find(on.begin(), on.end(), id) != on.end();
	}

	void App::checkHosts(bool all)
	{
		m_hostsCheckedAt = nowMs();
		std::vector<std::string> ids = m_registry->photoHostIds();
		ids.insert(ids.end(), {kVideoHostId, kB2HostId, kBunnyHostId});
		for (const std::string &id : ids)
		{
			HostProvider *host = m_registry->get(id);
			HostHealth &health = m_hostHealth[id];
			if (!host || health.checking || (isStorageHost(id) ? !hostInUse(id) : !all && !hostInUse(id)))
			{
				continue;
			}
			health.checking = true;
			m_hostPool->submit([this, alive = m_alive, id, host, file = isStorageHost(id) ? std::string() : m_db.newestLink(id)]
			{
				const HostHealth now = checkHost(*host, host->statusUrl(), file);
				MainQueue::post([this, alive, id, now]
				{
					if (!*alive)
					{
						return;
					}
					const bool wasBad = m_hostHealth[id].bad();
					m_hostHealth[id] = now;
					if (now.bad() != wasBad)
					{
						now.bad() ? log::warn("hosts", id + ": " + now.detail) : log::info("hosts", id + " works again");
					}
				});
			});
		}
	}

	std::string App::hostTrouble() const
	{
		std::vector<std::string> down;
		int used = 0;
		for (const auto &[id, health] : m_hostHealth)
		{
			if (hostInUse(id))
			{
				++used;
				if (health.bad())
				{
					down.push_back(hostName(id));
				}
			}
		}
		if (down.empty())
		{
			return {};
		}
		return used > 1 && int(down.size()) == used ? "No host answers, check the connection" : join(down, ", ") + (down.size() == 1 ? " has a problem" : " have a problem");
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
		src.encKey = img.encKey;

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
			for (const auto &hostId : hostsInOrder())
			{
				for (const auto &h : hosts)
				{
					if (h.hostId == hostId && h.status == HostStatus::Ok && !h.imageUrl.empty() && rank(h) == wanted)
					{
						const StoredCopy stored = storedCopy({h});
						if (!isStorageHost(hostId) || stored.valid())
						{
							src.urls.push_back({h.hostId, h.imageUrl, wanted == 0 ? img.sha256 : h.variantSha, wanted < 2, stored});
						}
					}
				}
			}
		}
		m_loader->setSource(img.id, src);
	}

	void App::reloadGalleries()
	{
		std::vector<std::string> before;
		for (const GalleryRow &g : m_galleries)
		{
			before.push_back(g.id);
		}
		m_galleries = m_db.galleries();
		applySortToGalleries();
		m_galleriesDirty = false;
		m_lastGalleriesReload = nowMs();
		const bool sameOrder = std::equal(before.begin(), before.end(), m_galleries.begin(), m_galleries.end(), [](const std::string &id, const GalleryRow &g) { return id == g.id; });
		if (virtualView() && !sameOrder)
		{
			m_imagesDirty = true;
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
		}
		if (q != m_shownSearch)
		{
			reloadImages();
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
		m_viewer.open = false;
		reloadImages();
		m_loader->cancelPending();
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

	std::vector<std::string> App::hostsInOrder() const
	{
		std::vector<std::string> out = m_settings.hostOrder;
		out.push_back(kB2HostId);
		out.push_back(kBunnyHostId);
		out.push_back(kLinkHostId);
		return out;
	}

	std::string App::hostName(const std::string &id) const
	{
		if (id == kLinkHostId)
		{
			return "Source link";
		}
		const auto *p = m_registry->get(id);
		return p ? p->displayName() : id;
	}

	std::string App::createGallery(const std::string &name)
	{
		const std::string n = trim(name).empty() ? "New gallery" : trim(name);
		const GalleryRow g = m_db.createGallery(n, {});
		reloadGalleries();
		selectGallery(g.id);
		return g.id;
	}

	void App::addFiles(const std::string &galleryId, const std::vector<std::string> &paths, bool linkOnly)
	{
		if (galleryId.empty() || paths.empty())
		{
			return;
		}
		const auto displayName = displayNameOf;
		std::set<std::string> taken;
		std::map<std::string, std::vector<std::string>> existing;
		for (const ImageRow &img : m_db.images(galleryId))
		{
			if (isVideoMime(img.mime))
			{
				taken.insert(toLower(img.originalFilename));
			}
			else
			{
				existing[toLower(img.originalFilename)].push_back(img.id);
			}
		}
		for (const auto &[imageId, rows] : m_db.imageHostsForGallery(galleryId))
		{
			for (const ImageHostRow &h : rows)
			{
				if (h.hostId == kLinkHostId)
				{
					taken.insert(h.imageUrl);
					taken.insert(h.pageUrl);
				}
			}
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
		std::map<std::string, std::vector<std::string>> replaces;
		for (const std::string &path : paths)
		{
			if (isImgboxGallery(path))
			{
				++m_importing;
				m_importPool->submit([this, alive = m_alive, path, galleryId, linkOnly]
				{
					std::string error;
					std::vector<std::string> pages = expandGallery(path, error);
					MainQueue::post([this, alive, path, galleryId, linkOnly, pages = std::move(pages), error]
					{
						if (!*alive)
						{
							return;
						}
						--m_importing;
						if (!error.empty())
						{
							toast("Imgbox gallery " + path + ": " + error);
							return;
						}
						log::info("import", "imgbox gallery " + path + " has " + std::to_string(pages.size()) + " images");
						addFiles(galleryId, pages, linkOnly);
					});
				});
				continue;
			}
			if (isLink(path))
			{
				if (!taken.count(path) && names.insert(path).second)
				{
					fresh.push_back(path);
				}
				continue;
			}
			const std::string key = toLower(displayName(path));
			if (!taken.count(key) && names.insert(key).second)
			{
				fresh.push_back(path);
				if (const auto old = existing.find(key); old != existing.end())
				{
					replaces[path] = old->second;
				}
			}
		}
		const int galleries = int(std::count_if(paths.begin(), paths.end(), [](const std::string &p) { return isImgboxGallery(p); }));
		const int skipped = int(paths.size() - fresh.size()) - galleries;
		if (fresh.empty() && galleries > 0 && skipped == 0)
		{
			return;
		}
		if (fresh.empty())
		{
			toast(paths.size() == 1 ? "“" + displayName(paths.front()) + "” is already in the gallery – skipped" : "All " + std::to_string(paths.size()) + " files are already in the gallery – skipped");
			return;
		}
		auto hosts = linkOnly ? std::vector<std::string>{kLinkHostId} : m_settings.enabledInOrder();
		if (!linkOnly)
		{
			const auto storages = m_settings.activePhotoStorages();
			hosts.insert(hosts.end(), storages.begin(), storages.end());
		}
		ImportOptions opts;
		opts.maxBytes = linkOnly ? std::numeric_limits<int64_t>::max() : m_registry->largestLimit(hosts);
		const bool encrypt = m_settings.encryptPhotos && !linkOnly;
		if (encrypt)
		{
			opts.maxBytes -= 16 * 1024; // room for the picture around the encrypted data
		}
		opts.stripMetadata = m_settings.stripMetadata && !linkOnly;
		const std::string staging = stagingDir();
		m_importing += int(fresh.size());
		auto batch = std::make_shared<ImportBatch>();
		batch->galleryId = galleryId;
		batch->linkOnly = linkOnly;
		batch->encrypt = encrypt;
		batch->hosts = hosts;
		batch->total = int(fresh.size());
		batch->alreadyThere = skipped;
		batch->names = std::move(names);
		m_imports.push_back(batch);
		for (const std::string &path : fresh)
		{
			const std::string id = newUuid();
			if (const auto old = replaces.find(path); old != replaces.end())
			{
				batch->replaces[id] = old->second;
			}
			const std::string display = displayName(path);
			const bool video = isVideoFile(startsWith(path, "content:") ? percentDecode(display) : path);
			m_importPool->submit([=]
			{
				ImportResult r{{}, id, path, {}, {}, {}, false};
				auto finish = [&batch, &r]
				{
					std::lock_guard l(batch->mutex);
					batch->ready.push_back(std::move(r));
				};
				std::string source = path, name = display, downloaded;
				bool isVideo = video;
				if (isLink(path))
				{
					HttpSession http;
					const LinkTarget target = resolveMedia(http, path, id);
					if (!target.error.empty())
					{
						r.p.error = target.error;
						finish();
						return;
					}
					name = target.name;
					isVideo = startsWith(target.type, "video/") || isVideoFile(name);
					if (linkOnly)
					{
						r.mediaUrl = target.url;
					}
					if (linkOnly && isVideo)
					{
						r.ranges = target.ranges;
						r.p.ok = true;
						r.p.originalFilename = name;
						r.p.mime = videoMime(toLower(fileSuffix(name)));
						r.p.sizeBytes = std::max<int64_t>(0, target.size);
						r.p.sha256 = linkChecksum(target.url);
						finish();
						return;
					}
					std::string error;
					downloaded = downloadMedia(http, target, staging, id, error, r.noSpace);
					if (downloaded.empty())
					{
						r.p.error = error;
						finish();
						return;
					}
					source = downloaded;
					if (linkOnly)
					{
						r.rawSha = sha256FileRange(downloaded, 0, fileSize(downloaded));
					}
				}
				makeDirs(staging);
				const DiskClaim room(joinPath(staging, id), sourceSize(source));
				if (!room.ok())
				{
					r.noSpace = true;
					if (!downloaded.empty())
					{
						removeFile(downloaded);
					}
					finish();
					return;
				}
				r.p = isVideo ? prepareVideo(source, name, staging, id) : prepareImage(source, name, staging, id, opts);
				if (!isVideo && !downloaded.empty() && !r.p.ok && r.p.error == "Not a supported image")
				{
					PreparedImage asVideo = prepareVideo(source, name, staging, id);
					if (asVideo.ok)
					{
						r.p = std::move(asVideo);
						isVideo = true;
					}
				}
				if (!downloaded.empty())
				{
					removeFile(downloaded);
				}
				if (isVideo && r.p.ok && !linkOnly)
				{
					r.parts = splitFileParts(id, r.p.stagedPath, kVideoPartSize);
					if (r.parts.empty())
					{
						removeFile(r.p.stagedPath);
						r.p.ok = false;
						r.p.error = "cannot split the video into upload parts";
					}
				}
				finish();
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
				std::vector<std::vector<MediaPart>> videoParts;
				struct Source
				{
					std::string mediaUrl, pageUrl, rawSha;
					bool ranges = false;
				};
				std::map<std::string, Source> links;
				for (ImportResult &r : ready)
				{
					if (r.noSpace)
					{
						log::warn("import", "no room on the disk for " + r.source);
						if (++b.noSpace == 1)
						{
							toast("The disk is almost full, files that do not fit are not added");
						}
						continue;
					}
					if (!r.p.ok)
					{
						b.errors.push_back((isLink(r.source) ? r.source : fileName(r.source)) + ": " + r.p.error);
						continue;
					}
					if (!exists)
					{
						removeFile(r.p.stagedPath);
						continue;
					}
					if (isLink(r.source))
					{
						const auto there = m_db.imagesWithSha(r.p.sha256);
						const bool inGallery = std::any_of(there.begin(), there.end(), [&](const ImageRow &x) { return x.galleryId == b.galleryId; });
						if (inGallery || b.shas.count(r.p.sha256))
						{
							removeFile(r.p.stagedPath);
							++b.alreadyThere;
							continue;
						}
					}
					if (const auto same = b.shas.find(r.p.sha256); same != b.shas.end())
					{
						b.duplicates.push_back(r.p.originalFilename + " = " + same->second + " in this import");
					}
					b.shas.emplace(r.p.sha256, r.p.originalFilename);
					const auto replacing = b.replaces.find(r.id);
					for (const ImageRow &other : m_db.imagesWithSha(r.p.sha256))
					{
						if (replacing != b.replaces.end() && std::find(replacing->second.begin(), replacing->second.end(), other.id) != replacing->second.end())
						{
							continue;
						}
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
					if (b.linkOnly)
					{
						links[row.id] = {r.mediaUrl, r.source, r.rawSha, r.ranges};
					}
					if (isVideoMime(row.mime) && !b.linkOnly)
					{
						videoRows.push_back(std::move(row));
						videoParts.push_back(std::move(r.parts));
					}
					else
					{
						if (b.encrypt && (row.encKey = newPhotoKey()).empty())
						{
							removeFile(row.stagedPath);
							b.errors.push_back(row.originalFilename + ": cannot create an encryption key");
							continue;
						}
						rows.push_back(std::move(row));
					}
					b.converted += r.p.converted;
				}
				m_db.insertImages(rows, b.hosts);
				std::vector<ImageItem> items;
				for (const ImageRow &row : rows)
				{
					ImageItem it;
					it.row = row;
					for (const std::string &hostId : b.hosts)
					{
						ImageHostRow h;
						h.imageId = row.id;
						h.hostId = hostId;
						if (const auto src = links.find(row.id); src != links.end())
						{
							h.status = HostStatus::Ok;
							h.attempts = 1;
							h.imageUrl = src->second.mediaUrl;
							h.pageUrl = src->second.pageUrl;
							if (isVideoMime(row.mime) && row.stagedPath.empty())
							{
								h.extra["ranges"] = src->second.ranges;
							}
							if (!src->second.rawSha.empty() && src->second.rawSha != row.sha256)
							{
								h.variantSha = src->second.rawSha;
								h.extra["full_size"] = true;
							}
							m_db.saveImageHost(h);
						}
						it.hosts.push_back(std::move(h));
					}
					refreshSource(row, it.hosts);
					items.push_back(std::move(it));
					if (b.linkOnly)
					{
						m_queue->onImageComplete(row);
					}
				}
				for (size_t i = 0; i < videoRows.size(); ++i)
				{
					ImageRow &row = videoRows[i];
					m_db.insertVideo(row, std::move(videoParts[i]), m_settings.activeVideoHosts());
					refreshSource(row);
					ImageItem it;
					it.row = row;
					it.hosts = m_db.imageHosts(row.id);
					it.parts = m_db.mediaParts(row.id);
					it.partHosts = m_db.partHostsForImage(row.id);
					items.push_back(std::move(it));
				}
				const int added = int(items.size());
				b.added += added;
				b.videos += int(std::count_if(items.begin(), items.end(), [](const ImageItem &item) { return isVideoMime(item.row.mime); }));
				b.done += int(ready.size());
				m_importing -= int(ready.size());
				std::vector<std::string> old;
				for (const ImageItem &item : items)
				{
					const auto r = b.replaces.find(item.row.id);
					if (r == b.replaces.end())
					{
						continue;
					}
					bool placed = false;
					for (const std::string &oldId : r->second)
					{
						const auto img = m_db.image(oldId);
						if (!img || img->galleryId != b.galleryId)
						{
							continue;
						}
						if (!placed)
						{
							m_db.setImagePosition(item.row.id, img->position);
							placed = true;
						}
						old.push_back(oldId);
						std::vector<StoredCopy> files;
						for (const ImageHostRow &h : m_db.imageHosts(oldId))
						{
							if (StoredCopy c = StorageProvider::copyOf(h.hostId, h.imageUrl, h.extra); h.status == HostStatus::Ok && c.valid())
							{
								files.push_back(std::move(c));
							}
						}
						if (!files.empty())
						{
							deleteFromStorages(files, item.row.id);
						}
					}
				}
				if (!old.empty())
				{
					forgetImages(old);
					b.replaced += int(old.size());
				}
				if (added > 0)
				{
					showImported(b.galleryId, std::move(items));
					m_galleriesDirty = true;
					m_queue->kick();
				}
				if (!old.empty() && (b.galleryId == m_current || virtualView()))
				{
					reloadImages();
					m_viewer.open = m_viewer.open && !m_images.empty();
					m_viewer.index = std::clamp(m_viewer.index, 0, std::max(0, int(m_images.size()) - 1));
				}
			}
			if (b.done < b.total)
			{
				++it;
				continue;
			}
			if (b.galleryId == m_current || virtualView())
			{
				m_imagesDirty = true;
			}
			const int photos = b.added - b.videos;
			std::vector<std::string> kinds;
			if (photos > 0 || b.videos == 0)
			{
				kinds.push_back(Views::mediaCounts(photos, 0));
			}
			if (b.videos > 0)
			{
				kinds.push_back(Views::mediaCounts(0, b.videos));
			}
			std::string msg = "Added " + join(kinds, " and ");
			if (b.linkOnly)
			{
				msg += ", kept at their links (not uploaded)";
			}
			else if (kinds.size() > 1)
			{
				msg += ", uploading"; // photos and videos have different hosts
			}
			else if (b.added > 0)
			{
				const size_t hosts = b.videos > 0 ? m_settings.activeVideoHosts().size() : b.hosts.size();
				msg += ", uploading to " + std::to_string(hosts) + (hosts == 1 ? " host" : " hosts");
			}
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
			if (b.replaced)
			{
				msg += "\nReplaced " + std::to_string(b.replaced) + " with the same name";
			}
			if (b.alreadyThere)
			{
				msg += "\nSkipped " + std::to_string(b.alreadyThere) + " already in the gallery";
			}
			if (b.noSpace)
			{
				msg += "\nNot added, the disk is almost full: " + std::to_string(b.noSpace) + (b.noSpace == 1 ? " file" : " files") + ". Add them again when the running uploads finish and free some room.";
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
			m_imagesDirty = true;
			return;
		}
		if (allMode())
		{
			std::erase_if(items, [](const ImageItem &it) { return isVideoMime(it.row.mime); });
		}
		else if (galleryId != m_current)
		{
			return;
		}
		if (items.empty())
		{
			return;
		}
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
					m_viewer.index = int(i);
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
				c = '_';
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
		reloadImages();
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

	std::vector<std::string> App::galleryImageIds(const std::string &id) const
	{
		std::vector<std::string> ids;
		for (const ImageRow &img : m_db.images(id))
		{
			ids.push_back(img.id);
		}
		return ids;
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

	void App::forgetImages(const std::vector<std::string> &ids)
	{
		const std::string viewing = m_viewer.open && m_viewer.index >= 0 && m_viewer.index < int(m_images.size()) ? m_images[size_t(m_viewer.index)].row.id : std::string();
		if (std::find(ids.begin(), ids.end(), viewing) != ids.end())
		{
			resetVideo();
		}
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
			m_selected.erase(id);
		}
	}

	void App::removeImages(const std::vector<std::string> &ids)
	{
		resetVideo();
		forgetImages(ids);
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
			m.enabled = !(from.size() == 1 && from.count(g.id));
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
		// next to the cache, same disk so finished uploads move by rename
#ifdef SDL_PLATFORM_ANDROID
		return joinPath(m_dataDir, "staging");
#else
		return joinPath(m_cacheDir, "staging");
#endif
	}

	void App::applyUploadPacing()
	{
		m_queue->setPacing(m_settings.uploadsPerHost, m_settings.uploadPauseSec);
		m_queue->setUniqueUploads(m_settings.uniquePhotoUploads, m_settings.uniqueVideoUploads);
		HttpSession::setUploadLimit(int64_t(m_settings.uploadSpeedKBs) * 1024);
	}

	void App::cancelUpload(const std::string &imageId)
	{
		m_queue->cancelImage(imageId);
		m_waitingAt = -1;
		m_lastStats = 0;
		m_galleriesDirty = true;
		refreshImage(imageId);
	}

	void App::cancelAllUploads()
	{
		const int n = m_statPending;
		confirm("Cancel " + std::to_string(n) + (n == 1 ? " upload?" : " uploads?"), "Running uploads stop and the waiting ones leave the queue. Photos and videos stay in the app "
			"with the copies they already have; ones without any copy stay on this computer only. Sync queues them again.", "Cancel uploads", [this]
		{
			m_queue->cancelAll();
			m_waitingAt = -1;
			m_lastStats = 0;
			m_galleriesDirty = true;
			m_imagesDirty = true;
			toast("Uploads cancelled");
		}, true);
	}

	std::string App::downloadImageId(const VideoRestore *restore) const
	{
		for (const auto &[id, r] : m_videoRestores)
		{
			if (r.get() == restore)
			{
				return id;
			}
		}
		return {};
	}

	void App::cancelDownload(const VideoRestore *restore)
	{
		const std::string id = downloadImageId(restore);
		if (id.empty())
		{
			return;
		}
		m_videoRestores[id]->cancelled = true;
		m_videoRestores.erase(id);
		m_videoSourceWaiters.erase(id);
		if (m_downloadVideo == id)
		{
			m_downloadVideo.clear();
		}
	}

	void App::dropQueuedDownload(const std::string &imageId)
	{
		std::erase(m_downloadVideos, imageId);
		m_queue->dropRestore(imageId);
	}

	void App::cancelAllDownloads()
	{
		cancelVideoChecks();
		m_downloadVideos.clear();
		m_queue->dropRestore({});
		std::vector<const VideoRestore *> running = runningDownloads();
		for (const VideoRestore *r : running)
		{
			cancelDownload(r);
		}
		toast("Downloads cancelled");
	}

	std::vector<App::QueuedDownload> App::queuedDownloads(size_t limit) const
	{
		std::vector<QueuedDownload> out;
		for (const std::string &id : m_downloadVideos)
		{
			if (out.size() >= limit)
			{
				return out;
			}
			const auto img = m_db.image(id);
			out.push_back({id, img ? img->originalFilename : id, true});
		}
		for (const ImageRow &img : m_queue->restoreQueue())
		{
			if (out.size() >= limit)
			{
				break;
			}
			out.push_back({img.id, img.originalFilename, false});
		}
		return out;
	}

	const std::vector<WaitingUpload> &App::waitingUploads()
	{
		const double now = SDL_GetTicks() / 1000.0;
		if (m_waitingAt < 0 || now - m_waitingAt > 0.5)
		{
			m_waitingUploads = m_db.waitingUploads(8);
			m_waitingAt = now;
		}
		return m_waitingUploads;
	}

	void App::clearFailedUploads()
	{
		const int n = m_statFailed + m_statWarning;
		confirm("Clear " + std::to_string(n) + (n == 1 ? " failed upload?" : " failed uploads?"), "The app stops trying these copies and removes them from the queue. Images keep their other copies. "
			"Warning: a photo or video part that failed everywhere is then stored on this computer only (and lost if the local copy or cache is deleted). Sync queues them again only for items that have fewer than 2 copies.", "Clear", [this]
		{
			const int cleared = m_db.clearFailed();
			reloadImages();
			m_galleriesDirty = true;
			m_lastStats = 0;
			toast("Cleared " + std::to_string(cleared) + (cleared == 1 ? " failed upload" : " failed uploads"));
		});
	}

	int App::checkVideos(const std::vector<ImageRow> &images, bool download)
	{
		if (m_videoChecks.left == 0)
		{
			m_videoChecks = {};
		}
		int added = 0;
		for (const ImageRow &img : images)
		{
			if (!isVideoMime(img.mime) || !m_videoChecks.ids.insert(img.id).second)
			{
				continue;
			}
			++added;
			++m_videoChecks.left;
			VideoCheckJob check = makeVideoCheck(m_db, *m_loader, img, m_settings.videoHostOn(kVideoHostId), m_registry.get());
			check.download = download;
			m_videoCheckPool->submit([this, alive = m_alive, cancel = m_videoChecks.cancel, loader = m_loader.get(), storages = m_registry.get(), job = std::move(check)]
			{
				if (*cancel)
				{
					return;
				}
				VideoCheckResult result = runVideoCheck(job, *loader, *cancel, {}, {}, storages);
				MainQueue::post([this, alive, cancel, job, result = std::move(result)]
				{
					if (*alive && !*cancel)
					{
						finishVideoCheck(job, result);
					}
				});
			});
		}
		return added;
	}

	void App::cancelVideoChecks()
	{
		*m_videoChecks.cancel = true;
		m_videoCheckPool->clearPending();
		m_videoChecks = {};
	}

	void App::finishVideoCheck(const VideoCheckJob &job, const VideoCheckResult &result)
	{
		VideoChecks &c = m_videoChecks;
		const std::string &id = job.image.id;
		--c.left;
		++c.videos;
		c.ids.erase(id);
		c.gone += int(result.gone.size()) + int(result.storedGone.size());
		c.requeued += (canRestoreParts(job, result) ? int(result.gone.size()) : 0) + int(result.storedGone.size());
		c.unknown += result.unknown;
		c.hostDown = result.hostDown ? c.hostDown + 1 : result.present.empty() && result.storedPresent.empty() ? c.hostDown : 0;
		for (const auto &p : result.gone)
		{
			log::fail("sync", "media=\"" + job.image.originalFilename + "\" id=" + id + " phase=verify part=" + p.partId + " error=" + p.problem + " url=" + p.url);
		}
		if (result.posterAdded)
		{
			++c.posters;
			retryTexture(id, 256);
			retryTexture(id, 512);
		}
		else if (!result.posterError.empty())
		{
			++c.posterErrors;
			log::warn("sync", "no thumbnail for " + job.image.originalFilename + ": " + result.posterError);
		}
		if (applyVideoCheck(m_db, job, result))
		{
			refreshImage(id);
			m_galleriesDirty = true;
			m_lastStats = 0;
			m_queue->kick();
		}
		if (canDownload(job, result) && std::find(m_downloadVideos.begin(), m_downloadVideos.end(), id) == m_downloadVideos.end())
		{
			++c.downloads;
			m_downloadVideos.push_back(id);
			pumpVideoDownloads();
		}
		if (c.hostDown >= 3)
		{
			cancelVideoChecks();
			toast("The video host cannot be reached, the check of the videos was stopped. Try it again later.");
			return;
		}
		if (c.left > 0)
		{
			return;
		}
		const int lost = c.gone - c.requeued;
		std::string msg = std::to_string(c.videos) + (c.videos == 1 ? " video checked" : " videos checked");
		msg += c.gone == 0 && c.unknown == 0 ? ": every copy is available" : "";
		if (c.requeued > 0)
		{
			msg += "\n" + std::to_string(c.requeued) + (c.requeued == 1 ? " missing part is" : " missing parts are") + " uploaded again";
		}
		if (lost > 0)
		{
			msg += "\n" + std::to_string(lost) + (lost == 1 ? " part is" : " parts are") + " gone and not stored anywhere else – " + log::failedLogPath();
		}
		if (c.unknown > 0)
		{
			msg += "\n" + std::to_string(c.unknown) + (c.unknown == 1 ? " part" : " parts") + " could not be checked now";
		}
		if (c.downloads > 0)
		{
			msg += "\n" + std::to_string(c.downloads) + (c.downloads == 1 ? " video is" : " videos are") + " downloaded into the cache";
		}
		if (c.posters > 0)
		{
			msg += "\n" + std::to_string(c.posters) + (c.posters == 1 ? " thumbnail" : " thumbnails") + " added";
		}
		if (c.posterErrors > 0)
		{
			msg += "\n" + std::to_string(c.posterErrors) + (c.posterErrors == 1 ? " thumbnail" : " thumbnails") + " could not be made";
		}
		toast(msg);
	}

	void App::syncAll(const std::string &galleryId)
	{
		if (!m_registry || !m_loader || !m_queue)
		{
			return;
		}
		SyncService sync(m_db, *m_registry, *m_loader, *m_queue);
		sync.setPhotoHosts(m_settings.enabledInOrder());
		sync.setCatbox(m_settings.videoHostOn(kVideoHostId));
		if (m_queue->verifyingLeft() == 0)
		{
			m_syncGone = 0;
			m_syncUnknown = 0;
		}
		const SyncReport report = sync.checkAndQueue(galleryId);
		const std::vector<ImageRow> images = galleryId.empty() ? m_db.allImages() : m_db.images(galleryId);
		int64_t totalBytes = 0;
		int missingVideos = 0;
		for (const ImageRow &img : images)
		{
			totalBytes += img.sizeBytes;
			if (!isVideoMime(img.mime))
			{
				m_queue->restoreCache(img);
			}
			else if (!fileExists(m_loader->fullPath(img.sha256)) && (img.stagedPath.empty() || !fileExists(img.stagedPath)))
			{
				++missingVideos;
			}
		}
		const int64_t limit = int64_t(m_settings.cacheLimitMb) * 1024 * 1024;
		const bool tooSmall = m_settings.videoCache && missingVideos > 0 && totalBytes > limit;
		checkVideos(images, m_settings.videoCache && !tooSmall);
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
		if (!offerStorageUpload(images) && tooSmall)
		{
			confirm("Cache too small for the videos", "Everything together needs " + formatSize(totalBytes) + ", the cache limit is " + formatSize(limit) + ". "
				"The videos are only checked now, not downloaded. Raise the limit in Settings → Storage and run Sync again, or turn off keeping videos in the cache.",
				"Open storage settings", [this] { openDialogByName("settings:storage"); }, false);
		}
	}

	void App::setImageHostEnabled(const std::string &hostId, bool enabled)
	{
		if (!m_registry->photoHost(hostId))
		{
			return;
		}
		if (!m_settings.setHostEnabled(hostId, enabled))
		{
			toast("At least " + std::to_string(Settings::kMinHosts) + " image hosts must stay enabled");
			return;
		}
		const int queued = m_db.setImageHostEnabled(hostId, enabled);
		m_galleriesDirty = m_imagesDirty = true;
		m_lastStats = 0;
		m_queue->kick();
		if (queued > 0)
		{
			toast(std::to_string(queued) + (queued == 1 ? " photo is" : " photos are") + " being uploaded to " + hostName(hostId));
		}
	}

	void App::setVideoHostEnabled(const std::string &hostId, bool enabled)
	{
		if (!m_settings.setVideoHostEnabled(hostId, enabled))
		{
			toast("At least 1 video host must stay enabled. Your own storage counts only after its access data is saved.");
			return;
		}
		applyHosts();
		if (enabled && hostId == kVideoHostId)
		{
			toast("Run Sync to upload the videos missing on Catbox");
		}
	}

	void App::applyHosts(bool sources)
	{
		setStorageKeys();
		m_queue->setEncryptStorages(m_settings.encryptPhotos);
		ImageItem::videoHosts = m_settings.activeVideoHosts();
		int dropped = 0;
		const auto photoStorages = m_settings.activePhotoStorages();
		for (const std::string id : {kB2HostId, kBunnyHostId})
		{
			dropped += std::find(photoStorages.begin(), photoStorages.end(), id) != photoStorages.end() ? 0 : m_db.dropOpenCopies(id, false);
			dropped += m_settings.videoHostOn(id) ? 0 : m_db.dropOpenCopies(id, true);
		}
		dropped += m_settings.videoHostOn(kVideoHostId) ? 0 : m_db.dropOpenParts("Catbox is switched off");
		if (dropped > 0)
		{
			m_queue->recheckStaged();
		}
		if (sources)
		{
			refreshAllSources();
		}
		m_galleriesDirty = m_imagesDirty = true;
		m_lastStats = 0;
		m_queue->kick();
	}

	void App::setEncryption(bool on)
	{
		m_settings.encryptPhotos = on;
		m_settings.save();
		m_queue->setEncryptStorages(on);
	}

	void App::setStorageKeys()
	{
		m_registry->b2()->setKey(m_settings.b2KeyId, m_settings.b2Key);
		m_registry->bunny()->setKey(m_settings.bunnyZone, m_settings.bunnyHost, m_settings.bunnyKey);
	}

	void App::setStoragePhotos(const std::string &id, bool on)
	{
		std::erase(m_settings.storagePhotos, id);
		if (on)
		{
			m_settings.storagePhotos.push_back(id);
		}
		m_settings.save();
		applyHosts();
	}

	void App::testStorage(const std::string &id)
	{
		m_settings.save();
		applyHosts();
		StorageStatus &status = m_storageStatus[id];
		status = {};
		if (!m_settings.storageReady(id))
		{
			return;
		}
		status.text = "Checking the access…";
		m_preparePool->submit([this, alive = m_alive, id, storage = m_registry->storage(id)]
		{
			std::string name, error;
			try
			{
				name = storage->check();
			}
			catch (const HostError &e)
			{
				error = e.message();
			}
			MainQueue::post([this, alive, id, name, error]
			{
				if (!*alive)
				{
					return;
				}
				StorageStatus &now = m_storageStatus[id];
				now.ok = error.empty();
				HostHealth &health = m_hostHealth[id];
				health.state = now.ok ? HostHealth::State::Live : HostHealth::State::Down;
				health.detail = error;
				health.at = nowMs();
				now.failed = !error.empty();
				now.text = error.empty() ? "Connected to “" + name + "”. Run Sync to upload what is already in the library." : "Does not work: " + error;
				m_queue->kick();
			});
		});
	}

	bool App::offerStorageUpload(const std::vector<ImageRow> &images)
	{
		struct Plan
		{
			std::string hostId;
			bool photos = false, videos = false;
			int64_t stored = 0, bytes = 0;
			int files = 0;
		};
		std::vector<Plan> plans;
		const auto photoStorages = m_settings.activePhotoStorages();
		for (const std::string id : {kB2HostId, kBunnyHostId})
		{
			Plan p;
			p.hostId = id;
			p.photos = std::find(photoStorages.begin(), photoStorages.end(), id) != photoStorages.end();
			p.videos = m_settings.videoHostOn(id);
			if (p.photos || p.videos)
			{
				plans.push_back(p);
			}
		}
		if (plans.empty())
		{
			return false;
		}
		std::map<std::string, std::vector<ImageHostRow>> hosts;
		for (ImageHostRow &h : m_db.allImageHosts())
		{
			for (Plan &p : plans)
			{
				p.stored += h.status == HostStatus::Ok ? (p.hostId == h.hostId ? StorageProvider::copyOf(h.hostId, h.imageUrl, h.extra).size : 0) : 0;
			}
			hosts[h.imageId].push_back(std::move(h));
		}
		std::vector<std::pair<std::string, std::string>> jobs;
		int unavailable = 0;
		int64_t remoteBytes = 0;
		for (const ImageRow &img : images)
		{
			const bool video = isVideoMime(img.mime);
			const auto &own = hosts[img.id];
			if (std::any_of(own.begin(), own.end(), [](const ImageHostRow &h) { return h.hostId == kLinkHostId; }))
			{
				continue;
			}
			std::vector<Plan *> missing;
			for (Plan &p : plans)
			{
				if ((video ? p.videos : p.photos) && std::none_of(own.begin(), own.end(), [&p](const ImageHostRow &h) { return h.hostId == p.hostId && h.status != HostStatus::Failed && h.status != HostStatus::Skipped; }))
				{
					missing.push_back(&p);
				}
			}
			if (missing.empty())
			{
				continue;
			}
			if (video && (img.stagedPath.empty() || !fileExists(img.stagedPath)) && !fileExists(m_loader->fullPath(img.sha256)))
			{
				const auto parts = m_db.mediaParts(img.id);
				const auto links = m_db.partHostsForImage(img.id);
				const auto ok = std::count_if(links.begin(), links.end(), [](const PartHostRow &h) { return h.status == HostStatus::Ok && !h.url.empty(); });
				if ((parts.empty() || ok != std::ptrdiff_t(parts.size())) && !storedCopy(own).valid())
				{
					++unavailable;
					log::warn("storage", img.originalFilename + " is not on this computer and not complete on any host, it cannot be copied");
					continue;
				}
				remoteBytes += img.sizeBytes * int64_t(missing.size());
			}
			for (Plan *p : missing)
			{
				jobs.emplace_back(img.id, p->hostId);
				++p->files;
				p->bytes += img.sizeBytes;
			}
		}
		if (jobs.empty())
		{
			return false;
		}
		std::string body;
		for (const Plan &p : plans)
		{
			if (p.files == 0)
			{
				continue;
			}
			char price[32];
			std::snprintf(price, sizeof price, "%.2f", m_registry->storage(p.hostId)->monthlyPrice(p.stored + p.bytes));
			body += hostName(p.hostId) + ": " + std::to_string(p.files) + (p.files == 1 ? " file" : " files") + " missing (" + formatSize(p.bytes) + "). With " + formatSize(p.stored + p.bytes) + " stored it costs about $" + price + " a month. ";
		}
		if (remoteBytes > 0)
		{
			body += formatSize(remoteBytes) + " is not on this computer and is read from the other hosts piece by piece. ";
		}
		if (unavailable > 0)
		{
			body += std::to_string(unavailable) + (unavailable == 1 ? " more video" : " more videos") + " cannot be sent: not on this computer and not complete on any host. ";
		}
		body += m_settings.encryptPhotos ? "Everything is encrypted before it is sent." : "Encryption is OFF: the storage can see the content. Turn it on in Settings first if you do not want that.";
		confirm("Upload to your storage?", body, "Upload", [this, jobs]
		{
			for (const auto &[id, hostId] : jobs)
			{
				m_db.ensureImageHost(id, hostId);
				for (ImageHostRow h : m_db.imageHosts(id))
				{
					if (h.hostId == hostId && h.status != HostStatus::Ok && h.status != HostStatus::Uploading)
					{
						h.status = HostStatus::Pending;
						h.error.clear();
						h.attempts = 0;
						h.nextAttemptAt = 0;
						m_db.saveImageHost(h);
					}
				}
			}
			reloadImages();
			m_galleriesDirty = true;
			m_lastStats = 0;
			m_queue->kick();
		}, false);
		return true;
	}

	void App::confirmRemoval(const std::string &title, const std::string &body, const std::string &label, const std::vector<std::string> &ids, std::function<void()> fn)
	{
		std::vector<StoredCopy> files;
		std::set<std::string> names;
		int64_t bytes = 0;
		for (const std::string &id : ids)
		{
			for (const ImageHostRow &h : m_db.imageHosts(id))
			{
				if (StoredCopy c = storedCopy({h}); c.valid())
				{
					bytes += c.size;
					names.insert(hostName(h.hostId));
					files.push_back(std::move(c));
				}
			}
		}
		const std::string option = files.empty() ? std::string() : "Delete from " + join({names.begin(), names.end()}, " and ") + " too (" + formatSize(bytes) + ")";
		confirm(title, body, label, [this, files, fn = std::move(fn)]
		{
			if (m_dialog.option)
			{
				deleteFromStorages(files);
			}
			fn();
		});
		m_dialog.optionLabel = option;
		m_dialog.option = !option.empty();
	}

	void App::deleteFromStorages(const std::vector<StoredCopy> &files, const std::string &after)
	{
		for (const StoredCopy &c : files)
		{
			m_trash.push_back({c, after});
		}
		drainTrash();
	}

	void App::saveTrash() const
	{
		const std::string path = joinPath(m_dataDir, "storage-delete.json");
		if (m_trash.empty())
		{
			removeFile(path);
			return;
		}
		Json list = Json::array();
		for (const Trash &f : m_trash)
		{
			list.push_back({{"host", f.copy.hostId}, {"name", f.copy.name}, {"id", f.copy.fileId}, {"after", f.after}});
		}
		const std::string text = list.dump();
		if (!writeFileAtomic(path, text.data(), text.size(), true))
		{
			log::warn("storage", "cannot store the list of files to delete");
		}
	}

	void App::drainTrash()
	{
		saveTrash();
		std::vector<StoredCopy> ready;
		for (const Trash &f : m_trash)
		{
			if (m_settings.storageReady(f.copy.hostId) && (f.after.empty() || UploadQueue::replacementStored(m_db, f.after, f.copy.hostId)))
			{
				ready.push_back(f.copy);
			}
		}
		if (ready.empty() || m_trashBusy)
		{
			return;
		}
		m_trashBusy = true;
		m_preparePool->submit([this, alive = m_alive, registry = m_registry.get(), ready]
		{
			std::set<std::string> gone, down;
			std::string error;
			for (const StoredCopy &c : ready)
			{
				StorageProvider *storage = registry->storage(c.hostId);
				if (!storage || down.count(c.hostId))
				{
					continue;
				}
				if (storage->remove(c, &error))
				{
					gone.insert(c.fileId);
				}
				else
				{
					down.insert(c.hostId);
				}
			}
			MainQueue::post([this, alive, gone, error]
			{
				if (!*alive)
				{
					return;
				}
				m_trashBusy = false;
				std::erase_if(m_trash, [&](const Trash &f) { return gone.count(f.copy.fileId) > 0; });
				saveTrash();
				if (!error.empty())
				{
					log::fail("storage", "files wait for deletion: " + error);
					toast("Some files could not be deleted from your storage, the app tries it again after a restart: " + error);
					return;
				}
				log::info("storage", "deleted " + std::to_string(gone.size()) + " files");
				toast("Deleted from your storage: " + std::to_string(gone.size()) + (gone.size() == 1 ? " file" : " files"));
				drainTrash();
			});
		});
	}

	std::vector<StoredCopy> App::storedCopies(const std::vector<ImageHostRow> &hosts) const
	{
		std::vector<StoredCopy> out = StorageProvider::copies(hosts);
		std::erase_if(out, [this](const StoredCopy &c) { return !m_settings.storageReady(c.hostId); });
		return out;
	}

	StoredCopy App::storedCopy(const std::vector<ImageHostRow> &hosts) const
	{
		const auto all = storedCopies(hosts);
		return all.empty() ? StoredCopy{} : all.front();
	}

	void App::copiesGone(const ImageRow &img, const std::vector<GoneCopy> &gone)
	{
		int n = 0;
		for (ImageHostRow h : m_db.imageHosts(img.id))
		{
			const auto it = std::find_if(gone.begin(), gone.end(), [&](const GoneCopy &g) { return g.hostId == h.hostId && g.url == h.imageUrl; });
			if (it == gone.end() || h.status != HostStatus::Ok)
			{
				continue;
			}
			const bool enabled = isStorageHost(h.hostId) ? m_settings.storageWanted(h.hostId, false) && m_settings.storageReady(h.hostId) : std::find(m_settings.enabledHosts.begin(), m_settings.enabledHosts.end(), h.hostId) != m_settings.enabledHosts.end();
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
			return;
		}
		std::vector<std::string> ids;
		for (const auto &it : m_images)
		{
			ids.push_back(it.row.id);
		}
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
		const std::vector<std::string> stored = m_db.storedHosts(galleryId);
		for (const auto &gh : m_db.galleryHosts(galleryId))
		{
			if (!gh.galleryUrl.empty() && std::find(stored.begin(), stored.end(), gh.hostId) != stored.end())
			{
				out.emplace_back(hostName(gh.hostId), gh.galleryUrl);
			}
		}
		return out;
	}

	std::string App::imageCode(const ImageItem &it, const std::string &format) const
	{
		if (isVideoMime(it.row.mime) && !it.linkOnly())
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
		for (const auto &hostId : hostsInOrder())
		{
			for (const auto &h : it.hosts)
			{
				if (h.hostId != hostId || isStorageHost(hostId) || h.status != HostStatus::Ok)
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
		Json data = m_db.exportData(secrets, &images);
		data["settings"] = m_settings.portable(secrets);
		const std::string s = data.dump(2);
		if (!writeFileAtomic(path, s.data(), s.size(), secrets))
		{
			*message = "Cannot write " + path;
			return false;
		}
		*message = "Exported " + std::to_string(data["galleries"].size()) + " galleries with " + std::to_string(images) + " images and the settings";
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
		if (data.contains("settings") && data["settings"].is_object() && !data["settings"].empty())
		{
			offerSettings(data["settings"]);
		}
		return true;
	}

	void App::offerSettings(const Json &settings)
	{
		std::vector<std::string> access;
		for (const auto &[id, key] : std::vector<std::pair<std::string, const char *>>{{kB2HostId, "b2Key"}, {kBunnyHostId, "bunnyKey"}})
		{
			if (settings.contains(key))
			{
				access.push_back(hostName(id));
			}
		}
		std::string body = "The galleries are imported. The file also has the settings of the app it comes from: hosts, encryption, uploads, cache size and appearance. They replace the settings on this device.";
		if (!access.empty())
		{
			body += " It also has the access data of " + join(access, " and ") + ", new uploads would go to that storage.";
		}
		confirm("Use the settings from the file too?", body + " Do this only with your own file.", "Use settings", [this, settings] { applySettings(settings); }, false);
	}

	void App::applySettings(const Json &settings)
	{
		const auto before = m_settings.enabledHosts;
		if (!m_settings.applyPortable(settings))
		{
			toast("The settings could not be used or saved");
			return;
		}
		const auto &now = m_settings.enabledHosts;
		for (const std::string &id : m_registry->photoHostIds())
		{
			const bool was = std::find(before.begin(), before.end(), id) != before.end(), on = std::find(now.begin(), now.end(), id) != now.end();
			if (was != on)
			{
				m_db.setImageHostEnabled(id, on);
			}
		}
		m_registry->setRating(m_settings.adultContent ? ContentRating::Adult : ContentRating::Family);
		m_loader->setLimit(int64_t(m_settings.cacheLimitMb) * 1024 * 1024);
		m_storageStatus.clear();
		applyUploadPacing();
		applyHosts();
		reloadGalleries();
		reloadImages();
		toast("Settings from the file are in use");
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

	void App::openAddLinks(const std::string &galleryId, std::vector<std::string> links)
	{
		m_dialog.targetId = galleryId;
		m_dialog.text.clear();
		m_dialog.links = std::move(links);
		m_dialog.linkOnly = false;
		openDialog(Dialog::AddLinks);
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

	namespace
	{
		std::string originalName(const ImageRow &img)
		{
			const bool video = isVideoMime(img.mime);
			std::string ext;
			if (video)
			{
				ext = toLower(fileSuffix(img.originalFilename));
			}
			else if (img.mime == "image/jpeg")
			{
				ext = "jpg";
			}
			else
			{
				ext = split(img.mime, '/').back();
			}
			if (ext.empty())
			{
				ext = video ? "video" : "img";
			}
			std::string base = fileBaseName(img.originalFilename);
			if (base.empty())
			{
				base = img.id;
			}
			return base + "." + ext;
		}

		std::string folderName(const std::string &name)
		{
			std::string out;
			for (char c : name)
			{
				out += std::string_view("/\\:*?\"<>|").find(c) != std::string_view::npos || uint8_t(c) < 0x20 ? '_' : c;
			}
			while (!out.empty() && (out.back() == ' ' || out.back() == '.'))
			{
				out.pop_back();
			}
			while (!out.empty() && (out.front() == ' ' || out.front() == '.'))
			{
				out.erase(out.begin());
			}
			return out.empty() ? std::string("Gallery") : out;
		}

#ifdef SDL_PLATFORM_ANDROID
		jstring javaString(JNIEnv *env, const std::string &s)
		{
			std::u16string u;
			for (uint32_t cp : utf8Decode(s))
			{
				if (cp >= 0x10000)
				{
					cp -= 0x10000;
					u += char16_t(0xd800 + (cp >> 10));
					u += char16_t(0xdc00 + (cp & 0x3ff));
				}
				else
				{
					u += char16_t(cp);
				}
			}
			return env->NewString(reinterpret_cast<const jchar *>(u.data()), jsize(u.size()));
		}
#endif

		bool saveToDownloads(const std::string &source, const std::string &folder, const std::string &name, const std::string &mime)
		{
#ifdef SDL_PLATFORM_ANDROID
			auto *env = static_cast<JNIEnv *>(SDL_GetAndroidJNIEnv());
			auto activity = static_cast<jobject>(SDL_GetAndroidActivity());
			if (!env || !activity)
			{
				return false;
			}
			bool ok = false;
			jclass cls = env->GetObjectClass(activity);
			const jmethodID m = env->GetStaticMethodID(cls, "saveToDownloads", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)Z");
			if (m)
			{
				jstring a = javaString(env, source), b = javaString(env, folder), c = javaString(env, name), d = javaString(env, mime);
				ok = env->CallStaticBooleanMethod(cls, m, a, b, c, d);
				env->DeleteLocalRef(a);
				env->DeleteLocalRef(b);
				env->DeleteLocalRef(c);
				env->DeleteLocalRef(d);
			}
			if (env->ExceptionCheck())
			{
				env->ExceptionClear();
				ok = false;
			}
			env->DeleteLocalRef(cls);
			env->DeleteLocalRef(activity);
			return ok;
#else
			(void)mime;
			const char *downloads = SDL_GetUserFolder(SDL_FOLDER_DOWNLOADS);
			const char *home = SDL_GetUserFolder(SDL_FOLDER_HOME);
			std::string dir = downloads ? downloads : home ? joinPath(home, "Downloads") : std::string(".");
			if (!folder.empty())
			{
				dir = joinPath(dir, folder);
			}
			if (!makeDirs(dir))
			{
				return false;
			}
			std::string target = joinPath(dir, name);
			const std::string base = fileBaseName(name), ext = fileSuffix(name);
			for (int i = 2; fileExists(target); ++i)
			{
				target = joinPath(dir, base + " (" + std::to_string(i) + ")" + (ext.empty() ? "" : "." + ext));
			}
			return copySourceFile(source, target);
#endif
		}
	}

	void App::downloadImages(std::vector<std::string> imageIds, const std::string &folder)
	{
		if (imageIds.empty())
		{
			toast("Nothing to download");
			return;
		}
		auto job = std::make_shared<DownloadJob>();
		job->ids = std::move(imageIds);
		job->folder = folder.empty() ? std::string() : folderName(folder);
		if (job->ids.size() > 1)
		{
			toast("Downloading " + std::to_string(job->ids.size()) + " files…");
		}
		downloadNext(job);
	}

	void App::downloadGallery(const std::string &galleryId)
	{
		std::vector<std::string> ids;
		for (const ImageRow &img : m_db.images(galleryId))
		{
			ids.push_back(img.id);
		}
		std::string name;
		for (const GalleryRow &g : m_galleries)
		{
			if (g.id == galleryId)
			{
				name = g.name;
			}
		}
		downloadImages(std::move(ids), name.empty() ? std::string("Gallery") : name);
	}

	void App::downloadNext(std::shared_ptr<DownloadJob> job)
	{
		std::optional<ImageRow> img;
		while (!img && job->next < job->ids.size())
		{
			img = m_db.image(job->ids[job->next++]);
		}
		if (!img)
		{
			const int n = int(job->ids.size());
			const std::string where = job->folder.empty() ? "Downloads" : "Downloads/" + job->folder;
			if (job->ok == n)
			{
				toast(n == 1 ? "Saved to " + where : "Saved " + std::to_string(n) + " files to " + where);
			}
			else
			{
				toast("Saved " + std::to_string(job->ok) + " of " + std::to_string(n) + " to " + where + " · the rest is not available right now");
			}
			return;
		}
		auto alive = m_alive;
		const std::string name = originalName(*img), mime = img->mime, folder = job->folder;
		auto finish = [this, job, alive](bool ok)
		{
			MainQueue::post([this, job, alive, ok]
			{
				if (*alive)
				{
					job->ok += ok ? 1 : 0;
					downloadNext(job);
				}
			});
		};
		if (isVideoMime(img->mime))
		{
			requestVideoSource(img->id, [this, name, mime, folder, finish](std::string source, std::string)
			{
				if (source.empty())
				{
					finish(false);
					return;
				}
				m_preparePool->submit([source, name, mime, folder, finish]
				{
					const bool ok = saveToDownloads(source, folder, name, mime);
					if (endsWith(source, ".download"))
					{
						removeFile(source);
					}
					finish(ok);
				});
			});
			return;
		}
		ImageLoader *loader = m_loader.get();
		const std::string temp = joinPath(stagingDir(), img->id + ".save");
		m_preparePool->submit([loader, id = img->id, temp, name, mime, folder, finish]
		{
			std::string err;
			const Bytes b = loader->originalBytes(id, &err);
			const bool ok = !b.empty() && writeFileAtomic(temp, b) && saveToDownloads(temp, folder, name, mime);
			removeFile(temp);
			finish(ok);
		});
	}

	void App::chooseSaveOriginal(const std::string &imageId)
	{
		const auto img = m_db.image(imageId);
		if (!img)
		{
			return;
		}
		const bool video = isVideoMime(img->mime);
		const std::string name = joinPath(m_settings.lastDir, originalName(*img));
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
						bool ok = copyFile(source, target);
						if (endsWith(source, ".download"))
						{
							removeFile(source);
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
				m_texUploads.push_back({key, std::move(bmp)});
			});
		};
		startLoad();
		return &e;
	}

	void App::uploadTextures()
	{
		if (m_texUploads.empty())
		{
			return;
		}
		std::stable_partition(m_texUploads.begin(), m_texUploads.end(), [](const TexUpload &u) { return endsWith(u.key, ":0"); });
		const uint64_t start = SDL_GetTicksNS();
		const uint64_t budget = 3'000'000;
		bool any = false;
		while (!m_texUploads.empty() && (!any || SDL_GetTicksNS() - start < budget))
		{
			TexUpload &u = m_texUploads.front();
			auto it = m_textures.find(u.key);
			if (it == m_textures.end())
			{
				if (u.tex)
				{
					SDL_DestroyTexture(u.tex);
				}
				m_texUploads.pop_front();
				continue;
			}
			TexEntry &t = it->second;
			if (!u.tex)
			{
				u.tex = SDL_CreateTexture(m_renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, u.bmp.w, u.bmp.h);
				if (!u.tex)
				{
					t.loading = false;
					t.error = SDL_GetError();
					m_texUploads.pop_front();
					continue;
				}
				SDL_SetTextureBlendMode(u.tex, SDL_BLENDMODE_BLEND);
				SDL_SetTextureScaleMode(u.tex, SDL_SCALEMODE_LINEAR);
			}
			const int rows = std::max(16, (2 << 20) / (u.bmp.w * 4));
			while (u.row < u.bmp.h && (!any || SDL_GetTicksNS() - start < budget))
			{
				const SDL_Rect r{0, u.row, u.bmp.w, std::min(rows, u.bmp.h - u.row)};
				SDL_UpdateTexture(u.tex, &r, u.bmp.rgba.data() + size_t(u.row) * u.bmp.w * 4, u.bmp.w * 4);
				u.row += r.h;
				any = true;
			}
			if (u.row < u.bmp.h)
			{
				break;
			}
			t.loading = false;
			t.tex = u.tex;
			t.w = u.bmp.w;
			t.h = u.bmp.h;
			m_texUploads.pop_front();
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
		m_refreshed = true;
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
				const bool onCatbox = !parts.empty() && std::all_of(parts.begin(), parts.end(), [&](const MediaPart &p) { return std::any_of(links.begin(), links.end(), [&](const PartHostRow &h)
					{ return h.partId == p.id && h.hostId == kVideoHostId && h.status == HostStatus::Ok && !h.url.empty(); }); });
				if (!onCatbox && !staged && !storedCopy(hosts[img.id]).valid())
				{
					sets.keep.insert(img.sha256);
				}
				continue;
			}
			sets.photos.insert(img.sha256);
			bool exactOnHost = false;
			for (const ImageHostRow &h : hosts[img.id])
			{
				if (h.status != HostStatus::Ok || h.imageUrl.empty() || (isStorageHost(h.hostId) && !m_settings.storageReady(h.hostId)))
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
				sets.keep.insert(img.sha256); // no host has these bytes, deleting would lose the original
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
		m_dialog.optionLabel.clear();
		m_dialog.option = false;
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
		confirm("Uploads still in progress", m_importing > 0 ? std::to_string(m_importing) + " files are still being prepared and would be lost. " + std::to_string(pending) + " uploads are pending. Quit anyway?"
			: std::to_string(pending) + " uploads haven't finished yet. They will continue the next time you open " + kAppName + ". Quit anyway?", "Quit", [this] { m_quit = true; });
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
			const std::string gid = createGallery(name);
			addFiles(gid, files);
			return;
		}
		const std::string gid = existing->id;
		selectGallery(gid);
		addFiles(gid, files);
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
		if (cancelDownloads)
		{
			for (auto &[id, restore] : m_videoRestores)
			{
				restore->cancelled = true;
			}
			m_videoRestores.clear();
			m_videoSourceWaiters.clear();
		}
		if (m_videoPlayer)
		{
			m_videoPlayer->close();
			m_videoPlayer.reset();
		}
		if (!m_videoTempFile.empty())
		{
			removeFile(m_videoTempFile);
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
		VideoJob job;
		if (auto img = m_db.image(imageId))
		{
			job.image = *img;
			job.parts = m_db.mediaParts(imageId);
			job.links = m_db.partHostsForImage(imageId);
			job.cachedPath = videoDownloadPath(*img);
			for (const StoredCopy &c : storedCopies(m_db.imageHosts(imageId)))
			{
				job.stored.emplace_back(c, m_registry->storage(c.hostId));
			}
			for (const ImageHostRow &h : m_db.imageHosts(imageId))
			{
				if (h.hostId == kLinkHostId && h.status == HostStatus::Ok)
				{
					job.sourceUrl = h.imageUrl;
				}
			}
			restore->name = img->originalFilename;
		}
		auto alive = m_alive;
		m_preparePool->submit([=, this]
		{
			std::string error;
			std::string source = videoSource(job, &error, *restore);
			MainQueue::post([=, this]() mutable
			{
				if (!*alive)
				{
					return;
				}
				auto current = m_videoRestores.find(imageId);
				if (current == m_videoRestores.end() || current->second != restore)
				{
					return;
				}
				restore->finishedAt = SDL_GetTicks() / 1000.0;
				restore->state = source.empty() ? VideoRestore::State::Failed : VideoRestore::State::Done;
				restore->error = error;
				if (!source.empty() && restore->downloading())
				{
					retryTexture(imageId, 256);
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
			clearCache(CacheKind::Videos);
		}
	}

	std::shared_ptr<MediaSource> App::streamSource(const std::string &imageId, size_t attempt)
	{
		const auto img = m_db.image(imageId);
		if (!img || (!img->stagedPath.empty() && fileExists(img->stagedPath)) || (m_settings.videoCache && fileExists(m_loader->fullPath(img->sha256))))
		{
			return nullptr;
		}
		const auto parts = m_db.mediaParts(imageId);
		const auto links = m_db.partHostsForImage(imageId);
		auto stored = storedCopies(m_db.imageHosts(imageId));
		std::erase_if(stored, [&img](const StoredCopy &c) { return c.size != img->sizeBytes; });
		if (attempt < stored.size())
		{
			const StoredCopy &copy = stored[attempt];
			if (!m_loader->hasPoster(img->sha256))
			{
				m_posterWanted = img->sha256;
			}
			return std::make_shared<RemotePartsSource>(std::vector<RemotePart>{{0, copy.size, {}}}, copy.size, storageFetch(m_registry->storage(copy.hostId), copy));
		}
		if (attempt > stored.size())
		{
			return nullptr;
		}
		std::vector<RemotePart> remote;
		if (parts.empty())
		{
			for (const ImageHostRow &h : m_db.imageHosts(imageId))
			{
				if (h.hostId == kLinkHostId && h.status == HostStatus::Ok && !h.imageUrl.empty() && h.extra.value("ranges", false) && img->sizeBytes > 0)
				{
					remote.push_back({0, img->sizeBytes, h.imageUrl});
				}
			}
			if (remote.empty())
			{
				return nullptr;
			}
		}
		else if (!validPartLayout(parts, img->sizeBytes))
		{
			return nullptr;
		}
		for (const MediaPart &p : parts)
		{
			const auto link = std::find_if(links.begin(), links.end(), [&](const PartHostRow &h) { return h.partId == p.id && h.hostId == kVideoHostId && h.status == HostStatus::Ok && !h.url.empty(); });
			if (link == links.end())
			{
				return nullptr;
			}
			remote.push_back({p.offsetBytes, p.sizeBytes, link->url});
		}
		if (!m_loader->hasPoster(img->sha256))
		{
			m_posterWanted = img->sha256;
		}
		return std::make_shared<RemotePartsSource>(std::move(remote), img->sizeBytes);
	}

	void App::startStream(const std::string &imageId, std::shared_ptr<MediaSource> source, bool play, size_t attempt)
	{
		auto alive = m_alive;
		m_preparePool->submit([this, alive, imageId, source, play, attempt]
		{
			auto player = std::make_shared<std::unique_ptr<VideoPlayer>>(std::make_unique<VideoPlayer>());
			std::string error;
			const bool ok = (*player)->openSource(source, &error);
			if (ok)
			{
				source->prebuffer(3, 8000);
			}
			MainQueue::post([this, alive, imageId, player, ok, error, play, attempt]
			{
				if (!*alive || m_videoImageId != imageId || !m_viewer.open)
				{
					return;
				}
				if (!ok)
				{
					if (auto next = streamSource(imageId, attempt + 1))
					{
						log::warn("video", "streaming failed, trying the next host: " + error);
						startStream(imageId, next, play, attempt + 1);
						return;
					}
					m_videoError = "Cannot stream the video from its host: " + (error.empty() ? std::string("unknown error") : error);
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
				log::info("video", "streaming " + imageId);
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

	void App::pumpVideoDownloads()
	{
		if (!m_downloadVideo.empty() && videoRestoring(m_downloadVideo))
		{
			return;
		}
		m_downloadVideo.clear();
		if (!m_settings.videoCache)
		{
			m_downloadVideos.clear();
			return;
		}
		while (!m_downloadVideos.empty())
		{
			const std::string id = m_downloadVideos.front();
			m_downloadVideos.pop_front();
			const auto img = m_db.image(id);
			if (!img || fileExists(m_loader->fullPath(img->sha256)) || videoRestoring(id))
			{
				continue;
			}
			m_downloadVideo = id;
			requestVideoSource(id, [](std::string, std::string) {});
			return;
		}
	}

	void App::expireVideoRestores()
	{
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
		// an encrypted copy is downloaded first and opened into a second file
		const bool twice = std::any_of(job.stored.begin(), job.stored.end(), [](const auto &c) { return !c.first.key.empty(); });
		makeDirs(parentDir(job.cachedPath));
		const DiskClaim room(job.cachedPath, img.sizeBytes * (twice ? 2 : 1));
		if (!room.ok())
		{
			return fail("The disk is almost full, there is no room for the video (" + formatSize(img.sizeBytes) + ")");
		}
		if (job.parts.empty() && !job.sourceUrl.empty())
		{
			makeDirs(parentDir(job.cachedPath));
			const std::string temp = job.cachedPath + ".link";
			progress.received = 0;
			progress.total = img.sizeBytes;
			progress.part = 1;
			progress.parts = 1;
			HttpSession http;
			const HttpResponse r = http.getToFile(job.sourceUrl, temp, {}, 0, [&progress] { return progress.cancelled.load(); }, [&progress](int64_t got, int64_t) { progress.received = got; });
			if (progress.cancelled.load())
			{
				removeFile(temp);
				return {};
			}
			if (!r.ok())
			{
				removeFile(temp);
				return fail("Downloading the video from its link failed: " + (r.networkFailed() ? r.error : "HTTP " + std::to_string(r.status)));
			}
			const bool unverified = img.sha256 == linkChecksum(job.sourceUrl);
			if (!unverified && sha256FileRange(temp, 0, fileSize(temp)) != img.sha256)
			{
				removeFile(temp);
				return fail("The video at its link has changed or is gone: " + job.sourceUrl);
			}
			std::error_code ec;
			std::filesystem::rename(u8path(temp), u8path(job.cachedPath), ec);
			if (ec)
			{
				removeFile(temp);
				return fail("Cannot store the downloaded video: " + ec.message());
			}
			return job.cachedPath;
		}
		auto fromStorage = [&](const StoredCopy &copy, StorageProvider &storage) -> std::string
		{
			makeDirs(parentDir(job.cachedPath));
			const std::string temp = job.cachedPath + ".stored";
			progress.received = 0;
			progress.total = img.sizeBytes;
			progress.part = 1;
			progress.parts = 1;
			std::string problem;
			const bool ok = storage.download(copy, temp, &problem, [&progress] { return progress.cancelled.load(); }, [&progress](int64_t got, int64_t) { progress.received = got; });
			if (progress.cancelled.load() || !ok)
			{
				removeFile(temp);
				return progress.cancelled.load() ? std::string() : fail("Downloading the video from " + storage.displayName() + " failed: " + problem);
			}
			std::error_code ec;
			if (sha256FileRange(temp, 0, fileSize(temp)) != img.sha256)
			{
				removeFile(temp);
				return fail("The copy of the video on " + storage.displayName() + " is damaged (SHA-256 mismatch)");
			}
			std::filesystem::rename(u8path(temp), u8path(job.cachedPath), ec);
			if (ec)
			{
				removeFile(temp);
				return fail("Cannot store the downloaded video: " + ec.message());
			}
			return job.cachedPath;
		};
		for (const auto &[copy, storage] : job.stored)
		{
			const std::string path = fromStorage(copy, *storage);
			if (!path.empty() || progress.cancelled.load())
			{
				return path;
			}
		}
		if (job.parts.empty())
		{
			return job.stored.empty() ? fail("The video is not on this computer and has no copy on a host") : std::string();
		}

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
		log::info("video", "restored " + std::to_string(job.parts.size()) + " Catbox parts into local cache");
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
		m_viewer.zoomTo = 0;
		m_viewer.panFling = m_viewer.panning = false;
		m_viewer.dragZoom = false;
		m_viewer.tapAt = -1;
		m_viewer.panX = m_viewer.panY = 0;
		m_viewer.slideX = 0;
		m_viewer.sliding = m_viewer.slideAnim = false;
		m_viewer.slideDir = 0;
		m_viewer.uiVisible = true;
		m_viewer.lastMove = SDL_GetTicks() / 1000.0;
		m_viewer.playing = false;
		m_viewer.slideshow = present;
		m_viewer.lastSlide = m_viewer.lastMove;
#ifdef SDL_PLATFORM_ANDROID
		present = true;
		m_viewer.uiVisible = false;
#endif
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
			const int64_t changes = m_db.changeCount();
			if (m_lastStats == 0 || changes != m_statsChanges)
			{
				const StatusCounts c = m_db.statusCounts(UploadQueue::kMinCopies);
				m_statPending = c.pending;
				m_statFailed = c.failed;
				m_statWarning = c.warning;
				m_statsChanges = changes;
			}
			m_lastStats = now;
		}
		if (nowMs() - m_hostsCheckedAt > kHostCheckMs)
		{
			checkHosts(false);
		}
		ui.t = Theme::make(m_settings.darkTheme);
		ui.g.setTextScale(float(m_settings.textScale) / 100.f);

		const bool dialog = m_dialog.kind != Dialog::None;
		if (!dialog && std::find(ui.in.keys.begin(), ui.in.keys.end(), SDLK_F5) != ui.in.keys.end())
		{
			refresh();
		}
		if (m_refreshed)
		{
			m_refreshed = false;
			m_refreshAt = ui.time;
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
			if (ui.in.key(SDLK_V) && ui.in.ctrl() && !m_galleries.empty())
			{
				std::string clip;
				if (char *c = SDL_GetClipboardText())
				{
					clip = c;
					SDL_free(c);
				}
				if (const auto links = findLinks(clip); !links.empty())
				{
					if (currentGallery())
					{
						openAddLinks(m_current, links);
					}
					else
					{
						dropFiles(links);
					}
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
		pumpVideoDownloads();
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
