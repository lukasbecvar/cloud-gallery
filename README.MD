# Cloud Gallery
A photo and video gallery that uses **free hosts** instead of its own storage: photos go to the image hosts Pixhost, Imgbox
and ImageBam, videos go to **Catbox**. Every photo is kept on at least **two** image hosts, anonymously and without an
account. Every video part is kept on **Catbox** once; Catbox never stores photos. Your own paid storage (**Backblaze B2**, **Bunny Storage**) can be added for both and is off by default. The app keeps a local database of links, downloads media back when it needs it, and verifies image/video-part
SHA-256 checksums. C++20 · custom UI on SDL3 · SQLite · libcurl + Mbed TLS. One static binary for Linux, Windows and Android.

## Preview
![preview](.github/assets/preview.png)

## Build
The host only needs Docker. Everything else is in the compiler image (`Dockerfile`).
```sh
./build.sh            # native Linux binary for this machine -> dist/cloud-gallery
./start.sh            # runs it (builds it first if it is missing or older than the sources)
./build.sh test       # unit tests
./clean.sh            # removes build/ and dist/   (--image also removes the compiler images)
```
The first build creates a local Linux-only compiler image (a few minutes). Later builds take a few minutes.
The Windows and Android tools (MinGW, Android SDK/NDK) are in separate `windows` and `android` images, which the GitHub release uses.
By default the build limits CPU and memory so the machine stays usable: `JOBS=2 CPUS=1.5 MEM=4g`
(`CPUS` is capped at the number of CPUs of the machine).
On an idle machine: `JOBS=8 CPUS=8 MEM=8g ./build.sh`.
Single packages can also be built locally: `./build.sh appimage | deb | rpm | windows | android | release`.
The scripts print coloured step headers, ✓/✗ results and a summary (what was built, the files in `dist/`, how long it took);
Docker and compiler output is indented below the step it belongs to. Colours are off when the output is not a terminal, with
`NO_COLOR` set or in CI (GitHub Actions also gets collapsible groups for the Docker output). Shared helpers: `scripts/lib.sh`.

## GitHub Actions
- **CI** (`.github/workflows/ci.yml`): runs the unit tests and a native build on every push and pull request.
- **Release** (`.github/workflows/release.yml`): when a GitHub release is published, separate jobs (linux, deb, rpm, windows, android) build and attach:
  | file | for |
  |---|---|
  | `cloud-gallery-<ver>-linux-x86_64` | the plain Linux binary |
  | `CloudGallery-<ver>-x86_64.AppImage` | any distribution |
  | `cloud-gallery_<ver>_amd64.deb` | Debian / Ubuntu |
  | `cloud-gallery-<ver>-1.x86_64.rpm` | Fedora / openSUSE / RHEL |
  | `CloudGallery-<ver>-windows-x64.exe` | Windows (single file) |
  | `CloudGallery-<ver>-android-arm64.apk` | Android 9+ |
  | `SHA256SUMS` | checksums |
  The version comes from the tag (`v1.2.0` → `1.2.0`). The Linux packages need glibc 2.35+ (Debian 12, Ubuntu 22.04, Fedora 36 and newer).
  To let Android update the app in place, set the repository secrets `ANDROID_KEYSTORE_BASE64`,
  `ANDROID_KEYSTORE_PASSWORD` and `ANDROID_KEY_ALIAS`. Without them every release is signed with a one-off key.

## Features
- **Images and videos:** rename from the item menu (right click or ⋯, also in the viewer); only the name in the app changes, the extension is kept and the copies on the hosts keep their file names.
- **Same content:** a file whose content (SHA-256) is already in the library – under another name or in another gallery, or twice in one import – is still added, but the result message warns about it and names the existing file.
- **No duplicates by name:** when files are added to a gallery in any way (Add images, drag and drop, folder import), a video whose name (case ignored) the gallery already has is skipped, a photo replaces the old one with the same name and takes its place. Files that are being added right now are skipped. The result message says how many were replaced and skipped. Links are compared by address, not by name.
- **Selection and moving:** Ctrl+click toggles an item, Shift+click selects a range, Ctrl+A selects all, Esc clears (on touch: Select in the item menu); while something is selected, clicks toggle. The selection bar moves the items to another gallery, copies their links or removes them. Single items can be moved with Move to gallery… in their menu; their host copies come along.
- **Search:** the search field above the photos (left of the grid/list switch) searches photo and video names across all galleries; the results form their own view (viewer, slideshow, sharing work there), and the gallery list shows galleries whose name matches or that hold a result.
- **Folders:** drop folders on the window or use **Import** next to New gallery in the sidebar (desktop): each folder becomes a gallery with the folder name, with its images and videos (not subfolders). If a gallery with that name exists, the files go into it.
- **Galleries:** create, rename, delete from the app (nothing is deleted on the hosts), cover image, sorting (custom order by dragging, by date, name, size or random), grid or list view, search. The **All images** view shows photos only; videos stay in their galleries and have play badges.
- **Upload:** photos to every enabled photo host (at least 2), videos as parts to Catbox. The queue is stored in the DB, so it survives a crash or closing the app (closing during an upload asks first). Uploads can be paused and resumed with the button next to the upload indicator in the status bar (running uploads finish; the state is kept after a restart). At most 2 parallel uploads per host, with growing back-off after errors. A status bar at the bottom (like the one in IntelliJ) shows the overall state on the left and separate **upload** and **download** indicators with progress on the right; clicking one opens the list of running transfers (video parts from Catbox with part and percentage, images being fetched from the hosts). The red "failed" indicator opens the uploads list with **Retry**, or **Clear** (after a warning) to take failed uploads out of the queue: they are marked skipped and not retried; Sync queues them again only for items with fewer than 2 copies.
- **Privacy:** EXIF/GPS data is removed before uploading (lossless for JPEG).
- **Host status:** every 5 minutes and when Settings → Hosts is opened the app checks that the upload address and the newest stored file of each host answer (own storage: that the access works). The result is shown next to the host; a problem of a host in use is also shown in the status bar.
- **Free disk space:** files being added are copied first and the copies stay until they are on every host. At least 5 GB (5 % of a disk under 100 GB) is kept free: files that would not fit are not added and the app says how many. Videos downloaded back are checked the same way.
- **Encryption (off by default):** Settings → Uploads → Encrypt new uploads (covers every host but Catbox; for your own storage see [Own storage](#own-storage)). Every photo added while it is on gets its own random 256-bit key and is sent as a PNG of random-looking pixels (AES-256-GCM); the app decrypts it after downloading and checks the SHA-256 of the original. The keys are stored only in the library database and always in `.cgallery` exports (export version 3, older app versions refuse it), so **without the database or an export these photos are lost**, and anyone who has the export can open them. After an upload the copy is downloaded and decrypted once; if the host re-encoded it, a smaller copy is sent instead. Not encrypted: copies uploaded before, photos kept at their links, videos on Catbox, gallery names sent to the hosts, and the local cache and database. Shared links of encrypted photos show noise.
- **Large files:** the original stays wherever it fits. If a host refuses it and the image would be on fewer than 2 hosts, that host gets a minimally compressed copy. If the image is already on 2 other hosts, the host is marked *skipped* (not an error). Host limits are learned from HTTP 413.
- **Loading:** disk LRU cache (100 MB – 200 GB, 20 GB by default); Settings shows how much of it photos and videos use and can clear everything, photos only or videos only. With **Keep videos in the cache** turned off, videos always stream from Catbox, an uploaded video is not moved into the cache, Save original downloads into a temporary file that is removed afterwards, and turning it off removes the videos from the cache. Clearing never deletes an original that no host stores unchanged (a photo only on re-encoding hosts, a video whose parts are not all on Catbox), then the hosts by priority. Originals are preferred over compressed copies. Some hosts re-encode large files (Imgbox does it near its 10 MiB limit): such a copy fails the SHA-256 check of the original, is then remembered as a modified full-size copy and shown instead of a compressed one, but it is never used as the original for re-uploads. When no host has the exact original any more, an upload that needs it sends the best copy there is (a full-size copy before a compressed one) and records it as that host's copy. The SHA-256 check also catches placeholder images that some hosts return. A CDN that cannot be reached at all is skipped for a minute; a slow download does not count as unreachable.
- **Refresh:** the refresh button, F5 or pulling the list down from its top on touch reloads the library, retries images that failed to load and wakes the upload queue.
- **Sync:** downloads every photo copy from the hosts and checks it (a copy the host deleted – HTTP 404/410 or a "removed" placeholder image – is uploaded again on an enabled host), checks every photo for a copy on every enabled photo host and every video part for its Catbox copy, restores photos into the cache in the best resolution there is – the original, or else a full-size copy a host re-encoded, never a compressed one (at most 2 at a time), queues or retries missing copies (a copy that was skipped as too large or cleared is left alone while the photo has 2 other copies), and uses recoverable-failure back-off without repeating permanently rejected uploads. Results and failures, including reasons, are logged; failed operations go to `logs/failed-uploads.log`. Every video part is checked on Catbox without downloading it: a part that is gone is uploaded again when the video is on this computer, otherwise it is reported as failed and its link is kept, so a later check brings it back if it was only an outage. Videos without a thumbnail get one from a few MB read from the host. With **Keep videos in the cache** on, every complete video missing on this computer is then downloaded into the cache (only when everything fits into the cache limit), otherwise the videos are only checked. Right click a gallery (long press on a phone) to sync just that one. After the update that made Catbox video-only (database schema v5), photos left with fewer than 2 copies are queued on the photo hosts automatically on the first start.
- **Viewer:** browsing wraps around (←/→, arrow buttons, swipe), zoom with Ctrl + wheel or two fingers, panning, full screen (F), slideshow with adjustable speed (it plays videos that are on this computer to the end and skips videos that are only on Catbox, so nothing is downloaded without a click), image dock (thumbnail strip, can be turned off in Settings), backup status panel (I).
- **Sharing:** gallery links, direct links, BBCode, HTML.
- **Library transfer:** export/import of `.cgallery` files, merging without duplicates. The file also has the app settings (without window size, last folder and paused uploads); the import asks before it uses them. Photos carry their image-host links
  (optionally with edit/delete links) and never Catbox links: Catbox photo links in older files are dropped on import, and
  a photo that was only on Catbox is skipped. Split-video exports include ordered `media_parts`, per-part SHA-256 and the
  Catbox `part_hosts` links, not original video bytes. `.bambox` files are imported too, and a BamBox database is taken
  over on first start.
- **Window:** custom title bar, dark and light theme, HiDPI, touch support (long press = menu).
- **Command line:** `--data-dir DIR` (portable mode), `--new-gallery "Name" files…`, `--export/--import file`, `--size WxH`, `--screenshot file.png`, `--phone` (phone layout on a desktop), `CG_DEBUG=1`, `CG_SLOW_FRAME_MS=50` (log every UI frame slower than that; default 100 ms).

## Hosts
All hosts are used anonymously, with no account. The app stores the links (page, direct, thumbnail, edit/delete) in its database. Loading checks the SHA-256 of the original file.
Pixhost, Imgbox and ImageBam are the **image hosts**. They are set once in Settings → Hosts for every gallery (which of them get new photos, at least 2, and the download order); switching one on uploads the photos of every gallery to it, switching one off drops its waiting uploads and keeps its finished copies as a download source. By default only Pixhost and Imgbox get new photos; ImageBam (≈1 MiB limit) is off and can be turned on there. Sync adds missing copies only on the enabled hosts.
Catbox is the **video host** only (Settings → Hosts → Video hosts; it can be switched off once your own storage is on for videos, at least 1 video host stays on): it stores video parts and is not listed among the image hosts.
| | Pixhost | Imgbox | ImageBam | Catbox |
|---|---|---|---|---|
| used for | photos | photos | photos | video parts only |
| access | official API v2 | web upload flow (no API) | web upload flow (no API) | simple POST API, anonymous |
| size limit | 10 MB | 10 MiB | ~1 MB (nginx answers 413 above ~1 MiB, measured 2026-12-07) | ~200 MB (the app uses 190 MiB per part) |
| formats | jpg, png, gif, webp | jpg, png, gif | jpg, png, gif | `.part` files (raw video byte ranges) |
| galleries on the host | no (local only) | yes | yes | no (local only) |
| parallel uploads | 2 | 2 | 1 per gallery | 1 (Catbox is sensitive to bursts) |
| adult content flag | `content_type=1` | `content_type=2` | `nsfw` session | not needed (adult content is allowed) |
### Pixhost
- `POST https://api.pixhost.to/images` (multipart `img`, `content_type`, `max_th_size=350`, `include_manage_url=1`) returns JSON with the page URL, the thumbnail and `manage_url` (the delete link).
- The direct image link comes from the show page (`GET` page URL).
- Pixhost galleries accept uploads for only ~24 h and stay private until they are finalized. Images are therefore uploaded on their own, and the gallery exists only in the local DB.
- Never send `optimize_for_web`: it re-encodes the image and the SHA-256 check would fail.
### Imgbox
- `GET /` gives the `csrf-token` meta tag (cached per session and fetched again after an error).
- `POST /ajax/token/generate` (`gallery`, `gallery_title`, `comments_enabled=0`) returns `token_id`/`token_secret` and, for a gallery, `gallery_id`/`gallery_secret`. Gallery link: `/g/<gallery_id>`. Edit link: `/upload/edit/<token_id>/<token_secret>`.
- `POST /upload/process` (multipart with the tokens, `content_type` and the file) returns JSON with the page link and the thumbnail. The direct link comes from the image page.
### ImageBam
- `GET /` gives the `csrf-token`. The cookies `sfw_inter=1` and `nsfw_inter=1` skip the interstitial page.
- `POST /upload/session` (with `gallery`/`gallery_title` for a gallery) returns `data` (upload token) and `session`. HTTP 419 means the CSRF token expired: it is fetched again.
- `POST /upload` (`_token`, `data`, `files[0]`) only answers `success`. The result is read from `GET /upload/complete?session=…`, whose media list is newest first. The newest entry must have the uploaded file name. This is why uploads into one gallery run one at a time.
- The direct link comes from the `/view` page. The gallery link (`#gallery-name`) is found on the complete page; if it is missing there, it is taken from the complete page of a later upload into the same gallery.
### Catbox
- `POST https://catbox.moe/user/api.php` with the multipart fields `reqtype=fileupload` and `fileToUpload`. Without a `userhash` the upload is anonymous.
- The response is plain text: the `https://files.catbox.moe/…` URL on success, an error message otherwise. The app accepts only a URL as success and treats everything else as an error.
- The limit is about 200 MB per file (from third-party sources, not confirmed). The app uses 190 MiB, which is the video part size. HTTP 413 lowers the learned limit like on the other hosts.
- Catbox stores **video parts only** (one copy of every part). The provider accepts nothing but `.part` files, so a photo can never be sent there; photos are not loaded from, synced to or exported with Catbox links. Database schema v5 removed the Catbox copies of photos stored by older versions.
- There are no galleries, no thumbnail URL and no delete link; galleries stay local. The direct link is the only link.
- Catbox sometimes answers an upload with HTTP 200 and an empty body instead of a link (a known Catbox server problem, usually under load). The app treats this as temporary, retries with back-off and uploads only one file at a time. The file may have been stored without a link; retrying can leave an orphan on Catbox.
- File bytes are stored unchanged, so the SHA-256 check works. Video and adult content are allowed. Blocked file types are `.exe`, `.scr`, `.cpl`, `.doc*` and `.jar`.
- Rules and risks: no commercial use and no full TV/anime episodes. Anonymous files that are not accessed for 2 years are deleted automatically. There is no way to delete a file early, and a lost link cannot be recovered.
### Own storage
Backblaze B2 and Bunny Storage are switched on separately for photos and for videos in Settings → Hosts. Without saved access data they count as off. The access data is kept unencrypted in `settings.json` on the device and in exports made with "Include passwords, edit and delete links" (on by default), so keep such a file private.
- Photos: an extra copy, 2 image hosts are still required. Videos: one whole file per video (only Catbox uses parts). The status of a video counts hosts: "Backed up 2/2" is for example Catbox and Bunny; switched off hosts are not counted.
- **Encryption** (the same switch as for image hosts) is decided when a file is uploaded. Every file gets its own random key and is sealed in 64 KiB AES-256-GCM blocks, so a video can be played from any place. File names are random. The keys are in the library database and in `.cgallery` exports; **without them the files cannot be opened**.
- **Sync** offers to upload what is missing and shows the size and the approximate price first. A video that is not on this computer is read from another host piece by piece. Copies missing on Catbox are restored from your storage and the other way round.
- Videos play from your storage first (Bunny, then Backblaze) and from Catbox when that fails. Removing an item or a gallery deletes its files from the storage too unless the box in the confirmation is unticked. A photo replaced by a new file of the same name loses its old copy once the new one is stored. Libraries imported on more devices share the same files, so a deletion counts for all of them. Deletions that fail wait in `storage-delete.json` and are tried again after a restart.
- Backblaze B2: native API v4 with an application key for one bucket (read and write). Files over 96 MiB use the large file API, pieces are prepared in a temporary file.
- Bunny Storage: HTTP storage API with the name, hostname and password of the storage. A file is sent in one request, an interrupted one starts again. Reading a part of a file is not documented by Bunny, so the **Test** button checks it with a small file that it deletes again.

### Risks
- Imgbox and ImageBam have no public API. A change in their HTML or JSON is reported as `formatChanged`. The fixtures in `tests/` show which parser broke.
- Hosts can delete images or go offline. This is why every image is kept on at least 2 hosts and the original stays in the local cache.
- Some hosts return a placeholder image instead of an error. The SHA-256 check rejects it and the next host is tried.
- HTTP 429 is handled as rate limiting, with growing back-off.
- Catbox deletes anonymous files after 2 years without access and has no galleries, thumbnails or delete links. Its rules forbid commercial use and full TV/anime episodes.

## Third-party components
Cloud Gallery is a single static binary; these components are compiled into it.
| Component | Version | License | Where |
|---|---|---|---|
| SDL | 3.4.22 | zlib | window, input, rendering, file dialogs, Android glue (compiler image) |
| libcurl | 8.23.0 | curl (MIT-style) | HTTP (compiler image) |
| Mbed TLS | 3.6.8 | Apache-2.0 | TLS, SHA-256 (compiler image) |
| SQLite | 3.55.0 | public domain | database (compiler image) |
| FFmpeg | 8.1.4 | LGPL-2.1-or-later | video demuxing, decoding, scaling and audio conversion (compiler image) |
| dav1d | 1.5.5 | BSD-2-Clause | AV1 video decoding (compiler image) |
| gumbo-parser | 0.13.0 | Apache-2.0 | HTML parsing (`third_party/gumbo`) |
| stb_image, stb_image_write, stb_truetype, stb_rect_pack | latest | public domain / MIT | images, fonts (`third_party/stb`) |
| NanoSVG | latest | zlib | icons (`third_party/nanosvg`) |
| nlohmann/json | 3.12.0 | MIT | JSON (`third_party/nlohmann`) |
| doctest | 2.5.3 | MIT | unit tests only (`third_party/doctest`) |
| Inter | 4.1 | SIL Open Font License 1.1 (`assets/fonts/OFL.txt`) | UI font |
| Mozilla CA certificate bundle (via curl.se) | 2026 | MPL-2.0 | trusted root certificates (`assets/cacert.pem`) |

## License
Cloud Gallery is released under the [MIT License](LICENSE).
