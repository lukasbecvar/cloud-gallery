#pragma once

#include "app/Settings.h"
#include "db/Database.h"
#include "hosts/Providers.h"
#include "media/Video.h"
#include "sync/ImageLoader.h"
#include "sync/UploadQueue.h"
#include "sync/HostHealth.h"
#include "sync/VideoCheck.h"
#include "ui/Ui.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace cg
{
#ifndef CG_VERSION
#define CG_VERSION "dev"
#endif
	inline constexpr const char *kAppName = "Cloud Gallery";
	inline constexpr const char *kAppVersion = CG_VERSION;
	inline constexpr const char *kAllImagesId = "*all*";
	inline constexpr const char *kSearchId = "*search*";

	struct TexEntry
	{
		SDL_Texture *tex = nullptr;
		int w = 0, h = 0;
		bool loading = false;
		std::string error;
		uint64_t lastUsed = 0;
	};

	struct TexUpload
	{
		std::string key;
		Bitmap bmp;
		SDL_Texture *tex = nullptr;
		int row = 0;
	};

	struct ImageItem
	{
		ImageRow row;
		std::vector<ImageHostRow> hosts;
		std::vector<MediaPart> parts;
		std::vector<PartHostRow> partHosts;
		// hosts a video belongs to now, the same for every item
		static inline std::vector<std::string> videoHosts{kVideoHostId};
		struct VideoCopy
		{
			std::string hostId, status, error;
			int done = 0, total = 0; // Catbox parts
		};
		std::vector<VideoCopy> videoCopies() const; // one per host, an empty status = never sent there
		bool hostedVideo() const;
		int hostCount() const;
		int okHosts() const;
		std::string state() const;
		bool linkOnly() const;
		std::string errors() const;
	};

	// the worker writes the atomics, the UI thread owns the rest
	struct VideoRestore
	{
		enum class State { Running, Done, Failed };
		std::atomic<int64_t> received{0}, total{0};
		std::atomic<int> part{0}, parts{0};
		std::atomic<bool> cancelled{false};
		State state = State::Running;
		std::string error;
		std::string name;
		double finishedAt = 0;
		bool downloading() const { return parts.load() > 0; }
		float progress() const
		{
			const int64_t t = total.load();
			return t > 0 ? float(std::clamp<double>(double(received.load()) / double(t), 0.0, 1.0)) : 0.f;
		}
	};

	struct ImportBatch;

	struct Chrome
	{
		float titleH = 0;
		std::vector<Rect> noDrag;
		std::vector<Rect> scrollbars;
		bool maximized = false;
		float scale = 1;
		bool navBar = false;
		float navLeft = 0, navRight = 0, navBottom = 0;
	};

	class App
	{
		public:
			App(SDL_Window *window, SDL_Renderer *renderer, std::string dataDir, std::string cacheDir, bool portable);
			~App();
			bool init(std::string *error);
			void frame(Ui &ui);
			bool busy() const;
			void openDrawer() { m_drawerOpen = true; }
			void syncAll(const std::string &galleryId = {});
			int videoChecksLeft() const { return m_videoChecks.left; }
			void cancelVideoChecks();
			bool requestQuit();
			bool quitConfirmed() const { return m_quit; }
			void dropFiles(const std::vector<std::string> &paths);
			void importFolders(const std::vector<std::string> &dirs);
			void chooseImportFolder();
			void onBack();
			void setDropHover(bool on) { m_dropHover = on; }
			void openDialogByName(const std::string &name);
			Chrome &chrome() { return m_chrome; }
			Settings &settings() { return m_settings; }
			std::string createGallery(const std::string &name);
			void addFiles(const std::string &galleryId, const std::vector<std::string> &paths, bool linkOnly = false);
			bool exportLibrary(const std::string &path, bool secrets, std::string *message);
			bool importLibrary(const std::string &path, std::string *message);
			void offerSettings(const Json &settings);
			void applySettings(const Json &settings);
			void openViewer(int index, bool present = false);

		private:
			friend struct Views;
			friend struct ViewerView;
			friend void drawVideoViewer(App &app, Ui &ui, const ImageItem &it);
			friend struct DialogViews;
			void reloadGalleries();
			void reloadImages();
			void refreshImage(const std::string &imageId);
			void refreshSource(const ImageRow &img);
			void refreshSource(const ImageRow &img, const std::vector<ImageHostRow> &hosts);
			void refreshAllSources();
			void selectGallery(const std::string &id);
			const GalleryRow *currentGallery() const;
			bool allMode() const { return m_current == kAllImagesId; }
			bool searchMode() const { return m_current == kSearchId; }
			bool virtualView() const { return allMode() || searchMode(); }
			std::string &imageSort() { return virtualView() ? m_settings.allImageSort : m_settings.imageSort; }
			void onSearchChanged();
			void reshuffle();
			void applySortToGalleries();
			void applySortToImages();
			void renameGallery(const std::string &id, const std::string &name);
			void startRenameImage(const std::string &imageId);
			void renameImage(const std::string &imageId, const std::string &baseName);
			void deleteGallery(const std::string &id);
			std::vector<std::string> galleryImageIds(const std::string &id) const;
			void removeImage(const std::string &imageId);
			void removeImages(const std::vector<std::string> &ids);
			void moveImages(const std::vector<std::string> &ids, const std::string &galleryId);
			void openMoveMenu(Ui &ui, std::vector<std::string> ids, float x, float y);
			void toggleSelected(int index, bool range);
			std::vector<std::string> selectedIds() const;
			void setCover(const std::string &imageId);
			void retryFailed(const std::string &galleryId);
			void setImageHostEnabled(const std::string &hostId, bool enabled);
			void setVideoHostEnabled(const std::string &hostId, bool enabled);
			void applyHosts(bool sources = true);
			void setEncryption(bool on);
			void setStorageKeys();
			void setStoragePhotos(const std::string &id, bool on);
			void testStorage(const std::string &id);
			bool offerStorageUpload(const std::vector<ImageRow> &images);
			// after: the image that replaces these files, they stay until it is stored
			void deleteFromStorages(const std::vector<StoredCopy> &files, const std::string &after = {});
			void saveTrash() const;
			void drainTrash();
			struct StorageStatus
			{
				std::string text;
				bool ok = false, failed = false;
			};
			std::map<std::string, StorageStatus> m_storageStatus;
			struct Trash
			{
				StoredCopy copy;
				std::string after;
			};
			std::vector<Trash> m_trash;
			bool m_trashBusy = false;
			void copiesGone(const ImageRow &img, const std::vector<GoneCopy> &gone);
			void commitImageOrder();
			void commitGalleryOrder();
			void chooseFilesToAdd(const std::string &galleryId);
			void openAddLinks(const std::string &galleryId, std::vector<std::string> links = {});
			void chooseExport(bool secrets);
			void chooseImport();
			void chooseSaveOriginal(const std::string &imageId);
			void downloadImages(std::vector<std::string> imageIds, const std::string &folder = {});
			void downloadGallery(const std::string &galleryId);
			std::vector<std::pair<std::string, std::string>> galleryLinks(const std::string &galleryId) const;
			std::string imageCode(const ImageItem &it, const std::string &format) const;
			std::string galleryCode(const std::string &galleryId, const std::string &format);
			std::string hostName(const std::string &id) const;
			std::vector<std::string> hostsInOrder() const;
			void toast(const std::string &msg);
			void copy(const std::string &text, const std::string &what);
			void openUrl(const std::string &url);
			void setTheme(bool dark);
			void refresh();
			TexEntry *texture(const std::string &imageId, int size);
			void retryTexture(const std::string &imageId, int size);
			void resetVideo(bool cancelDownloads = true);
			struct VideoJob
			{
				ImageRow image;
				std::vector<MediaPart> parts;
				std::vector<PartHostRow> links;
				std::vector<std::pair<StoredCopy, StorageProvider *>> stored;
				std::string cachedPath;
				std::string sourceUrl;
			};
			static std::string videoSource(const VideoJob &job, std::string *error, VideoRestore &progress); // worker only, no DB access
			const VideoRestore *videoRestore(const std::string &imageId) const;
			std::vector<const VideoRestore *> runningDownloads() const;
			std::string downloadImageId(const VideoRestore *restore) const;
			bool videoRestoring(const std::string &imageId) const;
			void expireVideoRestores();
			void pumpVideoDownloads();
			int downloadsWaiting() const { return m_queue->restoreBacklog() + int(m_downloadVideos.size()); }
			// own storages first, then Catbox, attempt skips the ones that failed
			std::shared_ptr<MediaSource> streamSource(const std::string &imageId, size_t attempt = 0);
			std::vector<StoredCopy> storedCopies(const std::vector<ImageHostRow> &hosts) const;
			StoredCopy storedCopy(const std::vector<ImageHostRow> &hosts) const;
			void startStream(const std::string &imageId, std::shared_ptr<MediaSource> source, bool play, size_t attempt = 0);
			void requestVideoSource(const std::string &imageId, std::function<void(std::string source, std::string error)> done);
			void evictTextures();
			enum class CacheKind { All, Photos, Videos };
			void clearCache(CacheKind kind);
			struct CacheSets
			{
				std::set<std::string> photos, videos, keep;
			};
			CacheSets cacheSets() const;
			void flushImports();
			void showImported(const std::string &galleryId, std::vector<ImageItem> items);
			void forgetImages(const std::vector<std::string> &ids);
			void addFolderFiles(const std::string &name, const std::vector<std::string> &files);
			struct DownloadJob
			{
				std::vector<std::string> ids;
				size_t next = 0;
				int ok = 0;
				std::string folder;
			};
			void downloadNext(std::shared_ptr<DownloadJob> job);
			SDL_Window *m_window;
			SDL_Renderer *m_renderer;
			std::string m_dataDir, m_cacheDir;
			bool m_portable;
			std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
			Settings m_settings;
			Database m_db;
			std::unique_ptr<ProviderRegistry> m_registry;
			std::unique_ptr<ImageLoader> m_loader;
			std::unique_ptr<UploadQueue> m_queue;
			std::unique_ptr<VideoPlayer> m_videoPlayer;
			SDL_Texture *m_videoTex = nullptr;
			std::string m_videoImageId, m_videoSource, m_videoError;
			std::string m_posterWanted;
			std::string m_posterFallback;
			std::string m_videoTempFile;
			std::string videoDownloadPath(const ImageRow &img) const;
			void setVideoCache(bool on);
			int m_videoW = 0, m_videoH = 0;
			uint64_t m_videoSerial = 0;
			std::map<std::string, std::shared_ptr<VideoRestore>> m_videoRestores;
			std::deque<std::string> m_downloadVideos;
			std::string m_downloadVideo;
			std::map<std::string, std::vector<std::function<void(std::string source, std::string error)>>> m_videoSourceWaiters;
			struct VideoChecks
			{
				std::shared_ptr<std::atomic<bool>> cancel = std::make_shared<std::atomic<bool>>(false);
				std::set<std::string> ids;
				int left = 0, videos = 0, gone = 0, requeued = 0, unknown = 0, posters = 0, posterErrors = 0, hostDown = 0, downloads = 0;
			};
			VideoChecks m_videoChecks;
			std::unique_ptr<ThreadPool> m_videoCheckPool;
			std::unique_ptr<ThreadPool> m_hostPool;
			std::map<std::string, HostHealth> m_hostHealth;
			int64_t m_hostsCheckedAt = 0;
			bool hostInUse(const std::string &id) const;
			// hosts that are switched on, or all of them
			void checkHosts(bool all);
			// empty when every host in use works
			std::string hostTrouble() const;
			int checkVideos(const std::vector<ImageRow> &images, bool download);
			void finishVideoCheck(const VideoCheckJob &job, const VideoCheckResult &result);
			std::unique_ptr<ThreadPool> m_preparePool;
			std::unique_ptr<ThreadPool> m_importPool;
			std::deque<TexUpload> m_texUploads;
			void uploadTextures();
			int m_listingFolders = 0;
			std::string m_listingName;
			Chrome m_chrome;
			std::vector<GalleryRow> m_galleries;
			std::string m_current;
			std::vector<ImageItem> m_images;
			uint64_t m_shuffleSeed = 0;
			bool m_galleriesDirty = true, m_imagesDirty = true;
			int m_importing = 0;
			std::vector<std::shared_ptr<ImportBatch>> m_imports;
			int m_syncGone = 0;
			std::atomic<int> m_syncUnknown{0};
			bool m_refreshed = false, m_refreshPulled = false;
			double m_refreshAt = -10; // ui time, drives the animation
			int64_t m_lastStats = 0, m_lastImportFlush = 0, m_lastGalleriesReload = 0, m_lastImagesReload = 0;
			int64_t m_statsChanges = -1;
			int m_statPending = 0, m_statFailed = 0, m_statWarning = 0;
			int64_t m_settingsSaveAt = 0;
			void clearFailedUploads();
			void setUploadsPaused(bool paused);
			void cancelUpload(const std::string &imageId);
			void cancelAllUploads();
			void cancelDownload(const VideoRestore *restore);
			void dropQueuedDownload(const std::string &imageId);
			void cancelAllDownloads();
			struct QueuedDownload
			{
				std::string imageId, name;
				bool video = false;
			};
			std::vector<QueuedDownload> queuedDownloads(size_t limit) const;
			const std::vector<WaitingUpload> &waitingUploads();
			std::vector<WaitingUpload> m_waitingUploads;
			double m_waitingAt = -1;
			void applyUploadPacing();
			std::string stagingDir() const;
			std::map<std::string, TexEntry> m_textures;
			uint64_t m_frameNo = 0;
			int m_maxTexture = 8192;
			std::set<std::string> m_selected;
			int m_selectAnchor = -1;
			std::string m_search, m_shownSearch;
			std::string m_beforeSearch;
			bool m_drawerOpen = false;
			enum class Transfers { None, Uploads, Downloads };
			Transfers m_transfers = Transfers::None;

			struct Toast
			{
				std::string text;
				double until = 0;
			};
			Toast m_toast;

			struct Drag
			{
				bool active = false;
				bool gallery = false;
				int from = -1, to = -1;
				float grabDx = 0, grabDy = 0;
			} m_drag;
			bool m_dropHover = false;

			struct Viewer
			{
				bool open = false;
				int index = 0;
				float zoom = 1, panX = 0, panY = 0;
				bool playing = false;
				bool slideshow = false;
				int interval = 5;
				double lastSlide = 0;
				bool info = false;
				bool uiVisible = true;
				double lastMove = 0;
				bool enteredFullscreen = false;
				bool videoFill = false;
				bool muted = false;
				float volumeBeforeMute = 1.f;
				bool suppressClick = false;
				double flashAt = -10;
				bool flashPlay = false;
				float pinchStartZoom = 1, pinchStartPanX = 0, pinchStartPanY = 0, pinchStartX = 0, pinchStartY = 0;
				bool pinchedThisTouch = false;
				bool panning = false, panFling = false;
				float panVelX = 0, panVelY = 0;
				double panMoveAt = 0;
				float slideX = 0;
				bool sliding = false;
				bool slideAnim = false;
				float slideTarget = 0, slideVel = 0;
				int slideDir = 0;
				double slideMoveAt = 0;
				bool dragZoom = false, dragZoomMoved = false;
				float dragZoomStart = 1, dragZoomX = 0, dragZoomY = 0;
				float zoomTo = 0, zoomFrom = 1, panFromX = 0, panFromY = 0, panToX = 0, panToY = 0;
				double zoomAnimAt = 0;
				double tapAt = -1;
				std::string waitId;
				double waitSince = 0;
			} m_viewer;

			enum class Dialog { None, NewGallery, Rename, RenameImage, Confirm, UploadTarget, Settings, Info, AddLinks };
			struct DialogState
			{
				Dialog kind = Dialog::None;
				std::string text, title, body, confirmLabel;
				std::string targetId;
				std::string suffix;
				std::vector<std::string> pendingFiles;
				std::vector<std::string> links;
				bool linkOnly = false;
				bool useExisting = true;
				int existingIndex = 0;
				bool exportSecrets = true;
				int settingsTab = 0;
				bool danger = true;
				std::function<void()> onConfirm;
				std::string optionLabel;
				bool option = false;
				double openedAt = 0;
			} m_dialog;

			void openDialog(Dialog d);
			void closeDialog() { m_dialog.kind = Dialog::None; }
			void confirmRemoval(const std::string &title, const std::string &body, const std::string &label, const std::vector<std::string> &ids, std::function<void()> fn);
			void confirm(const std::string &title, const std::string &body, const std::string &label, std::function<void()> fn, bool danger = true);
			bool m_quit = false;
			bool m_quitRequested = false;
	};
}
