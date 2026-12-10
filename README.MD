# Cloud Gallery
A photo and video gallery that uses **free hosts** instead of its own storage: photos go to the image hosts Pixhost, Imgbox
and ImageBam, videos go to **Catbox**. Every photo is kept on at least **two** image hosts, anonymously and without an
account. Every video part is kept on **Catbox** once; Catbox never stores photos. The app keeps a local database of links, downloads media back when it needs it, and verifies image/video-part
SHA-256 checksums. C++20 · custom UI on SDL3 · SQLite · libcurl + Mbed TLS. One static binary for Linux, Windows and Android.

## Preview
![preview](.github/assets/preview.png)

## Build
The host only needs Docker. Everything else is in the compiler image (`Dockerfile`).
```sh
./build.sh            # native Linux binary for this machine -> dist/cloud-gallery
./start.sh            # runs it (builds it first if it is missing)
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
- **No duplicates by name:** adding files to a gallery in any way (Add images, drag and drop, folder import) skips files whose name (case ignored) the gallery already has or that are being added right now; the result message says how many were skipped.
- **Selection and moving:** Ctrl+click toggles an item, Shift+click selects a range, Ctrl+A selects all, Esc clears (on touch: Select in the item menu); while something is selected, clicks toggle. The selection bar moves the items to another gallery, copies their links or removes them. Single items can be moved with Move to gallery… in their menu; their host copies come along.
- **Search:** the search field above the photos (left of the grid/list switch) searches photo and video names across all galleries; the results form their own view (viewer, slideshow, sharing work there), and the gallery list shows galleries whose name matches or that hold a result.
- **Folders:** drop folders on the window or use **Import** next to New gallery in the sidebar (desktop): each folder becomes a gallery with the folder name, with its images and videos (not subfolders). If a gallery with that name exists, the files go into it.
- **Galleries:** create, rename, delete from the app (nothing is deleted on the hosts), cover image, sorting (custom order by dragging, by date, name, size or random), grid or list view, search. The **All images** view shows photos only; videos stay in their galleries and have play badges.
- **Upload:** photos to every enabled photo host (at least 2), videos as parts to Catbox. The queue is stored in the DB, so it survives a crash or closing the app (closing during an upload asks first). Uploads can be paused and resumed with the button next to the upload indicator in the status bar (running uploads finish; the state is kept after a restart). At most 2 parallel uploads per host, with growing back-off after errors. A status bar at the bottom (like the one in IntelliJ) shows the overall state on the left and separate **upload** and **download** indicators with progress on the right; clicking one opens the list of running transfers (video parts from Catbox with part and percentage, images being fetched from the hosts). The red "failed" indicator opens the uploads list with **Retry**, or **Clear** (after a warning) to take failed uploads out of the queue: they are marked skipped and not retried; Sync queues them again only for items with fewer than 2 copies.
- **Privacy:** EXIF/GPS data is removed before uploading (lossless for JPEG).
- **Large files:** the original stays wherever it fits. If a host refuses it and the image would be on fewer than 2 hosts, that host gets a minimally compressed copy. If the image is already on 2 other hosts, the host is marked *skipped* (not an error). Host limits are learned from HTTP 413.
- **Loading:** disk LRU cache (100 MB – 200 GB, 5 GB by default); Settings shows how much of it photos and videos use and can clear everything, photos only or videos only. With **Keep videos in the cache** turned off, videos always stream from Catbox, an uploaded video is not moved into the cache, Save original downloads into a temporary file that is removed afterwards, and turning it off removes the videos from the cache. Clearing never deletes an original that no host stores unchanged (a photo only on re-encoding hosts, a video whose parts are not all on Catbox), then the hosts by priority. Originals are preferred over compressed copies. Some hosts re-encode large files (Imgbox does it near its 10 MiB limit): such a copy fails the SHA-256 check of the original, is then remembered as a modified full-size copy and shown instead of a compressed one, but it is never used as the original for re-uploads. When no host has the exact original any more, an upload that needs it sends the best copy there is (a full-size copy before a compressed one) and records it as that host's copy. The SHA-256 check also catches placeholder images that some hosts return. A CDN that cannot be reached at all is skipped for a minute; a slow download does not count as unreachable.
- **Refresh:** the refresh button or F5 reloads the library, retries images that failed to load and wakes the upload queue.
- **Sync:** checks every photo for a copy on every photo host (Pixhost, Imgbox, ImageBam) and every video part for its Catbox copy, restores photos into the cache in the best resolution there is – the original, or else a full-size copy a host re-encoded, never a compressed one (at most 2 at a time), queues or retries missing copies (a copy that was skipped as too large or cleared is left alone while the photo has 2 other copies), and uses recoverable-failure back-off without repeating permanently rejected uploads. Results and failures, including reasons, are logged; failed operations go to `logs/failed-uploads.log`. Remote-only videos are not downloaded merely to check or repair them. After the update that made Catbox video-only (database schema v5), photos left with fewer than 2 copies are queued on the photo hosts automatically on the first start.
- **Viewer:** browsing wraps around (←/→, arrow buttons, swipe), zoom with Ctrl + wheel or two fingers, panning, full screen (F), slideshow with adjustable speed (it plays videos that are on this computer to the end and skips videos that are only on Catbox, so nothing is downloaded without a click), image dock (thumbnail strip, can be turned off in Settings), backup status panel (I).
- **Sharing:** gallery links, direct links, BBCode, HTML.
- **Library transfer:** export/import of `.cgallery` files, merging without duplicates. Photos carry their image-host links
  (optionally with edit/delete links) and never Catbox links: Catbox photo links in older files are dropped on import, and
  a photo that was only on Catbox is skipped. Split-video exports include ordered `media_parts`, per-part SHA-256 and the
  Catbox `part_hosts` links, not original video bytes. `.bambox` files are imported too, and a BamBox database is taken
  over on first start.
- **Window:** custom title bar, dark and light theme, HiDPI, touch support (long press = menu).
- **Command line:** `--data-dir DIR` (portable mode), `--new-gallery "Name" files…`, `--export/--import file`, `--size WxH`, `--screenshot file.png`, `CG_DEBUG=1`.

## Data
| | Linux | Windows | Android |
|---|---|---|---|
| database, settings, log | `~/.local/share/Cloud Gallery/` | `%APPDATA%\Cloud Gallery\` | app internal storage |
| image cache | `~/.cache/cloud-gallery/` | `%USERPROFILE%\.cache\cloud-gallery\` | `$HOME/.cache/cloud-gallery/` (app-private fallback) |

`--data-dir DIR` uses portable mode and keeps cache in `DIR/cache`. Failed-upload details are in `logs/failed-uploads.log` under the app data directory (`DIR` in portable mode).

## Layout
```
Dockerfile, build.sh, start.sh, clean.sh    build (everything runs in Docker)
scripts/lib.sh                              shared output helpers of the build scripts
.github/workflows/                          CI tests, release packages
src/core     types, utilities (UTF-8, files, SHA-256), log, threads
src/net      HTTP client (libcurl, cookies, multipart, embedded CA bundle), HTML (gumbo)
src/hosts    Pixhost / Imgbox / ImageBam / Catbox + registry
src/db       SQLite + migrations, export/import
src/media    image and video decoding/encoding, EXIF, resizing, compression, FFmpeg player
src/sync     upload queue, image loading and cache
src/ui       custom UI toolkit: drawing, fonts, icons, widgets, scrolling, menus
src/app      app state, screens, viewer, dialogs, main
assets/      fonts, icons, CA bundle (embedded in the binary)
packaging/   .desktop, Debian control, Fedora spec, Android manifest
tests/       doctest + recorded host responses (fixtures)
```

## Adding a host
1. Implement `cg::HostProvider` (`src/hosts/Providers.*`). A video-only host returns `false` from `storesPhotos()`. Calls are blocking and run on worker threads, so they must be thread-safe. Write parsing as static functions with tests on fixtures. Report format changes with `HostError::formatChanged` and size limits with `HostError::Kind::TooLarge`. Never log secrets and never change the image bytes (the SHA-256 check would fail).
2. Register it in `ProviderRegistry`.
3. Document it in the [Hosts](#hosts) section below (upload flow, limits, risks).

## Hosts
All hosts are used anonymously, with no account. The app stores the links (page, direct, thumbnail, edit/delete) in its database. It never changes the file bytes, because loading checks the SHA-256.
Pixhost, Imgbox and ImageBam are the **photo hosts** (Settings → Hosts: which of them get new photos, and the download order).
Catbox is the **video host** only: it stores video parts and is not listed among the photo hosts.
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

### Risks
- Imgbox and ImageBam have no public API. A change in their HTML or JSON is reported as `formatChanged`. The fixtures in `tests/` show which parser broke.
- Hosts can delete images or go offline. This is why every image is kept on at least 2 hosts and the original stays in the local cache.
- Some hosts return a placeholder image instead of an error. The SHA-256 check rejects it and the next host is tried.
- HTTP 429 is handled as rate limiting, with growing back-off.
- Catbox deletes anonymous files after 2 years without access and has no galleries, thumbnails or delete links. Its rules forbid commercial use and full TV/anime episodes.

## Videos
Video files can be added alongside images. FFmpeg probes supported videos, creates a first-frame thumbnail, and drives
in-app playback with **play/pause, seeking, volume, full screen, info, per-part links and save-original**. The
picture always fits the screen (scaled up or down, aspect ratio kept) or, with **Z**, fills it and crops the edges; the
controls float over it and hide during playback. Click plays/pauses, double click toggles full screen; the seek bar shows
the time under the pointer. Keys: Space/K play, ←/→ 5 s, J/L 10 s, 0–9 jump to 0–90 %, ↑/↓ volume, M mute, F full
screen, I info, Esc close. Videos always
go to Catbox, independent of the photo hosts chosen for a gallery.
The original video is copied to local staging. Its raw byte stream is split into ordered ~190 MiB `.part` chunks. Each
part has its own SHA-256 checksum and receives **one Catbox copy**, retrying transient failures per part. A local or
remote original is reconstructed in part order and every part is checked again before playback or saving. Concatenating
the retrieved `.part` chunks in `part_index` order also restores the original video byte-for-byte. Remote restoration runs off the UI thread and shows current part `N/M`, percentage,
downloaded/total bytes and a progress bar, in the viewer and directly in the gallery: grid tiles show a progress ring with
the percentage and `Part N/M`, list rows a small ring and the details; it fades out when done and turns red with the reason
on failure (click to try again). Photos that are being downloaded from a host show an animated placeholder. Remote-only videos are not downloaded for startup prefetch or list thumbnails;
the first frame is kept as a poster in `video-posters/` in the data folder (not in the cache, so clearing the cache keeps
it), otherwise the list shows a "Not downloaded" placeholder. A video that is only on Catbox **streams** when it is opened: the player reads the parts with HTTP Range requests
(Catbox answers them with 206) in 2 MiB blocks, buffers 3 blocks before playback starts, reads 8 blocks (~16 MiB) ahead with 2 parallel downloads,
keeps ~96 MiB for seeking back and saves the
first frame as the poster – nothing is downloaded completely. Full restoration (download, check every part and the
whole file) runs for **Save original…**. Restoration keeps running when you switch to another image; returning
rejoins it without restarting, and matching pending requests share the same download. **Closing or leaving a video does
not cancel it**; the current `.part`, remaining parts, verification and result delivery continue in the background. Cached
or staged videos are untouched. Explicit **Retry**, removing the video or shutting down the app cancels in-flight work;
temporary files are cleaned up.
Catbox applies its rules to every part: anonymous files are deleted after **2 years without access**, there is no early
delete or recovery, and Catbox **forbids commercial use and full TV/anime episodes**. Keep backups. See *Catbox* above
for blocked file types and service restrictions; app-generated video thumbnails stay local.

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
