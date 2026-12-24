#pragma once

#include "app/Settings.h"
#include "db/Database.h"
#include "hosts/Providers.h"
#include "media/Video.h"
#include "sync/ImageLoader.h"
#include "sync/UploadQueue.h"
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
	inline constexpr const char *kSearchId = "*search*"; // search results across all galleries

	struct TexEntry
	{
		SDL_Texture *tex = nullptr;
		int w = 0, h = 0;
		bool loading = false;
		std::string error;
		uint64_t lastUsed = 0;
	};

	// decoded image going to the GPU in strips, a big photo must not stall one frame
	struct TexUpload
	{
		std::string key;
		Bitmap bmp;
		SDL_Texture *tex = nullptr; // shown once every row is in
		int row = 0;
	};

	struct ImageItem
	{
		ImageRow row;
		std::vector<ImageHostRow> hosts;
		std::vector<MediaPart> parts;
		std::vector<PartHostRow> partHosts;
		int okHosts() const;
		std::string state() const;
		bool linkOnly() const; // kept only at its source link (kLinkHostId), never uploaded
		std::string errors() const;
	};

	// remote-only video restore, worker writes the atomics, UI thread owns the rest
	struct VideoRestore
	{
		enum class State { Running, Done, Failed };
		std::atomic<int64_t> received{0}, total{0};
		std::atomic<int> part{0}, parts{0}; // 0 while no download is needed
		std::atomic<bool> cancelled{false};
		State state = State::Running; // UI thread only
		std::string error; // UI thread only
		std::string name; // UI thread only, name for the transfers panel
		double finishedAt = 0; // UI thread only, seconds
		bool downloading() const { return parts.load() > 0; }
		float progress() const
		{
			const int64_t t = total.load();
			return t > 0 ? float(std::clamp<double>(double(received.load()) / double(t), 0.0, 1.0)) : 0.f;
		}
	};

	struct ImportBatch; // files of one import being prepared

	struct Chrome
	{
		float titleH = 0;
		std::vector<Rect> noDrag;
		std::vector<Rect> scrollbars; // scrollbar grab areas, the resize border is thin there
		bool maximized = false;
		float scale = 1;
		bool navBar = false; // full screen viewer wants the android navigation bar shown, set every frame
		float navLeft = 0, navRight = 0, navBottom = 0; // room the shown navigation bar covers, ui units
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
			void syncAll(); // check every media on every host, queue missing copies
			void downloadAll(); // every photo, and videos with the video cache on, into the cache
			bool requestQuit();
			bool quitConfirmed() const { return m_quit; }
			void dropFiles(const std::vector<std::string> &paths);
			void importFolders(const std::vector<std::string> &dirs); // a gallery per folder, existing ones get missing names only
			void chooseImportFolder();
			void onBack();
			void setDropHover(bool on) { m_dropHover = on; }
			void openDialogByName(const std::string &name);
			Chrome &chrome() { return m_chrome; }
			Settings &settings() { return m_settings; }
			std::string createGallery(const std::string &name); // uploads go to the image hosts from the settings
			void addFiles(const std::string &galleryId, const std::vector<std::string> &paths, bool linkOnly = false, bool replace = true); // linkOnly: links stay at their source, nothing is uploaded; replace: a file named like one in the gallery replaces it, else skipped
			bool exportLibrary(const std::string &path, bool secrets, std::string *message);
			bool importLibrary(const std::string &path, std::string *message);
			void openViewer(int index, bool present = false);

		private:
			friend struct Views;
			friend struct ViewerView;
			friend void drawVideoViewer(App &app, Ui &ui, const ImageItem &it); // split-part video rendering
			friend struct DialogViews;
			void reloadGalleries();
			void reloadImages();
			void refreshImage(const std::string &imageId);
			void refreshSource(const ImageRow &img);
			void refreshSource(const ImageRow &img, const std::vector<ImageHostRow> &hosts);
			void refreshAllSources(); // two queries for the whole library
			void selectGallery(const std::string &id);
			const GalleryRow *currentGallery() const;
			bool allMode() const { return m_current == kAllImagesId; }
			bool searchMode() const { return m_current == kSearchId; }
			bool virtualView() const { return allMode() || searchMode(); } // several galleries, no adding, no own order
			std::string &imageSort() { return virtualView() ? m_settings.allImageSort : m_settings.imageSort; } // per-view sort mode
			void onSearchChanged();
			void reshuffle();
			void applySortToGalleries();
			void applySortToImages();
			void renameGallery(const std::string &id, const std::string &name);
			void startRenameImage(const std::string &imageId);
			void renameImage(const std::string &imageId, const std::string &baseName); // keeps the file extension
			void deleteGallery(const std::string &id);
			void removeImage(const std::string &imageId);
			void removeImages(const std::vector<std::string> &ids);
			void moveImages(const std::vector<std::string> &ids, const std::string &galleryId);
			void openMoveMenu(Ui &ui, std::vector<std::string> ids, float x, float y);
			void toggleSelected(int index, bool range); // ctrl/shift click
			std::vector<std::string> selectedIds() const; // in view order
			void setCover(const std::string &imageId);
			void retryFailed(const std::string &galleryId);
			void setImageHostEnabled(const std::string &hostId, bool enabled); // settings: applies to every gallery
			void copiesGone(const ImageRow &img, const std::vector<GoneCopy> &gone); // sync: re-upload copies a host deleted
			void commitImageOrder();
			void commitGalleryOrder();
			void chooseFilesToAdd(const std::string &galleryId);
			void openAddLinks(const std::string &galleryId, std::vector<std::string> links = {}); // links to photos or videos on any site
			void chooseExport(bool secrets);
			void chooseImport();
			void chooseSaveOriginal(const std::string &imageId);
			void downloadImages(std::vector<std::string> imageIds, const std::string &folder = {}); // originals into Downloads (folder: a subfolder), one by one
			void downloadGallery(const std::string &galleryId); // whole gallery into Downloads/<gallery name>
			std::vector<std::pair<std::string, std::string>> galleryLinks(const std::string &galleryId) const;
			std::string imageCode(const ImageItem &it, const std::string &format) const;
			std::string galleryCode(const std::string &galleryId, const std::string &format);
			std::string hostName(const std::string &id) const;
			std::vector<std::string> hostsInOrder() const; // photo hosts in the user's order, then the source link of link-only media
			void toast(const std::string &msg);
			void copy(const std::string &text, const std::string &what);
			void openUrl(const std::string &url);
			void setTheme(bool dark);
			void refresh();
			TexEntry *texture(const std::string &imageId, int size);
			void retryTexture(const std::string &imageId, int size);
			void resetVideo(bool cancelDownloads = true);
			struct VideoJob // video original source, read from the DB on the UI thread
			{
				ImageRow image;
				std::vector<MediaPart> parts;
				std::vector<PartHostRow> links;
				std::string cachedPath;
				std::string sourceUrl; // link-only video: its file at the source link
			};
			static std::string videoSource(const VideoJob &job, std::string *error, VideoRestore &progress); // worker only, no DB access
			const VideoRestore *videoRestore(const std::string &imageId) const; // nullptr when none is running or recently finished
			std::vector<const VideoRestore *> runningDownloads() const; // restores downloading parts now
			std::string downloadImageId(const VideoRestore *restore) const;
			bool videoRestoring(const std::string &imageId) const;
			void expireVideoRestores();
			void pumpVideoDownloads(); // download all: one video at a time
			void startDownloads(const std::vector<ImageRow> &photos, const std::vector<std::string> &videos, int64_t missingBytes, int64_t cachedBytes, int skippedVideos); // download all, after the scan
			int downloadsWaiting() const { return m_queue->restoreBacklog() + int(m_downloadVideos.size()); } // queued, not started yet
			std::shared_ptr<MediaSource> streamSource(const std::string &imageId); // every part on Catbox, stream without downloading first
			void startStream(const std::string &imageId, std::shared_ptr<MediaSource> source, bool play); // opens on a worker
			void requestVideoSource(const std::string &imageId, std::function<void(std::string source, std::string error)> done); // never blocks the UI thread
			void evictTextures();
			enum class CacheKind { All, Photos, Videos };
			void clearCache(CacheKind kind); // keeps originals no host stores byte for byte
			struct CacheSets
			{
				std::set<std::string> photos, videos, keep;
			};
			CacheSets cacheSets() const;
			void flushImports();
			void showImported(const std::string &galleryId, std::vector<ImageItem> items); // append new items without a full reload
			void forgetImages(const std::vector<std::string> &ids); // out of the app with their local files, no reload
			void addFolderFiles(const std::string &name, const std::vector<std::string> &files); // after a background folder listing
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
			std::string m_posterFallback; // sha whose blank stand-in poster is already saved
			std::string m_videoTempFile; // full download with the video cache off, removed on close
			std::string videoDownloadPath(const ImageRow &img) const; // restore target, cache or temporary file
			void setVideoCache(bool on); // streamed video without a poster, its first frame becomes one
			int m_videoW = 0, m_videoH = 0;
			uint64_t m_videoSerial = 0;
			std::map<std::string, std::shared_ptr<VideoRestore>> m_videoRestores;
			std::deque<std::string> m_downloadVideos; // download all: videos still to fetch
			std::string m_downloadVideo; // download all: the video being fetched
			bool m_downloadScanning = false; // download all: the worker checks what is cached
			std::map<std::string, std::vector<std::function<void(std::string source, std::string error)>>> m_videoSourceWaiters;
			std::unique_ptr<ThreadPool> m_preparePool;
			std::unique_ptr<ThreadPool> m_importPool; // preparing added files only
			std::deque<TexUpload> m_texUploads; // decoded, waiting for the GPU
			void uploadTextures();
			int m_listingFolders = 0; // folders listed in the background
			std::string m_listingName; // last of them, for the status bar
			Chrome m_chrome;
			std::vector<GalleryRow> m_galleries;
			std::string m_current;
			std::vector<ImageItem> m_images;
			uint64_t m_shuffleSeed = 0;
			bool m_galleriesDirty = true, m_imagesDirty = true;
			int m_importing = 0;
			std::vector<std::shared_ptr<ImportBatch>> m_imports;
			int m_syncGone = 0; // copies the running sync found missing
			int64_t m_lastStats = 0, m_lastImportFlush = 0, m_lastGalleriesReload = 0, m_lastImagesReload = 0;
			int64_t m_statsChanges = -1; // database change count at the last status count
			int m_statPending = 0, m_statFailed = 0, m_statWarning = 0;
			int64_t m_settingsSaveAt = 0; // ctrl+wheel bursts saved once settled
			void clearFailedUploads(); // asks first, failed copies stop retrying
			void setUploadsPaused(bool paused);
			// transfer queues in the transfers panel
			void cancelUpload(const std::string &imageId); // its running and waiting uploads
			void cancelAllUploads(); // asks first
			void cancelDownload(const VideoRestore *restore); // a running video download
			void dropQueuedDownload(const std::string &imageId); // a video or original still waiting
			void cancelAllDownloads(); // running video downloads and every waiting one
			struct QueuedDownload
			{
				std::string imageId, name;
				bool video = false;
			};
			std::vector<QueuedDownload> queuedDownloads(size_t limit) const;
			const std::vector<WaitingUpload> &waitingUploads(); // first ones of the queue, re-read twice a second
			std::vector<WaitingUpload> m_waitingUploads;
			double m_waitingAt = -1;
			void applyUploadPacing(); // speed limit, uploads per host, pause, unique uploads
			std::string stagingDir() const; // upload staging folder
			std::map<std::string, TexEntry> m_textures;
			uint64_t m_frameNo = 0;
			int m_maxTexture = 8192;
			std::set<std::string> m_selected; // multi-selection in the current view
			int m_selectAnchor = -1; // shift+click anchor
			std::string m_search, m_shownSearch; // m_shownSearch: what the results were made for
			std::string m_beforeSearch; // view to return to when the search clears
			bool m_drawerOpen = false;
			enum class Transfers { None, Uploads, Downloads };
			Transfers m_transfers = Transfers::None; // popup above the status bar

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
				bool playing = false; // video playback
				bool slideshow = false; // slideshow, independent of the video in it
				int interval = 5;
				double lastSlide = 0;
				bool info = false;
				bool uiVisible = true;
				double lastMove = 0;
				bool enteredFullscreen = false;
				bool videoFill = false; // video fills the screen, cropped
				bool muted = false;
				float volumeBeforeMute = 1.f;
				bool suppressClick = false; // release after a double click
				double flashAt = -10; // play/pause feedback in the middle
				bool flashPlay = false;
				float pinchStartZoom = 1, pinchStartPanX = 0, pinchStartPanY = 0, pinchStartX = 0, pinchStartY = 0; // pinch anchored to its start
				bool pinchedThisTouch = false; // the finger left after a pinch pans, it does not swipe
				bool panning = false, panFling = false; // zoomed photo dragged, then gliding on after the release
				float panVelX = 0, panVelY = 0;
				double panMoveAt = 0;
				float slideX = 0; // swipe offset of the current photo, the neighbour comes in beside it
				bool sliding = false; // finger moving the photo sideways
				bool slideAnim = false; // released: gliding to slideTarget
				float slideTarget = 0, slideVel = 0;
				int slideDir = 0; // +1 next, -1 previous once the glide ends
				double slideMoveAt = 0;
				bool dragZoom = false, dragZoomMoved = false; // double tap held: vertical drag zooms
				float dragZoomStart = 1, dragZoomX = 0, dragZoomY = 0;
				float zoomTo = 0, zoomFrom = 1, panFromX = 0, panFromY = 0, panToX = 0, panToY = 0; // animated zoom after a double tap, 0 = none
				double zoomAnimAt = 0;
				double tapAt = -1; // single tap toggles the controls once no second tap follows
			} m_viewer;

			enum class Dialog { None, NewGallery, Rename, RenameImage, Confirm, UploadTarget, Settings, Info, AddLinks };
			struct DialogState
			{
				Dialog kind = Dialog::None;
				std::string text, title, body, confirmLabel;
				std::string targetId;
				std::string suffix; // RenameImage: kept extension with the dot
				std::vector<std::string> pendingFiles;
				std::vector<std::string> links; // AddLinks: collected links
				bool linkOnly = false; // AddLinks: keep the media at the links, upload nothing
				bool useExisting = true;
				int existingIndex = 0;
				bool exportSecrets = true;
				int settingsTab = 0; // tabs: Hosts, Uploads, Appearance, Storage, Backup, About
				bool danger = true;
				std::function<void()> onConfirm;
				double openedAt = 0;
			} m_dialog;

			void openDialog(Dialog d);
			void closeDialog() { m_dialog.kind = Dialog::None; }
			void confirm(const std::string &title, const std::string &body, const std::string &label, std::function<void()> fn, bool danger = true);
			bool m_quit = false;
			bool m_quitRequested = false;
	};
}
