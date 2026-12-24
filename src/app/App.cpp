#include "app/App.h"
#include "app/Views.h"
#include "core/Log.h"
#include "core/Tasks.h"
#include "core/Util.h"
#include "hosts/Providers.h"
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
	struct ImportResult
	{
		PreparedImage p;
		std::string id, source;
		std::vector<MediaPart> parts; // video upload parts, hashed on the import worker
		std::string mediaUrl, rawSha; // link-only: the file at the link and its checksum (differs when the import converted it)
		bool ranges = false; // link-only video: its server answers byte ranges, it streams
	};

	namespace
	{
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

		// file name a link points at: last path segment, without query and fragment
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
			if (startsWith(path, "content:")) // android: …/document/primary%3ADCIM%2Fphoto.jpg
			{
				display = fileName(percentDecode(path)), display = display.substr(display.find_last_of(':') + 1);
			}
			return display;
		}

		// absolute link for a reference found on a page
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

		// the image pages of a gallery link, imported one by one like page links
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
			std::string url, type, name, error; // url: the file itself, type: content type without parameters
			int64_t size = -1; // -1 = the server did not say
			bool ranges = false; // the server answers byte ranges, a video can stream from it
		};

		// where a link leads without fetching the file: the file itself, or the picture or video a web page shares (og:video, og:image)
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
					// the original file name, when the page shows it on the picture (imgbox: title="photo.jpg")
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
					name += "." + typed; // the suffix tells videos apart and sets their type
				}
				t.name = name;
				return t;
			}
			t.error = "the link opens a web page, not a photo or video";
			return t;
		}

		// the file of a resolved link, in a folder of its own so no staged name can ever be the same file
		std::string downloadMedia(HttpSession &http, const LinkTarget &t, const std::string &dir, const std::string &id, std::string &error)
		{
			const std::string folder = joinPath(dir, "links");
			makeDirs(folder);
			const std::string tmp = joinPath(folder, id);
			const HttpResponse r = http.getToFile(t.url, tmp, {}, 0); // no total limit, big videos take a while; quitting aborts it
			if (!r.ok())
			{
				removeFile(tmp);
				error = r.networkFailed() ? "download failed: " + r.error : "download failed: HTTP " + std::to_string(r.status);
				return {};
			}
			return tmp;
		}

		// stands in for the checksum of a link-only video nobody downloaded: cache and poster names, duplicates of the same link
		std::string linkChecksum(const std::string &url)
		{
			const std::string key = "link:" + url;
			return sha256Hex(reinterpret_cast<const uint8_t *>(key.data()), key.size());
		}
	}

	struct ImportBatch
	{
		std::string galleryId;
		bool linkOnly = false; // kept at the links, nothing uploaded
		std::vector<std::string> hosts;
		int total = 0, done = 0, added = 0, converted = 0; // inserted on the main thread
		int alreadyThere = 0; // skipped, name already in the gallery
		int replaced = 0; // same-named images the new ones took the place of
		std::map<std::string, std::vector<std::string>> replaces; // new image id -> same-named ones removed once it is added
		std::vector<std::string> duplicates; // added, content already in the library
		std::map<std::string, std::string> shas; // sha -> file name
		std::set<std::string> names; // lower-case names, later batches skip them too
		std::vector<std::string> errors;
		std::mutex mutex;
		std::vector<ImportResult> ready; // prepared, waiting for flushImports()
	};

	bool ImageItem::linkOnly() const
	{
		return std::any_of(hosts.begin(), hosts.end(), [](const ImageHostRow &h) { return h.hostId == kLinkHostId; });
	}

	int ImageItem::okHosts() const
	{
		if (isVideoMime(row.mime) && !linkOnly())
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
		if (isVideoMime(row.mime) && !linkOnly()) // a link-only video has its link like a photo has hosts
		{
			const int total = int(parts.size());
			if (total == 0)
			{
				return "failed";
			}
			int ok = 0, failed = 0, uploading = 0, cancelled = 0;
			for (const MediaPart &part : parts)
			{
				bool partOk = false, partFailed = false, partUploading = false, partCancelled = false;
				for (const PartHostRow &h : partHosts)
				{
					if (h.partId != part.id)
					{
						continue;
					}
					partOk = partOk || h.status == HostStatus::Ok;
					partFailed = partFailed || h.status == HostStatus::Failed;
					partUploading = partUploading || h.status == HostStatus::Uploading;
					partCancelled = partCancelled || h.status == HostStatus::Skipped;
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
				else if (partCancelled)
				{
					++cancelled;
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
				return "failed"; // a video lives on one host, a missing part means not stored
			}
			if (cancelled > 0 && ok + failed + cancelled == total)
			{
				return failed > 0 ? "failed" : "cancelled"; // taken out of the queue, Sync queues it again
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
			// 2 copies are the goal: fewer = failed, failed extra host = warning, skipped = fine
			if (ok < std::min(UploadQueue::kMinCopies, total))
			{
				const bool cancelled = failed == 0 && std::any_of(hosts.begin(), hosts.end(), [](const ImageHostRow &h) { return h.status == HostStatus::Skipped && h.error == UploadQueue::kCancelled; });
				return cancelled ? "cancelled" : "failed"; // taken out of the queue by the user is not an error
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
		HttpSession::abortAll(); // running uploads and downloads stop, the worker pools below can join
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
		m_importPool.reset(); // stop workers before the DB and cache go away
		m_preparePool.reset();
		m_queue.reset(); // stop workers before the DB goes away
		m_loader.reset();
	}

	bool App::init(std::string *error)
	{
		makeDirs(m_dataDir);
		m_registry = std::make_unique<ProviderRegistry>();
		m_settings.load(joinPath(m_dataDir, "settings.json"), m_registry->photoHostIds(), m_registry->videoHost() ? std::vector<std::string>{kVideoHostId} : std::vector<std::string>{});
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
				// non-original copy, loaded with its own checksum
				for (ImageHostRow h : m_db.imageHosts(imageId))
				{
					if (h.hostId == hostId && h.variantSha.empty())
					{
						h.variantSha = sha;
						h.extra["full_size"] = true; // same size as the original, preferred over compressed copies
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
		m_preparePool = std::make_unique<ThreadPool>(2, false, true); // CPU heavy, 2 low-priority threads
		// own import workers, big folders must not block restores and saves
		m_importPool = std::make_unique<ThreadPool>(2, false, true);
		m_queue->cachedOriginal = [this](const std::string &sha)
		{
			return m_loader->fullPath(sha);
		};
		m_queue->restoreBest = [this](const std::string &imageId, std::string *error)
		{
			return m_loader->cacheBest(imageId, error); // sync: best resolution only
		};
		m_queue->bestCopy = [this](const std::string &imageId, std::string *error)
		{
			return m_loader->bestCopy(imageId, error);
		};
		m_queue->verifyCopies = [this](const std::string &imageId)
		{
			return m_loader->verifyCopies(imageId); // sync: every host copy is downloaded and checked
		};
		m_queue->onCopiesGone = [this](const ImageRow &img, const std::vector<GoneCopy> &gone)
		{
			copiesGone(img, gone);
		};
		m_queue->onVerifyDone = [this]
		{
			toast(m_syncGone > 0 ? "Sync checked every copy on the hosts: " + std::to_string(m_syncGone) + (m_syncGone == 1 ? " copy was" : " copies were") + " missing and " + (m_syncGone == 1 ? "is" : "are") + " uploaded again"
				: "Sync checked every copy on the hosts: all of them are there");
			m_syncGone = 0;
		};
		m_queue->restoreSource = [this](const std::string &imageId, std::string *error)
		{
			return m_loader->ensureCached(imageId, error); // UploadQueue worker, never the UI thread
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
			};
			if (!img.stagedPath.empty() && fileExists(img.stagedPath))
			{
				if (!isVideoMime(img.mime) || m_settings.videoCache) // video cache off: an uploaded video is only on Catbox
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
#ifdef SDL_PLATFORM_ANDROID
		m_maxTexture = std::min(m_maxTexture, 4096); // a 50 MP photo would take 200 MB and stall the phone, 4096 still holds 4x zoom
#endif
		m_queue->setPaused(m_settings.uploadsPaused);
		applyUploadPacing();
		m_queue->start();
		if (m_db.upgradedFrom() > 0 && m_db.upgradedFrom() < 5)
		{
			// schema v5 dropped Catbox photo copies, re-upload photos below 2 copies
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
		return restoring || !m_downloadVideos.empty() || m_queue->busy() || m_importing > 0 || m_listingFolders > 0 || m_viewer.playing || m_viewer.slideshow
			|| std::any_of(m_textures.begin(), m_textures.end(), [](const auto &kv) { return kv.second.loading; });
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

		// priority: original, re-encoded full-size copies, compressed copies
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
						src.urls.push_back({h.hostId, h.imageUrl, wanted == 0 ? img.sha256 : h.variantSha, wanted < 2});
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
			m_imagesDirty = true; // follows the gallery order, a changed image is refreshed on its own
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
			// all galleries, by file name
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
			// keyed by id + seed, the order survives reloads until reshuffled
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
		}
		if (q != m_shownSearch)
		{
			reloadImages(); // linear scan, fast enough while typing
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
		m_loader->cancelPending(); // drop thumbnails of the previous gallery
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
		const GalleryRow g = m_db.createGallery(n, {}); // remote galleries are made on the first upload to a host
		reloadGalleries();
		selectGallery(g.id);
		return g.id;
	}

	void App::addFiles(const std::string &galleryId, const std::vector<std::string> &paths, bool linkOnly, bool replace)
	{
		if (galleryId.empty() || paths.empty())
		{
			return;
		}
		// names the gallery already has are replaced (or skipped), names it is adding are skipped
		const auto displayName = displayNameOf;
		std::set<std::string> taken;
		std::map<std::string, std::vector<std::string>> existing; // lower-case name -> image ids
		for (const ImageRow &img : m_db.images(galleryId))
		{
			if (replace)
			{
				existing[toLower(img.originalFilename)].push_back(img.id);
			}
			else
			{
				taken.insert(toLower(img.originalFilename));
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
		std::map<std::string, std::vector<std::string>> replaces; // path -> image ids it replaces
		for (const std::string &path : paths)
		{
			if (isImgboxGallery(path))
			{
				// read the gallery off the UI thread, its images come back as a new import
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
				// links: many share a name (image.jpg, ?id=…), only the same link twice is skipped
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
			return; // only gallery links, their images follow
		}
		if (fresh.empty())
		{
			toast(paths.size() == 1 ? "“" + displayName(paths.front()) + "” is already in the gallery – skipped" : "All " + std::to_string(paths.size()) + " files are already in the gallery – skipped");
			return;
		}
		const auto hosts = linkOnly ? std::vector<std::string>{kLinkHostId} : m_settings.enabledInOrder();
		ImportOptions opts;
		// keep the original if any host takes it, compressed copies only when needed for 2 copies
		opts.maxBytes = linkOnly ? std::numeric_limits<int64_t>::max() : m_registry->largestLimit(hosts);
		opts.stripMetadata = m_settings.stripMetadata && !linkOnly; // link-only: the bytes stay those at the link
		const std::string staging = stagingDir();
		m_importing += int(fresh.size());
		auto batch = std::make_shared<ImportBatch>();
		batch->galleryId = galleryId;
		batch->linkOnly = linkOnly;
		batch->hosts = hosts;
		batch->total = int(fresh.size());
		batch->alreadyThere = skipped;
		batch->names = std::move(names);
		m_imports.push_back(batch);
		// inserted in batches, uploads start right away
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
						// nothing is downloaded: the video stays at its link and streams from it when played
						r.ranges = target.ranges;
						r.p.ok = true;
						r.p.originalFilename = name;
						r.p.mime = videoMime(toLower(fileSuffix(name)));
						r.p.sizeBytes = std::max<int64_t>(0, target.size);
						r.p.sha256 = linkChecksum(target.url);
						finish();
						return;
					}
					// otherwise downloaded first, then imported like a file from disk
					std::string error;
					downloaded = downloadMedia(http, target, staging, id, error);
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
				r.p = isVideo ? prepareVideo(source, name, staging, id) : prepareImage(source, name, staging, id, opts);
				if (!isVideo && !downloaded.empty() && !r.p.ok && r.p.error == "Not a supported image")
				{
					// unknown type from the server: maybe a video after all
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
				if (isVideo && r.p.ok && !linkOnly) // link-only videos are not split, nothing is uploaded
				{
					// hashing big videos takes seconds, never on the UI thread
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
				std::vector<std::vector<MediaPart>> videoParts; // parallel to videoRows
				struct Source
				{
					std::string mediaUrl, pageUrl, rawSha;
					bool ranges = false;
				};
				std::map<std::string, Source> links; // link-only: image id -> where it stays
				for (ImportResult &r : ready)
				{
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
						// a link to what this gallery already has: skipped like a file name it already has
						const auto there = m_db.imagesWithSha(r.p.sha256);
						const bool inGallery = std::any_of(there.begin(), there.end(), [&](const ImageRow &x) { return x.galleryId == b.galleryId; });
						if (inGallery || b.shas.count(r.p.sha256))
						{
							removeFile(r.p.stagedPath);
							++b.alreadyThere;
							continue;
						}
					}
					// same bytes already in the library: add, but warn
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
							continue; // the same file again, it takes the old one's place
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
					if (isVideoMime(row.mime) && !b.linkOnly) // link-only videos have no upload parts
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
						if (const auto src = links.find(row.id); src != links.end())
						{
							// the one copy is the link itself, finished at once
							h.status = HostStatus::Ok;
							h.attempts = 1;
							h.imageUrl = src->second.mediaUrl;
							h.pageUrl = src->second.pageUrl; // the link as added, a later add of the same link is skipped
							if (isVideoMime(row.mime) && row.stagedPath.empty())
							{
								h.extra["ranges"] = src->second.ranges; // not downloaded: streams when the server answers ranges
							}
							if (!src->second.rawSha.empty() && src->second.rawSha != row.sha256)
							{
								h.variantSha = src->second.rawSha; // converted on import: the link serves other bytes of the same picture
								h.extra["full_size"] = true;
							}
							m_db.saveImageHost(h);
						}
						it.hosts.push_back(std::move(h)); // otherwise inserted as pending
					}
					refreshSource(row, it.hosts);
					items.push_back(std::move(it));
					if (b.linkOnly)
					{
						m_queue->onImageComplete(row); // nothing to upload: the staged file goes to the cache like after an upload
					}
				}
				for (size_t i = 0; i < videoRows.size(); ++i)
				{
					ImageRow &row = videoRows[i];
					m_db.insertVideo(row, std::move(videoParts[i])); // hashed on the import worker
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
				// added ones take the place of the same-named images, those leave the app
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
							continue; // removed or moved away meanwhile
						}
						if (!placed)
						{
							m_db.setImagePosition(item.row.id, img->position);
							placed = true;
						}
						old.push_back(oldId);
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
				m_imagesDirty = true; // one full reload when the import is done
			}
			std::string msg = "Added " + std::to_string(b.added) + (b.added == 1 ? " image" : " images") + (b.linkOnly ? ", kept at their links (not uploaded)" : ", uploading to " + std::to_string(b.hosts.size()) + " hosts");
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
			m_imagesDirty = true; // filtered by name, normal throttled reload
			return;
		}
		if (allMode())
		{
			std::erase_if(items, [](const ImageItem &it) { return isVideoMime(it.row.mime); }); // all images view shows photos only
		}
		else if (galleryId != m_current)
		{
			return;
		}
		if (items.empty())
		{
			return;
		}
		// append and re-sort, full reloads made big imports stutter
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
					m_viewer.index = int(i); // viewer keeps the same item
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
				c = '_'; // also used for save original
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
		reloadImages(); // name sort may move it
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
		// next to the cache, same disk so finished uploads move by rename
#ifdef SDL_PLATFORM_ANDROID
		return joinPath(m_dataDir, "staging"); // android may clear the cache folder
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
		m_videoRestores[id]->cancelled = true; // the worker stops and keeps its own reference
		m_videoRestores.erase(id);
		m_videoSourceWaiters.erase(id);
		if (m_downloadVideo == id)
		{
			m_downloadVideo.clear(); // download all moves on to the next video
		}
	}

	void App::dropQueuedDownload(const std::string &imageId)
	{
		std::erase(m_downloadVideos, imageId);
		m_queue->dropRestore(imageId);
	}

	void App::cancelAllDownloads()
	{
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

	void App::downloadAll()
	{
		if (!m_loader || !m_queue || m_downloadScanning)
		{
			return;
		}
		// thousands of file checks go to a worker, the UI stays responsive
		m_downloadScanning = true;
		ImageLoader *loader = m_loader.get();
		auto alive = m_alive;
		m_preparePool->submit([this, loader, alive, images = m_db.allImages(), videoCache = m_settings.videoCache]
		{
			std::vector<ImageRow> photos;
			std::vector<std::string> videos;
			int64_t missingBytes = 0, cachedBytes = 0;
			int skippedVideos = 0;
			for (const ImageRow &img : images)
			{
				if (!img.stagedPath.empty() && fileExists(img.stagedPath))
				{
					continue; // local original, nothing to download
				}
				const bool video = isVideoMime(img.mime);
				if (video && !videoCache)
				{
					++skippedVideos;
					continue;
				}
				if (fileExists(loader->fullPath(img.sha256)))
				{
					cachedBytes += img.sizeBytes;
					continue;
				}
				missingBytes += img.sizeBytes;
				if (video)
				{
					videos.push_back(img.id);
				}
				else
				{
					photos.push_back(img);
				}
			}
			MainQueue::post([this, alive, photos = std::move(photos), videos = std::move(videos), missingBytes, cachedBytes, skippedVideos]
			{
				if (!*alive)
				{
					return;
				}
				m_downloadScanning = false;
				startDownloads(photos, videos, missingBytes, cachedBytes, skippedVideos);
			});
		});
	}

	void App::startDownloads(const std::vector<ImageRow> &photos, const std::vector<std::string> &videos, int64_t missingBytes, int64_t cachedBytes, int skippedVideos)
	{
		const std::string videoNote = skippedVideos > 0 ? " · videos are not kept in the cache (Settings → Storage)" : "";
		if (photos.empty() && videos.empty())
		{
			toast("Everything is already in the cache" + videoNote);
			return;
		}
		const int64_t limit = int64_t(m_settings.cacheLimitMb) * 1024 * 1024;
		if (cachedBytes + missingBytes > limit)
		{
			confirm("Cache too small", "Everything together needs " + formatSize(cachedBytes + missingBytes) + ", the cache limit is " + formatSize(limit) + ". "
				"Older files would be pushed out again while downloading. Raise the limit in Settings → Storage.",
				"Open storage settings", [this] { openDialogByName("settings:storage"); }, false);
			return;
		}
		for (const ImageRow &img : photos)
		{
			m_queue->restoreCache(img); // 2 at a time, the rest waits in the backlog
		}
		m_downloadVideos.insert(m_downloadVideos.end(), videos.begin(), videos.end());
		pumpVideoDownloads();
		const int n = int(photos.size()), v = int(videos.size());
		std::string what = n > 0 ? std::to_string(n) + (n == 1 ? " photo" : " photos") : "";
		if (v > 0)
		{
			what += (what.empty() ? "" : " and ") + std::to_string(v) + (v == 1 ? " video" : " videos");
		}
		toast("Downloading " + what + " into the cache (" + formatSize(missingBytes) + ")" + videoNote);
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

	void App::copiesGone(const ImageRow &img, const std::vector<GoneCopy> &gone)
	{
		// deleted on the host: enabled host re-uploads, disabled one stays failed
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
			return; // all images and search results have no own order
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
		// only hosts with a finished copy: an empty gallery (Imgbox next to Catbox-only videos) is no use to share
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

	void App::openAddLinks(const std::string &galleryId, std::vector<std::string> links)
	{
		m_dialog.targetId = galleryId;
		m_dialog.text.clear();
		m_dialog.links = std::move(links);
		m_dialog.linkOnly = false; // keeping media only at the links is chosen every time, never carried over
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
		// file name of a saved original: its own name, extension from the stored type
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

		// gallery name usable as a folder name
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

		/** copies a finished file into the user's Downloads, into folder when given; any thread
		   android: the public Download collection (MediaStore), elsewhere SDL's downloads folder, a taken name gets " (2)" */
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
			img = m_db.image(job->ids[job->next++]); // removed meanwhile: skipped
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
					const bool ok = saveToDownloads(source, folder, name, mime); // large copy off the UI thread
					if (endsWith(source, ".download"))
					{
						removeFile(source); // video cache off, the download was only for this copy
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
						bool ok = copyFile(source, target); // large copy must not block the UI
						if (endsWith(source, ".download"))
						{
							removeFile(source); // video cache off, the download was only for this copy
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
				// loading until uploadTextures() creates the texture
				m_texUploads.push_back({key, std::move(bmp)});
			});
		};
		startLoad();
		return &e;
	}

	void App::uploadTextures()
	{
		// viewer first, then thumbnails, in strips within a time budget (a 4000 px photo is ~48 MB)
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
				m_texUploads.pop_front(); // evicted meanwhile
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
			// ~2 MB a strip, the budget is checked between strips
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
				break; // the rest in the next frames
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
		// drop thumbnails of the cleared items too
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
		// keep recently used, cap thumbnails and full images separately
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

		// forget off-screen errors so they retry later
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
			// listing big folders is slow, done in the background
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
		addFiles(gid, files, false, false); // a folder again: only names the gallery lacks, nothing uploaded twice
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
			// "settings:uploads" opens a tab directly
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
		if (cancelDownloads) // explicit cancel only, navigation leaves restores running
		{
			for (auto &[id, restore] : m_videoRestores)
			{
				restore->cancelled = true;
			}
			m_videoRestores.clear(); // workers keep their own reference
			m_videoSourceWaiters.clear();
		}
		if (m_videoPlayer)
		{
			m_videoPlayer->close();
			m_videoPlayer.reset();
		}
		if (!m_videoTempFile.empty())
		{
			removeFile(m_videoTempFile); // temporary full download, video cache off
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
		VideoJob job; // DB belongs to the UI thread, read everything here
		if (auto img = m_db.image(imageId))
		{
			job.image = *img;
			job.parts = m_db.mediaParts(imageId);
			job.links = m_db.partHostsForImage(imageId);
			job.cachedPath = videoDownloadPath(*img);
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
			std::string source = videoSource(job, &error, *restore); // blocking work on a worker
			MainQueue::post([=, this]() mutable
			{
				if (!*alive)
				{
					return;
				}
				auto current = m_videoRestores.find(imageId);
				if (current == m_videoRestores.end() || current->second != restore)
				{
					return; // cancelled, its waiters were dropped
				}
				restore->finishedAt = SDL_GetTicks() / 1000.0;
				restore->state = source.empty() ? VideoRestore::State::Failed : VideoRestore::State::Done;
				restore->error = error;
				if (!source.empty() && restore->downloading())
				{
					retryTexture(imageId, 256); // restored original can give a list thumbnail now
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
			clearCache(CacheKind::Videos); // keeps videos not fully on Catbox
		}
	}

	std::shared_ptr<MediaSource> App::streamSource(const std::string &imageId)
	{
		const auto img = m_db.image(imageId);
		if (!img || (!img->stagedPath.empty() && fileExists(img->stagedPath)) || (m_settings.videoCache && fileExists(m_loader->fullPath(img->sha256))))
		{
			return nullptr; // local, played from the file
		}
		const auto parts = m_db.mediaParts(imageId);
		const auto links = m_db.partHostsForImage(imageId);
		std::vector<RemotePart> remote;
		if (parts.empty())
		{
			// link-only video: one range-readable file at its link
			for (const ImageHostRow &h : m_db.imageHosts(imageId))
			{
				if (h.hostId == kLinkHostId && h.status == HostStatus::Ok && !h.imageUrl.empty() && h.extra.value("ranges", false) && img->sizeBytes > 0)
				{
					remote.push_back({0, img->sizeBytes, h.imageUrl});
				}
			}
			if (remote.empty())
			{
				return nullptr; // played after a full download instead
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
				return nullptr; // missing part, the normal path reports why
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
			const bool ok = (*player)->openSource(source, &error); // reads headers over the network
			if (ok)
			{
				source->prebuffer(3, 8000); // buffer a few blocks so playback does not stall
			}
			MainQueue::post([this, alive, imageId, player, ok, error, play]
			{
				if (!*alive || m_videoImageId != imageId || !m_viewer.open)
				{
					return; // user moved on, close the player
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

	void App::pumpVideoDownloads()
	{
		if (!m_downloadVideo.empty() && videoRestoring(m_downloadVideo))
		{
			return;
		}
		m_downloadVideo.clear();
		if (!m_settings.videoCache)
		{
			m_downloadVideos.clear(); // turned off meanwhile, a download would only be temporary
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
		// finished restores fade out, failures stay until retried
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
		if (job.parts.empty() && !job.sourceUrl.empty())
		{
			// link-only video: fetched again from its link, checked against the imported original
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
			// added without a download: nothing to compare with, the link is the source of truth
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
		if (job.parts.empty())
		{
			return fail("Video has no staged original, cached original or Catbox parts");
		}

		// remote-only video: Catbox parts in order, assembleParts verifies them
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
		// phone: the photo alone on the whole screen, a tap brings the controls and the system bars stay hidden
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
		// reload lists a few times a second at most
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
			// a scan of every host row, only after the database changed (0 = asked for now)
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
			if (ui.in.key(SDLK_V) && ui.in.ctrl() && !m_galleries.empty())
			{
				// pasted links to photos or videos: add them to this gallery, or pick one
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
