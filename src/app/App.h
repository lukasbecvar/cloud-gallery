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
#include <map>
#include <memory>
#include <functional>
#include <set>
#include <optional>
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
    inline constexpr const char *kSearchId = "*search*"; // results of the search field across every gallery

    struct TexEntry
    {
        SDL_Texture *tex = nullptr;
        int w = 0, h = 0;
        bool loading = false;
        std::string error;
        uint64_t lastUsed = 0;
    };

    struct ImageItem
    {
        ImageRow row;
        std::vector<ImageHostRow> hosts;
        std::vector<MediaPart> parts;
        std::vector<PartHostRow> partHosts;
        int okHosts() const;
        std::string state() const;
        std::string errors() const;
    };

    // reconstruction of one remote-only video from its Catbox parts: the worker writes the atomics, the UI thread reads them and owns the rest
    struct VideoRestore
    {
        enum class State { Running, Done, Failed };
        std::atomic<int64_t> received{0}, total{0};
        std::atomic<int> part{0}, parts{0}; // parts stays 0 while no download is needed (staged or cached original)
        std::atomic<bool> cancelled{false};
        State state = State::Running; // UI thread only
        std::string error; // UI thread only
        std::string name; // UI thread only: file name for the transfers panel
        double finishedAt = 0; // UI thread only, seconds (SDL ticks)
        bool downloading() const { return parts.load() > 0; }
        float progress() const
        {
            const int64_t t = total.load();
            return t > 0 ? float(std::clamp<double>(double(received.load()) / double(t), 0.0, 1.0)) : 0.f;
        }
    };

    struct ImportBatch; // files of one "add images" action being prepared (App.cpp)

    struct Chrome
    {
        float titleH = 0;
        std::vector<Rect> noDrag;
        std::vector<Rect> scrollbars; // scrollbar grab areas: the resize border at the window edge is thin there
        bool maximized = false;
        float scale = 1;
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
            void syncAll(); // check every media on every supported host and queue missing copies
            bool requestQuit();
            bool quitConfirmed() const { return m_quit; }
            void dropFiles(const std::vector<std::string> &paths);
            void importFolders(const std::vector<std::string> &dirs); // a gallery per folder; an existing one gets only the files it lacks (by name)
            void chooseImportFolder();
            void onBack();
            void setDropHover(bool on) { m_dropHover = on; }
            void openDialogByName(const std::string &name);
            Chrome &chrome() { return m_chrome; }
            Settings &settings() { return m_settings; }
            std::string createGallery(const std::string &name, std::vector<std::string> hosts);
            void addFiles(const std::string &galleryId, const std::vector<std::string> &paths);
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
            void refreshAllSources(); // two queries for the whole library instead of one per image
            void selectGallery(const std::string &id);
            const GalleryRow *currentGallery() const;
            bool allMode() const { return m_current == kAllImagesId; }
            bool searchMode() const { return m_current == kSearchId; }
            bool virtualView() const { return allMode() || searchMode(); } // images of several galleries: no adding, no own order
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
            void toggleSelected(int index, bool range); // Ctrl/Shift click
            std::vector<std::string> selectedIds() const; // in view order
            void setCover(const std::string &imageId);
            void retryFailed(const std::string &galleryId);
            void setGalleryHosts(const std::string &galleryId, const std::vector<std::string> &hosts); // Gallery hosts dialog
            void openGalleryHosts(const std::string &galleryId);
            void copiesGone(const ImageRow &img, const std::vector<GoneCopy> &gone); // Sync: copies a host deleted are uploaded again
            void commitImageOrder();
            void commitGalleryOrder();
            void chooseFilesToAdd(const std::string &galleryId);
            void chooseExport(bool secrets);
            void chooseImport();
            void chooseSaveOriginal(const std::string &imageId);
            std::vector<std::pair<std::string, std::string>> galleryLinks(const std::string &galleryId) const;
            std::string imageCode(const ImageItem &it, const std::string &format) const;
            std::string galleryCode(const std::string &galleryId, const std::string &format);
            std::string hostName(const std::string &id) const;
            void toast(const std::string &msg);
            void copy(const std::string &text, const std::string &what);
            void openUrl(const std::string &url);
            void setTheme(bool dark);
            void refresh();
            TexEntry *texture(const std::string &imageId, int size);
            void retryTexture(const std::string &imageId, int size);
            void resetVideo(bool cancelDownloads = true);
            struct VideoJob // what a worker needs to provide a video original, read from the DB on the UI thread
            {
                ImageRow image;
                std::vector<MediaPart> parts;
                std::vector<PartHostRow> links;
                std::string cachedPath;
            };
            static std::string videoSource(const VideoJob &job, std::string *error, VideoRestore &progress); // runs on a worker; no DB access
            const VideoRestore *videoRestore(const std::string &imageId) const; // nullptr when no restore is running or recently finished
            std::vector<const VideoRestore *> runningDownloads() const; // video restores that download parts right now
            bool videoRestoring(const std::string &imageId) const;
            void expireVideoRestores();
            std::shared_ptr<MediaSource> streamSource(const std::string &imageId); // a remote-only video with every part on Catbox: play it without downloading it first
            void startStream(const std::string &imageId, std::shared_ptr<MediaSource> source, bool play); // opens on a worker, never blocks the UI thread
            void requestVideoSource(const std::string &imageId, std::function<void(std::string source, std::string error)> done); // never blocks the UI thread
            void evictTextures();
            enum class CacheKind { All, Photos, Videos };
            void clearCache(CacheKind kind); // keeps originals that no host stores byte for byte
            struct CacheSets
            {
                std::set<std::string> photos, videos, keep;
            };
            CacheSets cacheSets() const;
            void flushImports();
            void showImported(const std::string &galleryId, std::vector<ImageItem> items); // adds new items to the shown list without a full reload
            void addFolderFiles(const std::string &name, const std::vector<std::string> &files); // after a folder was listed in the background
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
            std::string m_videoTempFile; // a full download made while the video cache is off; removed when the video closes
            std::string videoDownloadPath(const ImageRow &img) const; // where a full restore goes: the cache, or a temporary file
            void setVideoCache(bool on); // sha of a streamed video that has no poster yet: its first frame becomes one
            int m_videoW = 0, m_videoH = 0;
            uint64_t m_videoSerial = 0;
            std::map<std::string, std::shared_ptr<VideoRestore>> m_videoRestores;
            std::map<std::string, std::vector<std::function<void(std::string source, std::string error)>>> m_videoSourceWaiters;
            std::unique_ptr<ThreadPool> m_preparePool;
            std::unique_ptr<ThreadPool> m_importPool; // preparing added files only
            std::deque<std::pair<std::string, Bitmap>> m_texUploads; // decoded, waiting for the GPU (a few per frame)
            void uploadTextures();
            int m_listingFolders = 0;                  // folders being listed in the background
            std::string m_listingName;                 // the last of them, for the status bar
            Chrome m_chrome;
            std::vector<GalleryRow> m_galleries;
            std::string m_current;
            std::vector<std::string> m_currentHosts; // photo hosts of m_current, for the header (no query per frame)
            std::vector<ImageItem> m_images;
            uint64_t m_shuffleSeed = 0;
            bool m_galleriesDirty = true, m_imagesDirty = true;
            int m_importing = 0;
            std::vector<std::shared_ptr<ImportBatch>> m_imports;
            int m_syncGone = 0; // host copies the running Sync found missing
            int64_t m_lastStats = 0, m_lastImportFlush = 0, m_lastGalleriesReload = 0, m_lastImagesReload = 0;
            int m_statPending = 0, m_statFailed = 0, m_statWarning = 0;
            int64_t m_settingsSaveAt = 0; // a burst of changes (Ctrl+wheel) is written once it settles
            void clearFailedUploads(); // asks first; failed copies stop being retried
            void setUploadsPaused(bool paused);
            void applyUploadPacing(); // speed limit, uploads per host and pause from the settings
            std::string stagingDir() const; // copies waiting for upload (the cache folder; app data on Android)
            std::map<std::string, TexEntry> m_textures;
            uint64_t m_frameNo = 0;
            int m_maxTexture = 8192;
            std::set<std::string> m_selected; // multi-selection in the current view
            int m_selectAnchor = -1; // Shift+click selects from here
            std::string m_search, m_shownSearch; // m_shownSearch: what the results were made for
            std::string m_beforeSearch; // the view to go back to when the search is cleared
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
                bool slideshow = false; // the slideshow runs (independent of the video in it)
                int interval = 5;
                double lastSlide = 0;
                bool info = false;
                bool uiVisible = true;
                double lastMove = 0;
                bool enteredFullscreen = false;
                bool videoFill = false; // video fills the screen (cropped) instead of fitting it
                bool muted = false;
                float volumeBeforeMute = 1.f;
                bool suppressClick = false; // the release after a double click
                double flashAt = -10; // play/pause feedback in the middle
                bool flashPlay = false;
                float pinchStartZoom = 1;
                float slideX = 0;
            } m_viewer;
            
            enum class Dialog { None, NewGallery, GalleryHosts, Rename, RenameImage, Confirm, UploadTarget, Settings, Info };
            struct DialogState
            {
                Dialog kind = Dialog::None;
                std::string text, title, body, confirmLabel;
                std::string targetId;
                std::string suffix; // RenameImage: the kept file extension, with the dot
                std::vector<std::string> pendingFiles;
                std::vector<std::string> hosts;
                std::vector<std::string> hostsBefore; // GalleryHosts: the gallery's hosts when the dialog opened
                bool useExisting = true;
                int existingIndex = 0;
                bool exportSecrets = true;
                int settingsTab = 0; // Hosts, Uploads, Appearance, Storage, Backup, About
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
