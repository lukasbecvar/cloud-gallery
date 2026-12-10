#include "app/Views.h"
#include "core/Log.h"
#include "core/Util.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace cg
{
    namespace
    {
        void setFullscreen(App &app, SDL_Window *w, bool on)
        {
            (void)app;
            SDL_SetWindowFullscreen(w, on);
        }

        std::string formatVideoTime(double seconds)
        {
            if (!std::isfinite(seconds) || seconds < 0)
            {
                seconds = 0;
            }
            const int whole = int(seconds);
            const int h = whole / 3600, m = (whole % 3600) / 60, s = whole % 60;
            char buf[32];
            if (h > 0)
            {
                std::snprintf(buf, sizeof buf, "%d:%02d:%02d", h, m, s);
            }
            else
            {
                std::snprintf(buf, sizeof buf, "%d:%02d", m, s);
            }
            return buf;
        }
    }

    void drawVideoViewer(App &app, Ui &ui, const ImageItem &it)
    {
        Gfx &g = ui.g;
        const Theme &t = ui.t;
        auto &v = app.m_viewer;
        const bool fullscreen = (SDL_GetWindowFlags(app.m_window) & SDL_WINDOW_FULLSCREEN) != 0;
        const bool inputOk = ui.inputOk();
        const Color white = Color::rgb(0xffffff), dimWhite = Color::rgb(0xcfd5e2);
        const float infoW = v.info ? std::min(360.f, ui.W * 0.45f) : 0.f;
        const Rect stage{0, 0, ui.W - infoW, ui.H};
        g.fillRect({0, 0, ui.W, ui.H}, Color::rgb(0x000000));

        if (app.m_videoImageId != it.row.id)
        {
            const bool wantPlaying = v.playing || v.slideshow;
            app.resetVideo(false);
            v.playing = false;
            app.m_videoImageId = it.row.id;
            if (auto stream = app.videoRestoring(it.row.id) ? nullptr : app.streamSource(it.row.id))
            {
                app.startStream(it.row.id, stream, wantPlaying); // remote-only: play while reading the parts, no full download
            }
            else if (!app.videoRestoring(it.row.id)) // a download already in progress will deliver its result; do not restart it
            {
                app.requestVideoSource(it.row.id, [&app, id = it.row.id, wantPlaying](std::string source, std::string sourceError)
                {
                    if (app.m_videoImageId != id || !app.m_viewer.open)
                    {
                        return;
                    }
                    if (source.empty())
                    {
                        app.m_videoError = sourceError.empty() ? "Video original is not available locally or on Catbox" : sourceError;
                        if (app.m_videoError.empty())
                        {
                            app.m_videoError = "Video original is not available locally or on Catbox";
                        }
                        log::warn("video", app.m_videoError);
                    }
                    else
                    {
                        app.m_videoSource = source;
                        if (endsWith(source, ".download"))
                        {
                            app.m_videoTempFile = source; // video cache off: removed when the video closes
                        }
                        app.m_videoPlayer = std::make_unique<VideoPlayer>();
                        std::string error;
                        if (!app.m_videoPlayer->open(source, &error))
                        {
                            app.m_videoError = error.empty() ? "Cannot start video playback" : error;
                            log::warn("video", "Cannot start player: " + app.m_videoError + "; source=" + source);
                            app.m_videoPlayer.reset();
                        }
                    }
                    if (wantPlaying && app.m_videoPlayer)
                    {
                        app.m_videoPlayer->play();
                        app.m_viewer.playing = true;
                    }
                });
            }
        }

        VideoPlayer *player = app.m_videoPlayer.get();
        const bool active = player && player->isOpen();
        if (active && player->finished())
        {
            player->pause();
            v.playing = false;
        }
        if (active)
        {
            std::vector<uint8_t> rgba;
            int w = 0, h = 0;
            uint64_t serial = 0;
            if (player->frame(rgba, w, h, serial))
            {
                if (!app.m_videoTex || app.m_videoW != w || app.m_videoH != h)
                {
                    if (app.m_videoTex)
                    {
                        SDL_DestroyTexture(app.m_videoTex);
                    }
                    app.m_videoTex = SDL_CreateTexture(g.renderer(), SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STREAMING, w, h);
                    app.m_videoW = w;
                    app.m_videoH = h;
                    if (app.m_videoTex)
                    {
                        SDL_SetTextureBlendMode(app.m_videoTex, SDL_BLENDMODE_BLEND);
                        SDL_SetTextureScaleMode(app.m_videoTex, SDL_SCALEMODE_LINEAR);
                    }
                }
                if (app.m_videoTex)
                {
                    SDL_UpdateTexture(app.m_videoTex, nullptr, rgba.data(), w * 4);
                    app.m_videoSerial = serial;
                }
                if (!app.m_posterWanted.empty() && app.m_posterWanted == it.row.sha256)
                {
                    // the first frame of a streamed video becomes its poster (the list never downloads videos for that)
                    Bitmap frame;
                    frame.w = w;
                    frame.h = h;
                    frame.rgba = rgba;
                    app.m_posterWanted.clear();
                    ImageLoader *loader = app.m_loader.get();
                    auto alive = app.m_alive;
                    const std::string sha = it.row.sha256, id = it.row.id;
                    app.m_preparePool->submit([loader, alive, sha, id, &app, frame = std::move(frame)]
                    {
                        loader->savePoster(sha, frame);
                        MainQueue::post([alive, id, &app]
                        {
                            if (*alive)
                            {
                                app.retryTexture(id, 256);
                                app.retryTexture(id, 512);
                            }
                        });
                    });
                }
            }
        }
        v.playing = active && player->playing();

        const double now = SDL_GetTicks() / 1000.0;
        const double position = active ? player->position() : 0.0;
        const double duration = active ? player->duration() : 0.0;
        auto close = [&]
        {
            app.resetVideo(false);
            v.playing = false;
            v.slideshow = false;
            v.open = false;
            if (v.enteredFullscreen)
            {
                setFullscreen(app, app.m_window, false);
                v.enteredFullscreen = false;
            }
        };
        auto toggle = [&]
        {
            if (!active)
            {
                return;
            }
            if (player->finished() || (duration > 0 && position >= duration - 0.05))
            {
                player->seek(0); // play again from the start
            }
            if (player->playing())
            {
                player->pause();
                v.playing = false;
            }
            else
            {
                player->play();
                v.playing = true;
            }
            v.flashAt = now;
            v.flashPlay = v.playing;
        };
        auto seekTo = [&](double seconds)
        {
            if (active)
            {
                player->seek(std::clamp(seconds, 0.0, duration > 0 ? duration : seconds));
            }
        };
        auto setVolume = [&](float volume)
        {
            if (active)
            {
                player->setVolume(std::clamp(volume, 0.f, 1.f));
                v.muted = false;
            }
        };
        auto toggleMute = [&]
        {
            if (!active)
            {
                return;
            }
            if (v.muted || player->volume() <= 0.001f)
            {
                player->setVolume(v.volumeBeforeMute > 0.01f ? v.volumeBeforeMute : 1.f);
                v.muted = false;
            }
            else
            {
                v.volumeBeforeMute = player->volume();
                player->setVolume(0);
                v.muted = true;
            }
        };
        auto toggleFullscreen = [&]
        {
            setFullscreen(app, app.m_window, !fullscreen);
            v.enteredFullscreen = !fullscreen;
        };

        // the controls float over the picture: always shown while paused or loading, hidden after a moment of playback
        const Rect controlsR{stage.x, stage.bottom() - 96, stage.w, 96};
        const bool overControls = controlsR.contains(ui.in.mx, ui.in.my) || ui.in.my < 56;
        if (!v.playing || !active || overControls || ui.menuOpen())
        {
            v.uiVisible = true;
            v.lastMove = now;
            ui.setCursor(SDL_SYSTEM_CURSOR_DEFAULT);
        }
        const float ua = ui.anim(ui.id("video-ui"), v.uiVisible ? 1.f : 0.f, 12.f);

        // picture: fit the whole stage keeping the aspect ratio (scaled up as well), or fill it and crop
        const int iw = std::max(1, app.m_videoW > 0 ? app.m_videoW : it.row.width);
        const int ih = std::max(1, app.m_videoH > 0 ? app.m_videoH : it.row.height);
        const float fit = std::min(stage.w / float(iw), stage.h / float(ih));
        const float fill = std::max(stage.w / float(iw), stage.h / float(ih));
        const float scale = ui.anim(ui.id("video-scale"), v.videoFill ? fill : fit, 14.f);
        const float dispW = iw * scale, dispH = ih * scale;
        const Rect picture{stage.cx() - dispW / 2, stage.cy() - dispH / 2, dispW, dispH};
        g.pushClip(stage);
        if (app.m_videoTex)
        {
            g.imageExact(app.m_videoTex, picture);
        }
        else
        {
            TexEntry *thumb = app.texture(it.row.id, 512);
            if (thumb && thumb->tex)
            {
                g.imageExact(thumb->tex, picture, 0.65f);
            }
        }
        g.popClip();

        // click toggles playback, double click toggles full screen (the first click of it is undone)
        const Rect hitR{stage.x, stage.y + 56, stage.w, std::max(0.f, stage.h - 56 - 96)};
        const Ui::Hit sh = ui.interact(ui.id("video-stage"), hitR);
        if (sh.doubleClicked)
        {
            toggleFullscreen();
            toggle();
            v.suppressClick = true;
        }
        else if (sh.clicked)
        {
            if (v.suppressClick)
            {
                v.suppressClick = false;
            }
            else
            {
                toggle();
            }
        }

        const VideoRestore *restore = app.videoRestore(it.row.id);
        const bool restoring = restore && restore->state == VideoRestore::State::Running;
        if (!active && app.m_videoTex == nullptr && app.m_videoError.empty())
        {
            Views::spinner(ui, stage.cx(), stage.cy() - 20, 14, dimWhite);
        }
        if (restoring)
        {
            const int64_t received = restore->received.load();
            const int64_t total = restore->total.load();
            const int part = restore->part.load();
            const int parts = restore->parts.load();
            const float p = restore->progress();
            std::string status = "Downloading video parts…";
            if (parts > 0)
            {
                status += " " + std::to_string(std::clamp(part, 1, parts)) + "/" + std::to_string(parts);
            }
            if (total > 0)
            {
                status += " · " + std::to_string(int(std::lround(p * 100))) + "%";
                status += " · " + formatSize(received) + " / " + formatSize(total);
            }
            g.textIn(FontWeight::Regular, 14, {stage.x + 20, stage.cy() + 32, stage.w - 40, 24}, status, dimWhite, 1);
            const Rect bar{stage.x + std::max(60.f, stage.w * 0.2f), stage.cy() + 62, std::max(1.f, stage.w * 0.6f - 0.f), 6};
            g.fillRect(bar, Color::rgb(0xffffff, 0x30), 3);
            g.fillRect({bar.x, bar.y, bar.w * p, bar.h}, t.accent, 3);
        }
        else if (!app.m_videoError.empty())
        {
            g.icon("alert", {stage.cx() - 16, stage.cy() - 54, 32, 32}, dimWhite);
            g.textIn(FontWeight::Regular, 14, {stage.x + 20, stage.cy() - 12, stage.w - 40, 24}, app.m_videoError, dimWhite, 1);
            if (ui.button(ui.id("video-retry"), {stage.cx() - 50, stage.cy() + 22, 100, 32}, "Retry", "", ButtonStyle::Ghost))
            {
                app.resetVideo(true);
                v.playing = false;
            }
        }
        else if (active && !player->playing())
        {
            // big play button in the middle while paused
            const float bs = 76;
            const Rect br{stage.cx() - bs / 2, stage.cy() - bs / 2, bs, bs};
            g.fillRect(br, Color::rgb(0x000000, 0x8c), bs / 2);
            g.icon("play", br.inset(22), white);
        }
        if (active && player->playing() && now - v.flashAt < 0.5) // short feedback after a click
        {
            const float fa = float(1.0 - (now - v.flashAt) / 0.5);
            const float bs = 64 + 16 * (1 - fa);
            const Rect br{stage.cx() - bs / 2, stage.cy() - bs / 2, bs, bs};
            g.fillRect(br, Color::rgb(0x000000, uint8_t(0x8c * fa)), bs / 2);
            g.icon(v.flashPlay ? "play" : "pause", br.inset(bs * 0.3f), white.alpha(fa));
        }

        if (ua > 0.01f)
        {
            // bottom controls
            g.gradientV({stage.x, stage.bottom() - 150, stage.w, 150}, Color::rgb(0x000000, 0), Color::rgb(0x000000, uint8_t(0xc8 * ua)));
            const Rect seekR{stage.x + 16, stage.bottom() - 82, stage.w - 32, 22};
            const Ui::Id seekId = ui.id("video-seek");
            const Ui::Hit seekHit = ui.interact(seekId, seekR);
            const bool seekHot = seekHit.hovered || seekHit.held;
            const float th = ui.anim(seekId ^ 1, seekHot ? 6.f : 4.f, 20.f);
            const Rect track{seekR.x, seekR.cy() - th / 2, seekR.w, th};
            float f = duration > 0 ? float(position / duration) : 0.f;
            if (active && duration > 0 && seekHit.held && ui.in.down[0])
            {
                f = std::clamp((ui.in.mx - track.x) / track.w, 0.f, 1.f);
                seekTo(f * duration);
            }
            g.fillRect(track, Color::rgb(0xffffff, uint8_t(0x40 * ua)), th / 2);
            if (seekHit.hovered && duration > 0)
            {
                const float hf = std::clamp((ui.in.mx - track.x) / track.w, 0.f, 1.f);
                g.fillRect({track.x, track.y, track.w * hf, th}, Color::rgb(0xffffff, uint8_t(0x30 * ua)), th / 2);
                const std::string at = formatVideoTime(hf * duration);
                const float tw = g.textWidth(FontWeight::SemiBold, 12, at) + 14;
                const Rect tip{std::clamp(ui.in.mx - tw / 2, seekR.x, seekR.right() - tw), seekR.y - 28, tw, 22};
                g.fillRect(tip, Color::rgb(0x11141a, uint8_t(0xe0 * ua)), 4);
                g.textIn(FontWeight::SemiBold, 12, tip, at, white.alpha(ua), 1);
                ui.setCursor(SDL_SYSTEM_CURSOR_POINTER);
            }
            g.fillRect({track.x, track.y, track.w * f, th}, t.accent.alpha(ua), th / 2);
            if (seekHot)
            {
                g.fillRect({track.x + track.w * f - 7, track.cy() - 7, 14, 14}, t.accent.alpha(ua), 7);
            }

            float x = stage.x + 12;
            const float y = stage.bottom() - 52;
            auto btn = [&](const char *icon, const char *tip, const char *idName, float size = 36)
            {
                const bool pressed = ui.iconButton(ui.id(idName), {x, y, size, size}, icon, tip, white.alpha(ua), Color::rgb(0xffffff, 0x26));
                x += size + 4;
                return pressed;
            };
            if (btn(v.playing ? "pause" : "play", v.playing ? "Pause (Space)" : "Play (Space)", "video-play"))
            {
                toggle();
            }
            if (btn("chevron-left", "Back 10 s (J)", "video-back"))
            {
                seekTo(position - 10);
            }
            if (btn("chevron-right", "Forward 10 s (L)", "video-forward"))
            {
                seekTo(position + 10);
            }
            const float volume = active ? player->volume() : 0.f;
            if (btn(volume <= 0.001f ? "volume-x" : "volume", volume <= 0.001f ? "Unmute (M)" : "Mute (M)", "video-mute"))
            {
                toggleMute();
            }
            if (stage.w > 560)
            {
                float vol = volume;
                if (ui.slider(ui.id("video-volume"), {x - 2, y + 9, 96, 18}, vol, 0.f, 1.f, 0.01f))
                {
                    setVolume(vol);
                }
                x += 100;
            }
            const std::string timeText = formatVideoTime(position) + " / " + formatVideoTime(duration);
            g.textIn(FontWeight::Regular, 13, {x + 8, y, 140, 36}, timeText, dimWhite.alpha(ua));

            float rx = stage.right() - 12;
            auto rbtn = [&](const char *icon, const char *tip, const char *idName)
            {
                rx -= 40;
                return ui.iconButton(ui.id(idName), {rx, y, 36, 36}, icon, tip, white.alpha(ua), Color::rgb(0xffffff, 0x26));
            };
            if (rbtn(fullscreen ? "minimize" : "maximize", fullscreen ? "Exit full screen (F)" : "Full screen (F)", "video-fs"))
            {
                toggleFullscreen();
            }
            if (rbtn(v.videoFill ? "zoom-out" : "zoom-in", v.videoFill ? "Fit to screen (Z)" : "Fill the screen, crop the edges (Z)", "video-fill"))
            {
                v.videoFill = !v.videoFill;
            }
            if (rbtn("info", "Info (I)", "video-info"))
            {
                v.info = !v.info;
            }

            // top bar
            const Rect top{stage.x, 0, stage.w, 56};
            g.gradientV(top, Color::rgb(0x000000, uint8_t(0xb0 * ua)), Color::rgb(0x000000, 0));
            if (ui.iconButton(ui.id("video-close"), {top.right() - 48, 9, 38, 38}, "close", "Close (Esc)", white.alpha(ua), Color::rgb(0xffffff, 0x26)))
            {
                close();
                return;
            }
            g.textIn(FontWeight::Regular, 14, {top.x + 18, 14, top.w - 90, 26}, it.row.originalFilename, Color::rgb(0xeef0f5).alpha(ua), 0, true);
        }

        if (inputOk && !ui.menuOpen())
        {
            for (SDL_Keycode k : ui.in.keys)
            {
                switch (k)
                {
                    case SDLK_LEFT: seekTo(position - 5); break;
                    case SDLK_RIGHT: seekTo(position + 5); break;
                    case SDLK_J: seekTo(position - 10); break;
                    case SDLK_L: seekTo(position + 10); break;
                    case SDLK_HOME: seekTo(0); break;
                    case SDLK_END: seekTo(duration); break;
                    case SDLK_SPACE:
                    case SDLK_K: toggle(); break;
                    case SDLK_UP: setVolume((active ? player->volume() : 0.f) + 0.05f); break;
                    case SDLK_DOWN: setVolume((active ? player->volume() : 0.f) - 0.05f); break;
                    case SDLK_M: toggleMute(); break;
                    case SDLK_Z: v.videoFill = !v.videoFill; break;
                    case SDLK_F:
                    case SDLK_F11: toggleFullscreen(); break;
                    case SDLK_I: v.info = !v.info; break;
                    case SDLK_ESCAPE:
                    case SDLK_AC_BACK:
                        if (fullscreen && v.enteredFullscreen)
                        {
                            setFullscreen(app, app.m_window, false);
                            v.enteredFullscreen = false;
                        }
                        else
                        {
                            close();
                            return;
                        }
                        break;
                    default:
                        if (k >= SDLK_0 && k <= SDLK_9 && duration > 0)
                        {
                            seekTo(duration * double(k - SDLK_0) / 10.0); // 0–9: jump to 0–90 %
                        }
                        break;
                }
            }
        }

        if (v.info)
        {
            const Rect p{ui.W - infoW, 0, infoW, ui.H};
            g.fillRect(p, Color::rgb(0x14171e));
            float py = 22;
            const float px = p.x + 20, pw = infoW - 40;
            py += g.textBlock(FontWeight::SemiBold, 17, {px, py, pw, 80}, it.row.originalFilename, white) + 6;
            g.text(FontWeight::Regular, 13, px, py, std::to_string(it.row.width) + " × " + std::to_string(it.row.height) + "  ·  " + formatSize(it.row.sizeBytes), Color::rgb(0xb7becc));
            py += 22;
            g.text(FontWeight::Regular, 12, px, py, "Video  ·  " + formatVideoTime(duration) + "  ·  " + std::to_string(it.parts.size()) + (it.parts.size() == 1 ? " part" : " parts"), Color::rgb(0xb7becc));
            py += 32;
            g.text(FontWeight::SemiBold, 11, px, py, "CATBOX PARTS", Color::rgb(0xa3abbb));
            py += 24;
            const std::string allLinks = app.imageCode(it, "links");
            if (ui.button(ui.id("video-copy-parts"), {px, py, pw, 32}, "Copy all part links", "copy", ButtonStyle::Ghost))
            {
                app.copy(allLinks, "all video part links");
            }
            py += 42;
            int index = 0;
            for (const MediaPart &part : it.parts)
            {
                std::string status = "queued";
                std::string url;
                for (const PartHostRow &h : it.partHosts)
                {
                    if (h.partId != part.id)
                    {
                        continue;
                    }
                    status = h.status == HostStatus::Ok ? "stored" : h.status == HostStatus::Failed ? "failed" : h.status == HostStatus::Uploading ? "uploading" : h.status == HostStatus::Skipped ? "skipped" : "queued";
                    url = h.url;
                    break;
                }
                const float cardH = 48;
                g.fillRect({px, py, pw, cardH}, Color::rgb(0x1f2430), t.radius);
                g.textIn(FontWeight::SemiBold, 12, {px + 10, py + 5, pw - 20, 18}, "Part " + std::to_string(index + 1) + "  ·  " + status, white);
                g.textIn(FontWeight::Regular, 11, {px + 10, py + 25, pw - 20, 16}, url.empty() ? formatSize(part.sizeBytes) : url, Color::rgb(0xb7becc), 0, true);
                if (!url.empty() && ui.iconButton(ui.id("video-part-copy", uint64_t(index)), {px + pw - 34, py + 8, 30, 30}, "copy", "Copy part link", white))
                {
                    app.copy(url, "video part link");
                }
                py += cardH + 6;
                ++index;
                if (py > p.bottom() - 50)
                {
                    break;
                }
            }
            g.textBlock(FontWeight::Regular, 11, {px, p.bottom() - 44, pw, 36}, "Space/K play · ←/→ 5 s · J/L 10 s · 0–9 jump · ↑/↓ volume · M mute · Z fill · F full screen · I info", Color::rgb(0x98a0b1));
        }
        ui.redraw();
    }

    void ViewerView::draw(App &app, Ui &ui)
    {
        Gfx &g = ui.g;
        const Theme &t = ui.t;
        auto &v = app.m_viewer;
        if (app.m_images.empty())
        {
            v.open = false;
            return;
        }
        v.index = std::clamp(v.index, 0, int(app.m_images.size()) - 1);
        app.m_chrome.titleH = 0; // the viewer covers the title bar: its buttons must stay clickable
        const double now = SDL_GetTicks() / 1000.0;
        const bool fullscreen = (SDL_GetWindowFlags(app.m_window) & SDL_WINDOW_FULLSCREEN) != 0;
        const bool inputOk = ui.inputOk();
        const Color white = Color::rgb(0xffffff), dimWhite = Color::rgb(0xcfd5e2);

        auto close = [&]
        {
            app.resetVideo(false);
            v.open = false;
            v.playing = false;
            v.slideshow = false;
            if (v.enteredFullscreen)
            {
                setFullscreen(app, app.m_window, false);
                v.enteredFullscreen = false;
            }
        };
        auto go = [&](int idx)
        {
            const int n = int(app.m_images.size());
            if (n == 0)
            {
                return;
            }
            idx = (idx % n + n) % n; // next after the last image goes back to the first (and vice versa)
            if (idx != v.index)
            {
                app.resetVideo(false);
                v.playing = false; // the video of the previous item; the slideshow keeps running
                v.index = idx;
                v.zoom = 1;
                v.panX = v.panY = 0;
                v.lastSlide = now; // every slide gets its full time, also after stepping by hand
            }
        };

        if (inputOk && (ui.in.moved || ui.in.pressed[0] || !ui.in.keys.empty()))
        {
            v.lastMove = now;
            v.uiVisible = true;
        }
        if (now - v.lastMove > 2.5 && !v.info && !ui.menuOpen())
        {
            v.uiVisible = false;
        }
        else
        {
            ui.redraw();
        }
        if (!v.uiVisible)
        {
            ui.setCursor(SDL_SYSTEM_CURSOR_COUNT); // main() hides the cursor for this value
        }

        if (v.slideshow)
        {
            // photos stay for the interval; a local video plays to its end; a video that is only on Catbox is skipped (it downloads only when opened by hand)
            auto local = [&](const ImageItem &item)
            {
                return !isVideoMime(item.row.mime) || (!item.row.stagedPath.empty() && fileExists(item.row.stagedPath)) || fileExists(app.m_loader->fullPath(item.row.sha256));
            };
            auto next = [&]
            {
                const int n = int(app.m_images.size());
                for (int step = 1; step <= n; ++step)
                {
                    const int idx = (v.index + step) % n;
                    if (local(app.m_images[size_t(idx)]))
                    {
                        go(idx);
                        return;
                    }
                }
            };
            const ImageItem &current = app.m_images[size_t(v.index)];
            if (!isVideoMime(current.row.mime))
            {
                if (now - v.lastSlide >= v.interval)
                {
                    next();
                }
            }
            else if (!local(current) || !app.m_videoError.empty())
            {
                if (now - v.lastSlide >= 1.0)
                {
                    next();
                }
            }
            else if (app.m_videoPlayer && app.m_videoImageId == current.row.id && app.m_videoPlayer->isOpen() && app.m_videoPlayer->finished())
            {
                next();
            }
            ui.redraw();
        }
        if (v.playing)
        {
            ui.redraw();
        }

        const ImageItem &it = app.m_images[size_t(v.index)];
        if (isVideoMime(it.row.mime))
        {
            drawVideoViewer(app, ui, it);
            return;
        }
        const float infoW = v.info ? std::min(340.f, ui.W * 0.8f) : 0.f;
        const Rect stage{0, 0, ui.W - infoW, ui.H};
        g.fillRect({0, 0, ui.W, ui.H}, Color::rgb(0x000000));
        TexEntry *full = app.texture(it.row.id, 0);
        TexEntry *thumb = full->tex ? nullptr : app.texture(it.row.id, 512);
        const float iw = float(std::max(1, it.row.width)), ih = float(std::max(1, it.row.height));
        const float base = std::min({stage.w / iw, stage.h / ih, 1.f});
        const float maxZoom = std::max(4.f, 3.f / base);
        const float dispW = iw * base * v.zoom, dispH = ih * base * v.zoom;
        auto clampPan = [&]
        {
            const float mx = std::max(0.f, (iw * base * v.zoom - stage.w) / 2), my = std::max(0.f, (ih * base * v.zoom - stage.h) / 2);
            v.panX = std::clamp(v.panX, -mx, mx);
            v.panY = std::clamp(v.panY, -my, my);
        };
        auto zoomAt = [&](float nz, float px, float py)
        {
            nz = std::clamp(nz, 1.f, maxZoom);
            const float cx = stage.cx() + v.panX, cy = stage.cy() + v.panY;
            v.panX = px - stage.cx() - (px - cx) * (nz / v.zoom);
            v.panY = py - stage.cy() - (py - cy) * (nz / v.zoom);
            v.zoom = nz;
            if (nz <= 1.001f)
            {
                v.panX = v.panY = 0;
            }
            clampPan();
        };

        // overlay controls (arrows, top bar, filmstrip) are drawn after the stage, so the stage must not take clicks meant for them: otherwise it grabs the press and a quick double click zooms
        const int count = int(app.m_images.size());
        // side arrows only in a window; in full screen browse with the ←/→ keys (or swipe)
        const bool arrows = stage.w > 600 && count > 1 && !fullscreen;
        const bool dock = count > 1 && app.m_settings.imageDock; // thumbnail strip (can be turned off in Settings)
        const Rect prevRect{stage.x + 14, stage.cy() - 28, 56, 56}, nextRect{stage.right() - 70, stage.cy() - 28, 56, 56};
        auto overControls = [&]
        {
            if (!v.uiVisible)
            {
                return false;
            }
            const float mx = ui.in.mx, my = ui.in.my;
            if (arrows && (prevRect.contains(mx, my) || nextRect.contains(mx, my)))
            {
                return true;
            }
            if (my < 64)
            {
                return true; // top bar
            }
            if (dock && my > stage.bottom() - 96)
            {
                return true; // image dock
            }
            return false;
        };
        const Ui::Id stageId = ui.id("viewer-stage");
        // a pan/swipe already in progress keeps going even when the pointer crosses a control
        const Ui::Hit sh = (ui.activeId() != stageId && overControls()) ? Ui::Hit{} : ui.interact(stageId, stage);
        // zoom: Ctrl + wheel (Cmd on macOS) or two fingers on touch screens
        if (inputOk && ui.in.ctrl() && stage.contains(ui.in.mx, ui.in.my) && ui.in.wheelY != 0 && !ui.menuOpen())
        {
            zoomAt(v.zoom * std::pow(1.2f, ui.in.wheelY), ui.in.mx, ui.in.my);
            ui.in.wheelY = 0;
        }
        if (ui.in.pinching && inputOk)
        {
            if (v.pinchStartZoom <= 0)
            {
                v.pinchStartZoom = v.zoom;
            }
            zoomAt(v.pinchStartZoom * ui.in.pinchScale, ui.in.pinchX, ui.in.pinchY);
        }
        else
        {
            v.pinchStartZoom = 0;
        }
        static float lastDx = 0, lastDy = 0;
        if (sh.held && ui.in.down[0])
        {
            if (v.zoom > 1.01f)
            {
                v.panX += sh.dx - lastDx;
                v.panY += sh.dy - lastDy;
                clampPan();
            }
            else
            {
                v.slideX = sh.dx;
            }
            lastDx = sh.dx;
            lastDy = sh.dy;
        }
        else
        {
            lastDx = lastDy = 0;
        }
        if (ui.in.released[0] && std::abs(v.slideX) > 0)
        {
            if (v.slideX < -80)
            {
                go(v.index + 1);
            }
            else if (v.slideX > 80)
            {
                go(v.index - 1);
            }
            v.slideX = 0;
        }
        if (sh.clicked && ui.in.touch)
        {
            v.uiVisible = !v.uiVisible;
        }
        if (sh.rightClicked)
        {
            Views::openImageMenu(app, ui, v.index, ui.in.mx, ui.in.my);
        }

        const float slide = ui.anim(ui.id("viewer-slide"), v.slideX, 30.f);
        const Rect img{stage.cx() - dispW / 2 + v.panX + slide, stage.cy() - dispH / 2 + v.panY, dispW, dispH};
        g.pushClip(stage);
        if (full->tex)
        {
            g.imageExact(full->tex, img, ui.anim(ui.id("viewer-fade", std::hash<std::string>{}(it.row.id)), 1.f, 12.f, 0.f));
        }
        else if (thumb && thumb->tex)
        {
            g.imageExact(thumb->tex, img, 0.7f);
        }
        if (full->loading)
        {
            Views::spinner(ui, stage.cx(), stage.cy(), 14, dimWhite);
        }
        else if (!full->tex && !full->error.empty())
        {
            g.icon("alert", {stage.cx() - 16, stage.cy() - 40, 32, 32}, dimWhite);
            g.textIn(FontWeight::Regular, 14, {stage.x, stage.cy(), stage.w, 24}, "The original is currently unavailable on all hosts", dimWhite, 1);
        }
        g.popClip();

        // preload neighbours
        if (count > 1)
        {
            for (int d : {1, -1})
            {
                app.texture(app.m_images[size_t((v.index + d + count) % count)].row.id, 0);
            }
        }

        if (inputOk && !ui.menuOpen())
        {
            for (SDL_Keycode k : ui.in.keys)
            {
                switch (k)
                {
                    case SDLK_LEFT:
                    case SDLK_PAGEUP:
                    case SDLK_BACKSPACE: go(v.index - 1); break;
                    case SDLK_RIGHT:
                    case SDLK_PAGEDOWN: go(v.index + 1); break;
                    case SDLK_HOME: go(0); break;
                    case SDLK_END: go(int(app.m_images.size()) - 1); break;
                    case SDLK_SPACE:
                        v.slideshow = !v.slideshow;
                        v.lastSlide = now;
                        break;
                    case SDLK_F:
                    case SDLK_F11:
                        setFullscreen(app, app.m_window, !fullscreen);
                        v.enteredFullscreen = !fullscreen;
                        break;
                    case SDLK_I: v.info = !v.info; break;
                    case SDLK_ESCAPE:
                    case SDLK_AC_BACK:
                        if (v.zoom > 1.01f)
                        {
                            zoomAt(1, stage.cx(), stage.cy());
                        }
                        else if (fullscreen && v.enteredFullscreen)
                        {
                            setFullscreen(app, app.m_window, false);
                            v.enteredFullscreen = false;
                        }
                        else
                        {
                            close();
                        }
                        break;
                    default: break;
                }
            }
        }

        const float ua = ui.anim(ui.id("viewer-ui"), v.uiVisible ? 1.f : 0.f, 10.f);
        if (ua > 0.02f)
        {
            const Color hb = Color::rgb(0xffffff, 0x2a);
            // side arrows
            if (arrows) // browsing wraps around, so both arrows are always there
            {
                g.fillRect(prevRect, Color::rgb(0x000000, uint8_t(0x50 * ua)), t.radius);
                if (ui.iconButton(ui.id("v-prev"), prevRect, "chevron-left", "Previous (←)", white.alpha(ua), hb))
                {
                    go(v.index - 1);
                }
                g.fillRect(nextRect, Color::rgb(0x000000, uint8_t(0x50 * ua)), t.radius);
                if (ui.iconButton(ui.id("v-next"), nextRect, "chevron-right", "Next (→)", white.alpha(ua), hb))
                {
                    go(v.index + 1);
                }
            }
            // top bar
            const Rect bar{stage.x, 0, stage.w, 64};
            g.gradientV(bar, Color::rgb(0x000000, uint8_t(0xc0 * ua)), Color::rgb(0x000000, 0));
            float x = bar.right() - 10;
            auto btn = [&](const char *icon, const char *tip, const char *idName)
            {
                x -= 40;
                return ui.iconButton(ui.id(idName), {x, 12, 38, 38}, icon, tip, white.alpha(ua), hb);
            };
            if (btn("close", "Close (Esc)", "v-close"))
            {
                close();
            }
            if (btn("more", "More", "v-more"))
            {
                Views::openImageMenu(app, ui, v.index, x - 220, 52);
            }
            if (btn("info", "Info (I)", "v-info"))
            {
                v.info = !v.info;
            }
            if (btn("link", "Copy direct link", "v-link"))
            {
                app.copy(app.imageCode(it, "links"), "direct link");
            }
            if (btn(fullscreen ? "minimize" : "maximize", fullscreen ? "Exit full screen (F)" : "Full screen (F)", "v-fs"))
            {
                setFullscreen(app, app.m_window, !fullscreen);
                v.enteredFullscreen = !fullscreen;
            }
            const float speedX = x - 40;
            if (btn("clock", "Slideshow speed", "v-speed"))
            {
                std::vector<MenuItem> items;
                for (int s : {3, 5, 8, 12, 20})
                {
                    MenuItem m{std::to_string(s) + " seconds", "", [&v, s, now]
                    {
                        v.interval = s;
                        v.slideshow = true;
                        v.lastSlide = now;
                    }};
                    m.checked = v.interval == s;
                    items.push_back(m);
                }
                ui.openMenu(speedX - 120, 52, items, 160);
            }
            if (btn(v.slideshow ? "pause" : "play", v.slideshow ? "Pause slideshow (Space)" : "Play slideshow (Space)", "v-play"))
            {
                v.slideshow = !v.slideshow;
                v.lastSlide = now;
            }
            if (v.zoom > 1.01f)
            {
                const std::string pct = std::to_string(int(std::lround(base * v.zoom * 100))) + " %";
                g.textIn(FontWeight::Regular, 13, {x - 70, 12, 64, 38}, pct, dimWhite.alpha(ua), 2);
                x -= 70;
            }
            g.textIn(FontWeight::Regular, 14, {bar.x + 18, 12, x - bar.x - 30, 38}, it.row.originalFilename + "    " + std::to_string(v.index + 1) + " / " + std::to_string(app.m_images.size()), Color::rgb(0xeef0f5).alpha(ua), 0, true);

            // image dock
            const int n = count;
            if (dock)
            {
                const Rect fb{stage.x, stage.bottom() - 96, stage.w, 96};
                g.gradientV(fb, Color::rgb(0x000000, 0), Color::rgb(0x000000, uint8_t(0xc0 * ua)));
                const float th = 64, gap = 6;
                const float totalW = n * (th + gap) - gap;
                const float stripW = std::min(stage.w - 40, totalW);
                const Rect strip{stage.cx() - stripW / 2, fb.bottom() - 12 - th, stripW, th};
        
                // keep the current thumbnail centred
                const float want = std::clamp(v.index * (th + gap) + th / 2 - stripW / 2, 0.f, std::max(0.f, totalW - stripW));
                const float sx = ui.anim(ui.id("strip-x"), want, 12.f);
                g.pushClip(strip);
                const int first = std::max(0, int(sx / (th + gap)) - 1), last = std::min(n - 1, int((sx + stripW) / (th + gap)) + 1);
                for (int i = first; i <= last; ++i)
                {
                    const Rect tr{strip.x + i * (th + gap) - sx, strip.y, th, th};
                    TexEntry *tt = app.texture(app.m_images[size_t(i)].row.id, 256);
                    if (tt->tex)
                    {
                        g.image(tt->tex, tr, true, 4, Color::rgb(0x000000), (i == v.index ? 1.f : 0.55f) * ua);
                    }
                    else
                    {
                        g.fillRect(tr, Color::rgb(0x2a2f3a, uint8_t(255 * ua)), 4);
                    }
                    if (i == v.index)
                    {
                        g.strokeRect(tr, t.accent.alpha(ua), 4, 2);
                    }
                    if (ui.interact(ui.id("strip", uint64_t(i)), tr).clicked)
                    {
                        go(i);
                    }
                }
                g.popClip();
            }
        }

        if (v.info)
        {
            const Rect p{ui.W - infoW, 0, infoW, ui.H};
            g.fillRect(p, Color::rgb(0x14171e));
            float y = 22;
            const float px = p.x + 20, pw = infoW - 40;
            y += g.textBlock(FontWeight::SemiBold, 17, {px, y, pw, 200}, it.row.originalFilename, white) + 6;
            g.text(FontWeight::Regular, 13, px, y, std::to_string(it.row.width) + " × " + std::to_string(it.row.height) + " px  ·  " + formatSize(it.row.sizeBytes), Color::rgb(0xb7becc));
            y += 22;
            g.text(FontWeight::Regular, 12, px, y, "Added " + formatDateTime(it.row.createdAt), Color::rgb(0xb7becc));
            y += 36;
            g.text(FontWeight::SemiBold, 11, px, y, "BACKUPS ON HOSTS", Color::rgb(0xa3abbb));
            y += 26;
            for (const auto &hostId : app.m_settings.hostOrder)
            {
                for (const auto &h : it.hosts)
                {
                    if (h.hostId != hostId)
                    {
                        continue;
                    }
                    const bool ok = h.status == HostStatus::Ok;
                    const auto errLines = h.error.empty() ? std::vector<std::string>{} : g.wrap(FontWeight::Regular, 12, h.error, pw - 20);
                    const float cardH = 44 + errLines.size() * g.lineHeight(12) + (ok ? 40 : 0);
                    const Rect card{px, y, pw, cardH};
                    g.fillRect(card, Color::rgb(0x1f2430), t.radius);
                    g.text(FontWeight::SemiBold, 14, px + 12, y + 12, app.hostName(h.hostId), white);
                    const std::string chip = ok ? (h.variantSha.empty() ? "stored" : "stored · compressed copy") : h.status == HostStatus::Skipped ? "skipped – too large" : h.status == HostStatus::Failed ? "failed" : h.status == HostStatus::Uploading ? "uploading" : "queued";
                    const Color cc = ok ? t.success : h.status == HostStatus::Failed ? t.danger : h.status == HostStatus::Skipped ? Color::rgb(0xb7becc) : Color::rgb(0xc4b5fd);
                    const float cw = g.textWidth(FontWeight::Regular, 11, chip) + 14;
                    g.fillRect({card.right() - cw - 10, y + 13, cw, 18}, cc.alpha(0.18f), 9);
                    g.textIn(FontWeight::Regular, 11, {card.right() - cw - 10, y + 13, cw, 18}, chip, cc, 1);
                    float yy = y + 40;
                    for (const auto &l : errLines)
                    {
                        g.text(FontWeight::Regular, 12, px + 12, yy, l, Color::rgb(0xfca5a5));
                        yy += g.lineHeight(12);
                    }
                    if (ok)
                    {
                        const std::string page = h.pageUrl.empty() ? h.imageUrl : h.pageUrl;
                        const Ui::Id bid = ui.id("info-host", std::hash<std::string>{}(h.hostId));
                        if (ui.button(bid, {px + 8, yy, 90, 32}, "Direct", "copy", ButtonStyle::Ghost))
                        {
                            app.copy(h.imageUrl, "link " + app.hostName(h.hostId));
                        }
                        if (ui.button(bid ^ 1, {px + 102, yy, 80, 32}, "Page", "", ButtonStyle::Ghost))
                        {
                            app.copy(page, "page " + app.hostName(h.hostId));
                        }
                        if (ui.iconButton(bid ^ 2, {px + 186, yy, 32, 32}, "external", "Open in browser", white))
                        {
                            app.openUrl(page);
                        }
                    }
                    y += cardH + 10;
                }
            }
            y += 10;
            g.textBlock(FontWeight::Regular, 11, {px, y, pw, 80}, "←/→ browse · Ctrl + wheel zoom · Space slideshow · F full screen · I info · Esc close", Color::rgb(0x98a0b1));
        }
    }
}
