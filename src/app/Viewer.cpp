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

		// the stage without the room of the shown android navigation bar, the controls move out of its way with it
		Rect clearOfNavBar(const Chrome &c, Ui &ui, const Rect &stage)
		{
			const float l = ui.anim(ui.id("nav-left"), c.navLeft, 14.f), r = ui.anim(ui.id("nav-right"), c.navRight, 14.f), b = ui.anim(ui.id("nav-bottom"), c.navBottom, 14.f);
			return {stage.x + l, stage.y, std::max(1.f, stage.w - l - r), std::max(1.f, stage.h - b)};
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
		const float top0 = app.m_chrome.titleH; // below the title bar, over it only in full screen
		const Rect stage{0, top0, ui.W - infoW, ui.H - top0};
		const Rect ctl = clearOfNavBar(app.m_chrome, ui, stage); // controls stay clear of the navigation bar
		g.fillRect({0, top0, ui.W, ui.H - top0}, Color::rgb(0x000000));

		if (app.m_videoImageId != it.row.id)
		{
			const bool wantPlaying = v.playing || v.slideshow;
			app.resetVideo(false);
			v.playing = false;
			app.m_videoImageId = it.row.id;
			if (auto stream = app.videoRestoring(it.row.id) ? nullptr : app.streamSource(it.row.id))
			{
				app.startStream(it.row.id, stream, wantPlaying); // remote-only: play while reading the parts
			}
			else if (!app.videoRestoring(it.row.id)) // a running download delivers its result, do not restart it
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
							app.m_videoTempFile = source; // video cache off, removed when the video closes
						}
						app.m_videoPlayer = std::make_unique<VideoPlayer>();
						std::string error;
						if (!app.m_videoPlayer->open(source, &error))
						{
							app.m_videoError = error.empty() ? "Cannot start video playback" : error;
							log::warn("video", "cannot start player: " + app.m_videoError + "; source=" + source);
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
					// first frame of a streamed video that is not mostly black or white becomes its poster,
					// a blank one stands in until a better frame plays (looked for up to 20 s in)
					Bitmap frame;
					frame.w = w;
					frame.h = h;
					frame.rgba = rgba;
					const double until = std::min(20.0, player->duration() > 0 ? player->duration() * 0.5 : 20.0);
					const bool last = !isBlankFrame(frame) || player->position() >= until;
					const bool save = last || app.m_posterFallback != it.row.sha256;
					if (last)
					{
						app.m_posterWanted.clear();
						app.m_posterFallback.clear();
					}
					else
					{
						app.m_posterFallback = it.row.sha256;
					}
					if (save)
					{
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

		// controls shown while paused or loading, hidden during playback
		const Rect controlsR{stage.x, ctl.bottom() - 96, stage.w, stage.bottom() - ctl.bottom() + 96};
		const bool touch = ui.in.touch;
		const bool overControls = (!touch || ui.in.down[0]) && (controlsR.contains(ui.in.mx, ui.in.my) || ui.in.my < top0 + 56); // a lifted finger is over nothing
		if (!v.playing || !active || overControls || ui.menuOpen())
		{
			v.uiVisible = true;
			v.lastMove = now;
			ui.setCursor(SDL_SYSTEM_CURSOR_DEFAULT);
		}
		if (touch && v.uiVisible && inputOk && ui.in.down[0])
		{
			v.lastMove = now; // using the shown controls keeps them
		}
		if (touch && v.playing && v.uiVisible && now - v.lastMove > 3.0 && !v.info)
		{
			v.uiVisible = false; // a finger never moves the pointer, hide them after a while
		}
		const float ua = ui.anim(ui.id("video-ui"), v.uiVisible ? 1.f : 0.f, 12.f);
		app.m_chrome.navBar = fullscreen && v.uiVisible; // the navigation bar comes and goes with the controls

		// fit keeping the aspect ratio, or fill and crop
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

		// click toggles playback, double click toggles full screen
		// touch: a tap in the middle (where the play button sits) pauses or plays, anywhere else it shows or hides the controls
		const bool touchHidden = touch && !v.uiVisible;
		const float centreR = std::clamp(std::min(stage.w, stage.h) * 0.16f, 56.f, 96.f);
		const Rect centre{stage.cx() - centreR, stage.cy() - centreR, centreR * 2, centreR * 2};
		const Rect hitR = touchHidden ? stage : Rect{stage.x, stage.y + 56, stage.w, std::max(0.f, stage.h - 56 - 96)};
		const Ui::Hit sh = ui.interact(ui.id("video-stage"), hitR);
		const bool inCentre = centre.contains(ui.in.mx, ui.in.my);
		if (sh.doubleClicked)
		{
			toggleFullscreen();
			if (!touch || inCentre)
			{
				toggle(); // undoes the first click
			}
			else
			{
				v.uiVisible = true; // the first tap toggled them, shown after the switch
				v.lastMove = now;
			}
			v.suppressClick = true;
		}
		else if (sh.clicked)
		{
			if (v.suppressClick)
			{
				v.suppressClick = false;
			}
			else if (!touch || (!touchHidden && inCentre))
			{
				toggle();
				v.lastMove = now;
			}
			else
			{
				v.uiVisible = touchHidden; // hiding waits while paused, the check above shows them again
				v.lastMove = now;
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
			// play button while paused
			const float bs = 76;
			const Rect br{stage.cx() - bs / 2, stage.cy() - bs / 2, bs, bs};
			g.fillRect(br, Color::rgb(0x000000, 0x8c), bs / 2);
			g.icon("play", br.inset(22), white);
		}
		else if (active && touch && ua > 0.01f && now - v.flashAt >= 0.5)
		{
			// touch: pause button with the controls, it marks where a tap pauses
			const float bs = 76;
			const Rect br{stage.cx() - bs / 2, stage.cy() - bs / 2, bs, bs};
			g.fillRect(br, Color::rgb(0x000000, uint8_t(0x8c * ua)), bs / 2);
			g.icon("pause", br.inset(24), white.alpha(ua));
		}
		if (active && player->playing() && now - v.flashAt < 0.5) // feedback after a click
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
			g.gradientV({stage.x, ctl.bottom() - 150, stage.w, stage.bottom() - ctl.bottom() + 150}, Color::rgb(0x000000, 0), Color::rgb(0x000000, uint8_t(0xc8 * ua)));
			const Rect seekR{ctl.x + 16, ctl.bottom() - 82, ctl.w - 32, 22};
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

			float x = ctl.x + 12;
			const float y = ctl.bottom() - 52;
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

			float rx = ctl.right() - 12;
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
			const Rect top{ctl.x, ctl.y, ctl.w, 56};
			g.gradientV({stage.x, stage.y, stage.w, 56}, Color::rgb(0x000000, uint8_t(0xb0 * ua)), Color::rgb(0x000000, 0));
			if (ui.iconButton(ui.id("video-close"), {top.right() - 48, top.y + 9, 38, 38}, "close", "Close (Esc)", white.alpha(ua), Color::rgb(0xffffff, 0x26)))
			{
				close();
				return;
			}
			g.textIn(FontWeight::Regular, 14, {top.x + 18, top.y + 14, top.w - 90, 26}, it.row.originalFilename, Color::rgb(0xeef0f5).alpha(ua), 0, true);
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
			const Rect p{ui.W - infoW, top0, infoW, ui.H - top0};
			g.fillRect(p, Color::rgb(0x14171e));
			float py = p.y + 22;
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
		const double now = SDL_GetTicks() / 1000.0;
		const bool fullscreen = (SDL_GetWindowFlags(app.m_window) & SDL_WINDOW_FULLSCREEN) != 0;
		if (fullscreen)
		{
			app.m_chrome.titleH = 0; // full screen covers the title bar, its buttons must stay clickable
		}
		const float top0 = app.m_chrome.titleH; // in a window the viewer sits below the title bar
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
			idx = (idx % n + n) % n; // wraps around
			if (idx != v.index)
			{
				app.resetVideo(false);
				v.playing = false; // video of the previous item, the slideshow keeps running
				v.index = idx;
				v.zoom = 1;
				v.zoomTo = 0;
				v.panFling = v.panning = false;
				v.dragZoom = false;
				v.tapAt = -1;
				v.panX = v.panY = 0;
				v.lastSlide = now; // every slide gets its full time
			}
		};

		// mouse and keys show the controls, a finger only by a tap (below)
		if (inputOk && ((!ui.in.touch && (ui.in.moved || ui.in.pressed[0])) || !ui.in.keys.empty()))
		{
			v.lastMove = now;
			v.uiVisible = true;
		}
		if (now - v.lastMove > 2.5 && !v.info && !ui.menuOpen() && !ui.in.touch)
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
			// photos stay for the interval, local videos play to the end, Catbox-only videos are skipped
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

		// swipe glide, the next photo takes over before anything of this frame is drawn
		auto finishSlide = [&]
		{
			const int dir = v.slideDir;
			v.slideAnim = false;
			v.slideX = 0;
			v.slideDir = 0;
			if (dir != 0)
			{
				go(v.index + dir);
			}
		};
		if (v.slideAnim)
		{
			v.slideX += (v.slideTarget - v.slideX) * (1.f - std::exp(-16.f * ui.dt));
			if (std::abs(v.slideTarget - v.slideX) < 1.f || (inputOk && ui.in.pressed[0]))
			{
				finishSlide(); // done, or a new touch: jump to the end
			}
			ui.redraw();
		}

		const ImageItem &it = app.m_images[size_t(v.index)];
		if (isVideoMime(it.row.mime))
		{
			drawVideoViewer(app, ui, it);
			return;
		}
		const float infoW = v.info ? std::min(340.f, ui.W * 0.8f) : 0.f;
		const Rect stage{0, top0, ui.W - infoW, ui.H - top0};
		const Rect ctl = clearOfNavBar(app.m_chrome, ui, stage); // controls stay clear of the navigation bar
		g.fillRect({0, top0, ui.W, ui.H - top0}, Color::rgb(0x000000));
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
		// double tap zoom: the target is worked out once, then zoom and pan glide there together (no clamp jumps on the way)
		auto animateZoom = [&](float nz, float px, float py)
		{
			const float z0 = v.zoom, x0 = v.panX, y0 = v.panY;
			zoomAt(nz, px, py);
			v.zoomTo = v.zoom;
			v.panToX = v.panX;
			v.panToY = v.panY;
			v.zoom = v.zoomFrom = z0;
			v.panX = v.panFromX = x0;
			v.panY = v.panFromY = y0;
			v.zoomAnimAt = ui.time;
			v.panFling = false;
		};

		// overlay controls are drawn later, the stage must not take their clicks
		const int count = int(app.m_images.size());
		// side arrows only in a window, full screen uses ←/→ or swipe
		const bool arrows = stage.w > 600 && count > 1 && !fullscreen;
		const bool dock = count > 1 && app.m_settings.imageDock; // thumbnail strip, optional in settings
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
			if (my < stage.y + 64)
			{
				return true; // top bar
			}
			if (dock && my > ctl.bottom() - 96)
			{
				return true; // image dock
			}
			return false;
		};
		const Ui::Id stageId = ui.id("viewer-stage");
		// a running pan/swipe keeps going over controls
		const Ui::Hit sh = (ui.activeId() != stageId && overControls()) ? Ui::Hit{} : ui.interact(stageId, stage);
		// zoom: ctrl + wheel (cmd on macOS) or two fingers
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
				v.pinchStartPanX = v.panX;
				v.pinchStartPanY = v.panY;
				v.pinchStartX = ui.in.pinchX;
				v.pinchStartY = ui.in.pinchY;
				if (v.sliding)
				{
					// a started swipe goes back
					v.sliding = false;
					v.slideDir = 0;
					v.slideTarget = 0;
					v.slideAnim = true;
				}
			}
			// the point between the fingers stays under them: zooms and moves together
			const float nz = std::clamp(v.pinchStartZoom * ui.in.pinchScale, 1.f, maxZoom), k = nz / v.pinchStartZoom;
			v.panX = ui.in.pinchX - stage.cx() - (v.pinchStartX - stage.cx() - v.pinchStartPanX) * k;
			v.panY = ui.in.pinchY - stage.cy() - (v.pinchStartY - stage.cy() - v.pinchStartPanY) * k;
			v.zoom = nz;
			if (nz <= 1.001f)
			{
				v.panX = v.panY = 0;
			}
			clampPan();
			v.pinchedThisTouch = true;
			v.zoomTo = 0;
			v.dragZoom = false;
			v.panFling = false;
			ui.redraw();
		}
		else
		{
			v.pinchStartZoom = 0;
		}
		// double tap / double click: zoom in at that point, again back to the whole photo; held and dragged: down zooms in, up out
		if (sh.doubleClicked && inputOk)
		{
			v.tapAt = -1; // the first tap does not toggle the controls
			v.zoomTo = 0;
			v.panFling = false;
			v.dragZoom = true;
			v.dragZoomMoved = false;
			v.dragZoomStart = v.zoom;
			v.dragZoomX = ui.in.mx;
			v.dragZoomY = ui.in.my;
		}
		const bool doubleTapEnds = v.dragZoom && !(sh.held && ui.in.down[0]);
		if (v.dragZoom)
		{
			if (!doubleTapEnds)
			{
				if (std::abs(sh.dy) > 10)
				{
					v.dragZoomMoved = true;
				}
				if (v.dragZoomMoved)
				{
					zoomAt(v.dragZoomStart * std::exp(sh.dy / 150.f), v.dragZoomX, v.dragZoomY);
				}
			}
			else
			{
				if (!v.dragZoomMoved && ui.in.released[0])
				{
					animateZoom(v.zoom > 1.05f ? 1.f : std::min(2.5f, maxZoom), v.dragZoomX, v.dragZoomY);
				}
				v.dragZoom = false;
			}
		}
		if (v.zoomTo > 0)
		{
			// ease out over a fixed time, the photo edges move in straight lines
			const float t = std::min(1.f, float((ui.time - v.zoomAnimAt) / 0.26)), e = 1.f - (1.f - t) * (1.f - t) * (1.f - t);
			v.zoom = v.zoomFrom + (v.zoomTo - v.zoomFrom) * e;
			v.panX = v.panFromX + (v.panToX - v.panFromX) * e;
			v.panY = v.panFromY + (v.panToY - v.panFromY) * e;
			if (t >= 1.f)
			{
				v.zoomTo = 0;
			}
			ui.redraw();
		}
		static float lastDx = 0, lastDy = 0;
		const bool dragging = sh.held && ui.in.down[0] && !v.dragZoom;
		if (dragging && ui.in.pinching)
		{
			// the pinch moves the photo, the first finger must not add to it or jump once the other lifts
			lastDx = sh.dx;
			lastDy = sh.dy;
			v.panning = false;
		}
		else if (dragging)
		{
			if (v.zoom > 1.01f)
			{
				const float mdx = sh.dx - lastDx, mdy = sh.dy - lastDy;
				v.panX += mdx;
				v.panY += mdy;
				clampPan();
				// speed smoothed over the last moves for the glide after the release
				if (ui.dt > 0 && (mdx != 0 || mdy != 0))
				{
					const float vx = mdx / ui.dt, vy = mdy / ui.dt;
					const bool recent = ui.time - v.panMoveAt < 0.1;
					v.panVelX = recent ? v.panVelX * 0.4f + vx * 0.6f : vx;
					v.panVelY = recent ? v.panVelY * 0.4f + vy * 0.6f : vy;
					v.panMoveAt = ui.time;
				}
				v.panning = true;
				v.panFling = false;
			}
			else if (count > 1 && !v.pinchedThisTouch)
			{
				// the photo follows the finger 1:1, speed smoothed for the flick
				if (ui.dt > 0 && sh.dx != v.slideX)
				{
					const float vel = (sh.dx - v.slideX) / ui.dt;
					v.slideVel = ui.time - v.slideMoveAt < 0.1 ? v.slideVel * 0.3f + vel * 0.7f : vel;
					v.slideMoveAt = ui.time;
				}
				v.slideX = sh.dx;
				v.sliding = true;
			}
			lastDx = sh.dx;
			lastDy = sh.dy;
		}
		else
		{
			lastDx = lastDy = 0;
			if (!ui.in.down[0])
			{
				v.pinchedThisTouch = false;
			}
		}
		if (v.panning && !dragging)
		{
			// released while moving: glide on and slow down, a pause before the release stops it
			v.panning = false;
			const float speed = std::hypot(v.panVelX, v.panVelY);
			if (ui.time - v.panMoveAt < 0.06 && speed > 120.f && v.zoom > 1.01f)
			{
				const float cap = std::min(1.f, 5000.f / speed);
				v.panVelX *= cap;
				v.panVelY *= cap;
				v.panFling = true;
			}
		}
		if (v.panFling)
		{
			if ((inputOk && ui.in.pressed[0]) || v.zoom <= 1.01f)
			{
				v.panFling = false; // a new touch catches the photo
			}
			else
			{
				const float wantX = v.panX + v.panVelX * ui.dt, wantY = v.panY + v.panVelY * ui.dt;
				v.panX = wantX;
				v.panY = wantY;
				clampPan();
				if (v.panX != wantX)
				{
					v.panVelX = 0; // hit the edge
				}
				if (v.panY != wantY)
				{
					v.panVelY = 0;
				}
				const float decay = std::exp(-4.5f * ui.dt);
				v.panVelX *= decay;
				v.panVelY *= decay;
				if (std::hypot(v.panVelX, v.panVelY) < 15.f)
				{
					v.panFling = false;
				}
				ui.redraw();
			}
		}
		const float slideGap = 24, travel = stage.w + slideGap;
		if (v.sliding && !(sh.held && ui.in.down[0]))
		{
			// released: a third of the width or a flick goes on, otherwise back
			v.sliding = false;
			const float vel = ui.time - v.slideMoveAt < 0.1 ? v.slideVel : 0.f;
			int dir = 0;
			if (v.slideX < -stage.w * 0.3f || (vel < -500.f && v.slideX < -16.f))
			{
				dir = 1;
			}
			else if (v.slideX > stage.w * 0.3f || (vel > 500.f && v.slideX > 16.f))
			{
				dir = -1;
			}
			v.slideDir = dir;
			v.slideTarget = -float(dir) * travel;
			v.slideAnim = true;
			ui.redraw();
		}
		// a tap (not a swipe, not the end of a double tap) toggles the controls, after the double tap window
		if (sh.clicked && ui.in.touch && !doubleTapEnds && std::hypot(sh.dx, sh.dy) < 12)
		{
			v.tapAt = ui.time;
		}
		if (v.tapAt >= 0)
		{
			if (ui.time - v.tapAt > 0.3)
			{
				v.uiVisible = !v.uiVisible;
				v.tapAt = -1;
			}
			ui.redraw();
		}
		if (sh.rightClicked)
		{
			Views::openImageMenu(app, ui, v.index, ui.in.mx, ui.in.my);
		}

		const float slide = v.slideX;
		const Rect img{stage.cx() - dispW / 2 + v.panX + slide, stage.cy() - dispH / 2 + v.panY, dispW, dispH};
		g.pushClip(stage);
		// the neighbour slides in beside the photo, fitted like it will be once current
		if (std::abs(slide) > 0.5f && count > 1)
		{
			const ImageItem &n = app.m_images[size_t((v.index + (slide < 0 ? 1 : -1) + count) % count)];
			TexEntry *nf = app.texture(n.row.id, 0);
			TexEntry *nt = nf->tex ? nullptr : app.texture(n.row.id, 512);
			SDL_Texture *tex = nf->tex ? nf->tex : nt ? nt->tex : nullptr;
			if (tex)
			{
				const float nw = float(std::max(1, n.row.width)), nh = float(std::max(1, n.row.height));
				const float nb = std::min({stage.w / nw, stage.h / nh, 1.f});
				const float nx = slide + (slide < 0 ? travel : -travel);
				g.imageExact(tex, {stage.cx() - nw * nb / 2 + nx, stage.cy() - nh * nb / 2, nw * nb, nh * nb}, nf->tex ? 1.f : 0.7f);
				if (nf->tex)
				{
					ui.anim(ui.id("viewer-fade", std::hash<std::string>{}(n.row.id)), 1.f, 12.f, 1.f); // already visible, no fade in once current
				}
			}
		}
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
		app.m_chrome.navBar = fullscreen && v.uiVisible; // the navigation bar comes and goes with the controls
		if (ua > 0.02f)
		{
			const Color hb = Color::rgb(0xffffff, 0x2a);
			// side arrows
			if (arrows) // browsing wraps around, both arrows always shown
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
			const Rect bar{ctl.x, ctl.y, ctl.w, 64};
			const bool phone = stage.w < 520; // fewer buttons, the name gets the room
			g.gradientV({stage.x, stage.y, stage.w, 64}, Color::rgb(0x000000, uint8_t(0xc0 * ua)), Color::rgb(0x000000, 0));
			float x = bar.right() - 10;
			auto btn = [&](const char *icon, const char *tip, const char *idName)
			{
				x -= 40;
				return ui.iconButton(ui.id(idName), {x, bar.y + 12, 38, 38}, icon, tip, white.alpha(ua), hb);
			};
			if (btn("close", "Close (Esc)", "v-close"))
			{
				close();
			}
			if (btn("more", "More", "v-more"))
			{
				Views::openImageMenu(app, ui, v.index, x - 220, bar.y + 52);
			}
			if (btn("info", "Info (I)", "v-info"))
			{
				v.info = !v.info;
			}
			if (!phone && btn("link", "Copy direct link", "v-link"))
			{
				app.copy(app.imageCode(it, "links"), "direct link");
			}
			if (!phone && btn(fullscreen ? "minimize" : "maximize", fullscreen ? "Exit full screen (F)" : "Full screen (F)", "v-fs"))
			{
				setFullscreen(app, app.m_window, !fullscreen);
				v.enteredFullscreen = !fullscreen;
			}
			const float speedX = x - 40;
			if (!phone && btn("clock", "Slideshow speed", "v-speed"))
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
				ui.openMenu(speedX - 120, bar.y + 52, items, 160);
			}
			if (btn(v.slideshow ? "pause" : "play", v.slideshow ? "Pause slideshow (Space)" : "Play slideshow (Space)", "v-play"))
			{
				v.slideshow = !v.slideshow;
				v.lastSlide = now;
			}
			if (v.zoom > 1.01f)
			{
				const std::string pct = std::to_string(int(std::lround(base * v.zoom * 100))) + " %";
				g.textIn(FontWeight::Regular, 13, {x - 70, bar.y + 12, 64, 38}, pct, dimWhite.alpha(ua), 2);
				x -= 70;
			}
			const std::string position = std::to_string(v.index + 1) + " / " + std::to_string(app.m_images.size());
			if (phone)
			{
				g.textIn(FontWeight::SemiBold, 14, {bar.x + 14, bar.y + 11, x - bar.x - 22, 22}, it.row.originalFilename, Color::rgb(0xeef0f5).alpha(ua), 0, true);
				g.textIn(FontWeight::Regular, 12, {bar.x + 14, bar.y + 33, x - bar.x - 22, 18}, position, dimWhite.alpha(ua));
			}
			else
			{
				g.textIn(FontWeight::Regular, 14, {bar.x + 18, bar.y + 12, x - bar.x - 30, 38}, it.row.originalFilename + "    " + position, Color::rgb(0xeef0f5).alpha(ua), 0, true);
			}

			// image dock
			const int n = count;
			if (dock)
			{
				const Rect fb{ctl.x, ctl.bottom() - 96, ctl.w, 96};
				g.gradientV({stage.x, fb.y, stage.w, stage.bottom() - fb.y}, Color::rgb(0x000000, 0), Color::rgb(0x000000, uint8_t(0xc0 * ua)));
				const float th = 64, gap = 6;
				const float totalW = n * (th + gap) - gap;
				const float stripW = std::min(ctl.w - 40, totalW);
				const Rect strip{ctl.cx() - stripW / 2, fb.bottom() - 12 - th, stripW, th};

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
			const Rect p{ui.W - infoW, top0, infoW, ui.H - top0};
			g.fillRect(p, Color::rgb(0x14171e));
			float y = p.y + 22;
			const float px = p.x + 20, pw = infoW - 40;
			y += g.textBlock(FontWeight::SemiBold, 17, {px, y, pw, 200}, it.row.originalFilename, white) + 6;
			g.text(FontWeight::Regular, 13, px, y, std::to_string(it.row.width) + " × " + std::to_string(it.row.height) + " px  ·  " + formatSize(it.row.sizeBytes), Color::rgb(0xb7becc));
			y += 22;
			g.text(FontWeight::Regular, 12, px, y, "Added " + formatDateTime(it.row.createdAt), Color::rgb(0xb7becc));
			y += 36;
			g.text(FontWeight::SemiBold, 11, px, y, "BACKUPS ON HOSTS", Color::rgb(0xa3abbb));
			y += 26;
			for (const auto &hostId : app.hostsInOrder())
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
					const std::string chip = ok ? (h.variantSha.empty() ? "stored" : "stored · compressed copy")
						: h.status == HostStatus::Skipped ? "skipped – too large" : h.status == HostStatus::Failed ? "failed" : h.status == HostStatus::Uploading ? "uploading" : "queued";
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
