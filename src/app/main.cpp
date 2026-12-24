#include "app/App.h"
#include "core/Log.h"
#include "core/Tasks.h"
#include "core/Util.h"
#include "net/Http.h"
#include "ui/Gfx.h"
#include "ui/Ui.h"
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>
#include <stb_image_write.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#ifdef SDL_PLATFORM_ANDROID
#include <jni.h>
#endif

using namespace cg;

namespace
{
	struct Options
	{
		std::string dataDir, screenshot, newGallery, exportPath, importPath, openDialog;
		std::vector<std::string> files;
		int delayMs = 3000, width = 0, height = 0;
		bool openFirst = false, light = false, exportNoSecrets = false, help = false, phone = false;
	};

	Options parseArgs(int argc, char **argv)
	{
		Options o;
		for (int i = 1; i < argc; ++i)
		{
			const std::string a = argv[i];
			auto next = [&]() -> std::string
			{
				return i + 1 < argc ? argv[++i] : std::string();
			};
			if (a == "--data-dir")
			{
				o.dataDir = next();
			}
			else if (a == "--screenshot")
			{
				o.screenshot = next();
			}
			else if (a == "--delay")
			{
				o.delayMs = std::atoi(next().c_str());
			}
			else if (a == "--size")
			{
				const auto wh = split(next(), 'x');
				if (wh.size() == 2)
				{
					o.width = std::atoi(wh[0].c_str());
					o.height = std::atoi(wh[1].c_str());
				}
			}
			else if (a == "--new-gallery")
			{
				o.newGallery = next();
			}
			else if (a == "--open-first")
			{
				o.openFirst = true;
			}
			else if (a == "--phone")
			{
				o.phone = true;
			}
			else if (a == "--open-dialog")
			{
				o.openDialog = next();
			}
			else if (a == "--light")
			{
				o.light = true;
			}
			else if (a == "--export")
			{
				o.exportPath = next();
			}
			else if (a == "--export-no-secrets")
			{
				o.exportNoSecrets = true;
			}
			else if (a == "--import")
			{
				o.importPath = next();
			}
			else if (a == "--help" || a == "-h")
			{
				o.help = true;
			}
			else if (!startsWith(a, "--"))
			{
				o.files.push_back(a);
			}
		}
		return o;
	}

	const char *kHelp = "Cloud Gallery — photo galleries backed by free image hosts\n\n"
						"  --data-dir DIR          portable mode: DB, settings, cache and logs in DIR\n"
						"  --new-gallery NAME F…   create a gallery and upload the files F…\n"
						"  --export FILE           export the library (.cgallery) and quit\n"
						"  --export-no-secrets     with --export: leave out edit/delete links\n"
						"  --import FILE           import a library before starting\n"
						"  --size WxH              window size\n"
						"  --screenshot FILE       save a PNG of the window after --delay ms and quit\n"
						"  --open-first            open the viewer on the first image\n"
						"  --open-dialog NAME      settings[:hosts|uploads|appearance|storage|backup|about] | new\n"
						"  --light                 light theme for this run\n"
						"  --phone                 phone layout (no title bar), for checking it on a desktop\n"
						"  CG_DEBUG=1              verbose log\n";

	struct HitCtx
	{
		App *app = nullptr;
		SDL_Window *window = nullptr;
	};

	SDL_HitTestResult SDLCALL hitTest(SDL_Window *win, const SDL_Point *p, void *data)
	{
		auto *ctx = static_cast<HitCtx *>(data);
		if (!ctx->app)
		{
			return SDL_HITTEST_NORMAL;
		}
		const Chrome &c = ctx->app->chrome();
		const float k = SDL_GetWindowPixelDensity(win) / std::max(0.1f, SDL_GetWindowDisplayScale(win));
		const float x = p->x * k, y = p->y * k;
		int ww, wh;
		SDL_GetWindowSize(win, &ww, &wh);
		const float W = ww * k, H = wh * k;
		bool maximized = (SDL_GetWindowFlags(win) & (SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN)) != 0;
		if (!maximized)
		{
			// a window that covers its display has no edges to drag (flags can lag behind on Wayland)
			SDL_Rect db;
			if (SDL_GetDisplayBounds(SDL_GetDisplayForWindow(win), &db) && ww >= db.w && wh >= db.h)
			{
				maximized = true;
			}
		}
		if (!maximized)
		{
			// thin edges so buttons near them stay clickable, larger corners so they are easy to hit
			const bool overScrollbar = std::any_of(c.scrollbars.begin(), c.scrollbars.end(), [&](const Rect &sb) { return sb.contains(x, y); });
			const float b = 5, side = overScrollbar ? 3.f : b, corner = 16;
			const bool l = x < side, r = x >= W - side, t = y < b, bo = y >= H - b;
			const bool nearL = x < corner, nearR = x >= W - corner, nearT = y < corner, nearB = y >= H - corner;
			if ((t && nearL) || (l && nearT))
			{
				return SDL_HITTEST_RESIZE_TOPLEFT;
			}
			if ((t && nearR) || (r && nearT))
			{
				return SDL_HITTEST_RESIZE_TOPRIGHT;
			}
			if ((bo && nearL) || (l && nearB))
			{
				return SDL_HITTEST_RESIZE_BOTTOMLEFT;
			}
			if ((bo && nearR) || (r && nearB))
			{
				return SDL_HITTEST_RESIZE_BOTTOMRIGHT;
			}
			if (t)
			{
				return SDL_HITTEST_RESIZE_TOP;
			}
			if (bo)
			{
				return SDL_HITTEST_RESIZE_BOTTOM;
			}
			if (l)
			{
				return SDL_HITTEST_RESIZE_LEFT;
			}
			if (r)
			{
				return SDL_HITTEST_RESIZE_RIGHT;
			}
		}
		if (c.titleH > 0 && y < c.titleH)
		{
			for (const Rect &nd : c.noDrag)
			{
				if (nd.contains(x, y))
				{
					return SDL_HITTEST_NORMAL;
				}
			}
			return SDL_HITTEST_DRAGGABLE;
		}
		return SDL_HITTEST_NORMAL;
	}

	/** part of the window the ui draws into, in ui units: on android the space between the status and navigation bars
	   (full screen viewer: the whole window), elsewhere the whole window */
	SDL_Rect uiArea(SDL_Window *win, float uw, float uh)
	{
		const SDL_Rect all{0, 0, int(std::floor(uw)), int(std::floor(uh))};
#ifdef SDL_PLATFORM_ANDROID
		int ww, wh;
		SDL_Rect sa;
		if ((SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN) || !SDL_GetWindowSize(win, &ww, &wh) || ww <= 0 || wh <= 0 || !SDL_GetWindowSafeArea(win, &sa) || sa.w <= 0 || sa.h <= 0)
		{
			return all;
		}
		const float kx = uw / ww, ky = uh / wh;
		const int x = int(std::ceil(sa.x * kx)), y = int(std::ceil(sa.y * ky));
		return {x, y, std::max(1, int(std::floor((sa.x + sa.w) * kx)) - x), std::max(1, int(std::floor((sa.y + sa.h) * ky)) - y)};
#else
		(void)win;
		return all;
#endif
	}

	/** draws one frame into the ui area, the pointer moved into its coordinates */
	void runFrame(SDL_Renderer *r, App &app, Ui &ui, const Input &in, SDL_Window *win, float uw, float uh, float dt)
	{
		const SDL_Rect area = uiArea(win, uw, uh);
		const bool whole = area.x == 0 && area.y == 0 && area.w == int(std::floor(uw)) && area.h == int(std::floor(uh));
		SDL_SetRenderViewport(r, whole ? nullptr : &area);
		Input local = in;
		local.mx -= area.x;
		local.my -= area.y;
		local.pinchX -= area.x;
		local.pinchY -= area.y;
		ui.begin(local, whole ? uw : float(area.w), whole ? uh : float(area.h), dt);
		app.frame(ui);
		ui.end();
	}

#ifdef SDL_PLATFORM_ANDROID
	// status and navigation bars take the app background, dark icons on the light theme
	void setSystemBars(const Theme &t)
	{
		auto *env = static_cast<JNIEnv *>(SDL_GetAndroidJNIEnv());
		auto activity = static_cast<jobject>(SDL_GetAndroidActivity());
		if (!env || !activity)
		{
			return;
		}
		jclass cls = env->GetObjectClass(activity);
		const jmethodID m = env->GetStaticMethodID(cls, "setSystemBars", "(IZ)V");
		if (m)
		{
			const jint argb = jint(0xff000000u | uint32_t(t.bg.r) << 16 | uint32_t(t.bg.g) << 8 | uint32_t(t.bg.b));
			env->CallStaticVoidMethod(cls, m, argb, jboolean(!t.dark));
		}
		if (env->ExceptionCheck())
		{
			env->ExceptionClear();
		}
		env->DeleteLocalRef(cls);
		env->DeleteLocalRef(activity);
	}

	// full screen: the navigation bar slides in over the photo with the viewer controls, out with them
	void setNavigationBar(bool shown)
	{
		auto *env = static_cast<JNIEnv *>(SDL_GetAndroidJNIEnv());
		auto activity = static_cast<jobject>(SDL_GetAndroidActivity());
		if (!env || !activity)
		{
			return;
		}
		jclass cls = env->GetObjectClass(activity);
		const jmethodID m = env->GetStaticMethodID(cls, "setNavigationBar", "(Z)V");
		if (m)
		{
			env->CallStaticVoidMethod(cls, m, jboolean(shown));
		}
		if (env->ExceptionCheck())
		{
			env->ExceptionClear();
		}
		env->DeleteLocalRef(cls);
		env->DeleteLocalRef(activity);
	}

	// full screen: the room the shown navigation bar takes on each side, in ui units
	void navigationInsets(SDL_Window *win, float uw, float uh, Chrome &c)
	{
		c.navLeft = c.navRight = c.navBottom = 0;
		int ww, wh;
		SDL_Rect sa;
		if (!(SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN) || !SDL_GetWindowSize(win, &ww, &wh) || ww <= 0 || wh <= 0 || !SDL_GetWindowSafeArea(win, &sa) || sa.w <= 0 || sa.h <= 0)
		{
			return;
		}
		const float kx = uw / ww, ky = uh / wh;
		c.navLeft = sa.x * kx;
		c.navRight = std::max(0, ww - sa.x - sa.w) * kx;
		c.navBottom = std::max(0, wh - sa.y - sa.h) * ky;
	}
#endif

	bool saveScreenshot(SDL_Renderer *r, const std::string &path)
	{
		SDL_Surface *s = SDL_RenderReadPixels(r, nullptr);
		if (!s)
		{
			return false;
		}
		SDL_Surface *rgba = SDL_ConvertSurface(s, SDL_PIXELFORMAT_ABGR8888);
		SDL_DestroySurface(s);
		if (!rgba)
		{
			return false;
		}
		const bool ok = stbi_write_png(path.c_str(), rgba->w, rgba->h, 4, rgba->pixels, rgba->pitch) != 0;
		SDL_DestroySurface(rgba);
		return ok;
	}

	void dataDirs(const Options &o, std::string &dataDir, std::string &cacheDir)
	{
		if (!o.dataDir.empty())
		{
			dataDir = o.dataDir;
			cacheDir = joinPath(dataDir, "cache");
			return;
		}
		char *pref = SDL_GetPrefPath("", "cloud-gallery");
		dataDir = pref ? pref : ".";
		SDL_free(pref);
		while (!dataDir.empty() && (dataDir.back() == '/' || dataDir.back() == '\\'))
		{
			dataDir.pop_back();
		}
		const char *home = SDL_getenv("HOME");
#ifdef _WIN32
		if (!home || !*home)
		{
			home = SDL_getenv("USERPROFILE");
		}
#endif
		if (home && *home)
		{
			cacheDir = joinPath(joinPath(home, ".cache"), "cloud-gallery");
		}
		else
		{
			cacheDir = joinPath(dataDir, "cache");
		}
		makeDirs(dataDir);
		makeDirs(cacheDir);
		const std::string db = joinPath(dataDir, "cloud-gallery.sqlite");
		if (!fileExists(db))
		{
			char *old = SDL_GetPrefPath("BamBox", "BamBox");
			if (old)
			{
				const std::string oldDb = joinPath(old, "bambox.sqlite");
				if (fileExists(oldDb) && copyFile(oldDb, db))
				{
					log::info("app", "took over the BamBox library from " + std::string(old));
				}
				SDL_free(old);
			}
		}
	}
}

int main(int argc, char **argv)
{
	const Options opt = parseArgs(argc, argv);
	if (opt.help)
	{
		std::fputs(kHelp, stdout);
		return 0;
	}
	SDL_SetAppMetadata(kAppName, kAppVersion, "app.cloudgallery");
	SDL_SetHint(SDL_HINT_VIDEO_WAYLAND_PREFER_LIBDECOR, "0");
#ifdef SDL_PLATFORM_ANDROID
	// double tap: fingers land less precisely than a mouse (radius in pixels), same window as the viewer's single tap delay
	SDL_SetHint(SDL_HINT_MOUSE_DOUBLE_CLICK_RADIUS, "90");
	SDL_SetHint(SDL_HINT_MOUSE_DOUBLE_CLICK_TIME, "300");
#endif
	if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS))
	{
		std::fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
		return 1;
	}
	std::string dataDir, cacheDir;
	dataDirs(opt, dataDir, cacheDir);
	log::init(dataDir);
	log::setDebug(SDL_getenv("CG_DEBUG") != nullptr);
	HttpSession::globalInit();
#ifdef SDL_PLATFORM_ANDROID
	const SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY; // not full screen: status and navigation bars stay visible
#else
	const SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN | (opt.phone ? 0 : SDL_WINDOW_BORDERLESS);
#endif
	Settings early;
	early.load(joinPath(dataDir, "settings.json"), {});
	const int w = opt.width ? opt.width : early.windowW, h = opt.height ? opt.height : early.windowH;
	SDL_Window *window = SDL_CreateWindow(kAppName, w, h, flags);
	if (!window)
	{
		log::error("app", std::string("cannot create window: ") + SDL_GetError());
		return 1;
	}
#ifndef SDL_PLATFORM_ANDROID
	if (SDL_Surface *icon = createAppIconSurface(256))
	{
		if (!SDL_SetWindowIcon(window, icon))
		{
			log::warn("app", std::string("cannot set window icon: ") + SDL_GetError());
		}
		SDL_DestroySurface(icon);
	}
	else
	{
		log::warn("app", "cannot render app icon");
	}
#endif
	SDL_SetWindowMinimumSize(window, 360, 480);
	SDL_Renderer *renderer = SDL_CreateRenderer(window, nullptr);
	if (!renderer)
	{
		log::error("app", std::string("cannot create renderer: ") + SDL_GetError());
		return 1;
	}
	const bool vsync = SDL_SetRenderVSync(renderer, 1);
	log::info("app", std::string("renderer: ") + SDL_GetRendererName(renderer));

	Gfx gfx;
	if (!gfx.init(renderer))
	{
		log::error("app", "cannot load fonts");
		return 1;
	}
	Ui ui(gfx);
	App app(window, renderer, dataDir, cacheDir, !opt.dataDir.empty());
	std::string error;
	if (!app.init(&error))
	{
		log::error("app", "cannot open the library: " + error);
		SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, kAppName, ("Cannot open the library:\n" + error).c_str(), window);
		return 1;
	}
	if (opt.light)
	{
		app.settings().darkTheme = false;
	}
	if (!opt.exportPath.empty())
	{
		std::string msg;
		const bool ok = app.exportLibrary(opt.exportPath, !opt.exportNoSecrets, &msg);
		std::fprintf(ok ? stdout : stderr, "%s\n", msg.c_str());
		return ok ? 0 : 1;
	}
	if (!opt.importPath.empty())
	{
		std::string msg;
		const bool ok = app.importLibrary(opt.importPath, &msg);
		std::fprintf(ok ? stdout : stderr, "%s\n", msg.c_str());
		if (!ok)
		{
			return 1;
		}
	}
	if (!opt.newGallery.empty())
	{
		const std::string gid = app.createGallery(opt.newGallery);
		app.addFiles(gid, opt.files);
	}
#ifndef SDL_PLATFORM_ANDROID
	HitCtx hit{&app, window};
	if (!opt.phone)
	{
		SDL_SetWindowHitTest(window, hitTest, &hit);
	}
	if (early.windowMaximized && !opt.width)
	{
		SDL_MaximizeWindow(window);
	}
	SDL_ShowWindow(window);
	if (opt.phone)
	{
		app.chrome().titleH = 0;
	}
#else
	app.chrome().titleH = 0;
#endif
	const Uint32 wakeEvent = SDL_RegisterEvents(1);
	MainQueue::setWakeUp([wakeEvent]
	{
		SDL_Event e{};
		e.type = wakeEvent;
		SDL_PushEvent(&e);
	});

	std::map<SDL_SystemCursor, SDL_Cursor *> cursors;
	bool cursorHidden = false;
	bool running = true, dirty = true, textInput = false;
	Uint64 last = SDL_GetTicksNS();
	const Uint64 start = last;
	bool screenshotTaken = false, openedFirst = false, openedDialog = false;
	Input in;

	struct Finger
	{
		float x, y;
	};

	std::map<SDL_FingerID, Finger> fingers;
	bool edgeSwipeActive = false;
	SDL_FingerID edgeSwipeFinger = 0;
	float edgeSwipeStartX = 0, edgeSwipeStartY = 0;
	float pinchStartDist = 0;
	std::vector<std::string> dropped;
#ifdef SDL_PLATFORM_ANDROID
	int barsDark = -1; // theme the system bars were last colored for
	bool navShown = false; // navigation bar last asked for over the full screen viewer
	bool wasFullscreen = false; // full screen came or went: the bars are set again after sdl changed the window style
#endif

	while (running)
	{
		SDL_Event e;
		// an animation renders right away and vsync paces it (waiting for an event first made frames uneven), busy work keeps ~60 fps
		const bool animating = dirty || ui.wantsRedraw();
		const int sinceMs = int((SDL_GetTicksNS() - last) / 1'000'000);
		const int waitMs = animating ? std::max(0, (vsync ? 4 : 16) - sinceMs) : app.busy() ? 16 : 1000;
		if (SDL_WaitEventTimeout(&e, waitMs))
		{
			const float scale = std::max(0.1f, SDL_GetWindowDisplayScale(window));
			const float k = SDL_GetWindowPixelDensity(window) / scale;
			do
			{
				dirty = true;
				switch (e.type)
				{
					case SDL_EVENT_QUIT:
						if (app.requestQuit())
						{
							running = false;
						}
						break;
					case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
						if (app.requestQuit())
						{
							running = false;
						}
						break;
					case SDL_EVENT_MOUSE_MOTION:
						in.mx = e.motion.x * k;
						in.my = e.motion.y * k;
						in.moved = true;
						in.touch = e.motion.which == SDL_TOUCH_MOUSEID;
						break;
					case SDL_EVENT_WINDOW_MOUSE_LEAVE:
						// pointer left the window, nothing stays hovered (kept while dragging)
						if (!in.down[0] && !in.down[1] && !in.down[2])
						{
							in.mx = in.my = -1e6f;
							in.moved = true;
						}
						break;
					case SDL_EVENT_MOUSE_BUTTON_DOWN:
					case SDL_EVENT_MOUSE_BUTTON_UP:
					{
						const int b = e.button.button == SDL_BUTTON_LEFT ? 0 : e.button.button == SDL_BUTTON_RIGHT ? 2 : e.button.button == SDL_BUTTON_MIDDLE ? 1 : -1;
						in.mx = e.button.x * k;
						in.my = e.button.y * k;
						in.touch = e.button.which == SDL_TOUCH_MOUSEID;
						if (b >= 0)
						{
							if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN)
							{
								in.down[b] = in.pressed[b] = true;
								if (b == 0)
								{
									in.clicks = e.button.clicks;
								}
							}
							else
							{
								in.down[b] = false;
								in.released[b] = true;
							}
						}
						break;
					}
					case SDL_EVENT_MOUSE_WHEEL:
						in.wheelY += e.wheel.y;
						in.wheelPrecise = e.wheel.y != std::floor(e.wheel.y);
						break;
					case SDL_EVENT_TEXT_INPUT: in.text += e.text.text; break;
					case SDL_EVENT_KEY_DOWN:
						in.keys.push_back(e.key.key);
						in.mods = e.key.mod;
						if (e.key.key == SDLK_AC_BACK)
						{
							app.onBack();
						}
						break;
					case SDL_EVENT_KEY_UP: in.mods = e.key.mod; break;
					case SDL_EVENT_DROP_BEGIN:
					case SDL_EVENT_DROP_POSITION: app.setDropHover(true); break;
					case SDL_EVENT_DROP_FILE:
						if (e.drop.data)
						{
							dropped.emplace_back(e.drop.data);
						}
						break;
					case SDL_EVENT_DROP_TEXT: // a picture or link dragged from a browser
						if (e.drop.data)
						{
							for (std::string &link : findLinks(e.drop.data))
							{
								dropped.push_back(std::move(link));
							}
						}
						break;
					case SDL_EVENT_DROP_COMPLETE:
						app.setDropHover(false);
						app.dropFiles(dropped);
						dropped.clear();
						break;
					case SDL_EVENT_FINGER_DOWN:
					case SDL_EVENT_FINGER_MOTION:
					case SDL_EVENT_FINGER_UP:
					{
						int ww, wh;
						SDL_GetWindowSize(window, &ww, &wh);
						const float wx = e.tfinger.x * ww * k, wy = e.tfinger.y * wh * k;
						const SDL_FingerID fingerID = e.tfinger.fingerID;
						if (e.type == SDL_EVENT_FINGER_UP)
						{
							fingers.erase(fingerID);
							if (edgeSwipeActive && fingerID == edgeSwipeFinger)
							{
								edgeSwipeActive = false;
							}
						}
						else
						{
							if (e.type == SDL_EVENT_FINGER_DOWN && fingers.empty())
							{
								edgeSwipeActive = false;
								// android sidebar: swipe right from the left edge
								if (wx <= 32 || e.tfinger.x <= 0.03f)
								{
									edgeSwipeActive = true;
									edgeSwipeFinger = fingerID;
									edgeSwipeStartX = wx;
									edgeSwipeStartY = wy;
								}
							}
							else if (e.type == SDL_EVENT_FINGER_MOTION && edgeSwipeActive && fingerID == edgeSwipeFinger)
							{
								const float dx = wx - edgeSwipeStartX, dy = wy - edgeSwipeStartY;
								if (dx > 56 && std::abs(dx) > std::abs(dy) * 1.5f)
								{
									app.openDrawer();
									edgeSwipeActive = false;
								}
							}
							fingers[fingerID] = {wx, wy};
						}
						if (fingers.size() == 2)
						{
							edgeSwipeActive = false;
							auto it = fingers.begin();
							const Finger a = it->second, b2 = std::next(it)->second;
							const float d = std::hypot(a.x - b2.x, a.y - b2.y);
							if (!in.pinching)
							{
								pinchStartDist = d;
								in.pinching = true;
							}
							in.pinchScale = pinchStartDist > 0 ? d / pinchStartDist : 1.f;
							in.pinchX = (a.x + b2.x) / 2;
							in.pinchY = (a.y + b2.y) / 2;
						}
						else
						{
							in.pinching = false;
						}
						break;
					}
					default: break;
				}
			} while (SDL_PollEvent(&e));
		}
		MainQueue::drain();

		int pw, ph;
		SDL_GetCurrentRenderOutputSize(renderer, &pw, &ph);
		const float scale = std::max(0.1f, SDL_GetWindowDisplayScale(window));
		gfx.setScale(scale);
		const Uint64 nowNs = SDL_GetTicksNS();
		const float dt = float(nowNs - last) / 1e9f;
		last = nowNs;
		const bool automationPending = (!opt.screenshot.empty() && !screenshotTaken) || (opt.openFirst && !openedFirst) || (!opt.openDialog.empty() && !openedDialog);
		if (!(dirty || ui.wantsRedraw() || app.busy() || automationPending))
		{
			continue;
		}
		dirty = false;

		in.mods = SDL_GetModState(); // ctrl/shift held while clicking, also when pressed before focus
		const Uint64 frameStart = SDL_GetTicksNS();
#ifdef SDL_PLATFORM_ANDROID
		navigationInsets(window, pw / scale, ph / scale, app.chrome());
		app.chrome().navBar = false; // the viewer asks for it again while its controls show
#endif
		runFrame(renderer, app, ui, in, window, pw / scale, ph / scale, dt);
#ifdef SDL_PLATFORM_ANDROID
		if (int(ui.t.dark) != barsDark)
		{
			barsDark = int(ui.t.dark);
			setSystemBars(ui.t);
		}
		const bool isFullscreen = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0;
		if (app.chrome().navBar != navShown || isFullscreen != wasFullscreen)
		{
			navShown = app.chrome().navBar;
			wasFullscreen = isFullscreen;
			setNavigationBar(navShown);
		}
#endif
		app.chrome().scrollbars = ui.scrollbars();
		const Uint64 frameNs = SDL_GetTicksNS() - frameStart; // own work, without vsync
		SDL_RenderPresent(renderer);
		static const Uint64 slowFrameNs = Uint64(std::max(1, SDL_getenv("CG_SLOW_FRAME_MS") ? std::atoi(SDL_getenv("CG_SLOW_FRAME_MS")) : 100)) * 1'000'000; // CG_SLOW_FRAME_MS threshold
		if (frameNs > slowFrameNs)
		{
			log::warn("perf", "slow frame: " + std::to_string(frameNs / 1'000'000) + " ms"); // logs when and how long the UI stood still
		}
		in.pressed[0] = in.pressed[1] = in.pressed[2] = false;
		in.released[0] = in.released[1] = in.released[2] = false;
		in.wheelY = 0;
		in.text.clear();
		in.keys.clear();
		in.moved = false;

		// cursor
		SDL_SystemCursor c = ui.cursor();
		if (c == SDL_SYSTEM_CURSOR_COUNT)
		{
			if (!cursorHidden)
			{
				SDL_HideCursor();
				cursorHidden = true;
			}
		}
		else
		{
			if (cursorHidden)
			{
				SDL_ShowCursor();
				cursorHidden = false;
			}
			bool onEdge = false;
#ifndef SDL_PLATFORM_ANDROID
			{
				// on a window edge SDL shows its own resize cursor (it knows tiled and maximized states), leave it alone
				float mx = 0, my = 0;
				SDL_GetMouseState(&mx, &my);
				const SDL_Point p{int(mx), int(my)};
				const SDL_HitTestResult rc = hitTest(window, &p, &hit);
				onEdge = rc >= SDL_HITTEST_RESIZE_TOPLEFT && rc <= SDL_HITTEST_RESIZE_LEFT;
			}
#endif
			if (!onEdge)
			{
				if (!cursors.count(c))
				{
					cursors[c] = SDL_CreateSystemCursor(c);
				}
				SDL_SetCursor(cursors[c]);
			}
		}

		// text input (IME, on-screen keyboard)
		if (ui.textInputActive() != textInput)
		{
			textInput = ui.textInputActive();
			textInput ? SDL_StartTextInput(window) : SDL_StopTextInput(window);
		}

		// automation
		const double elapsedMs = double(nowNs - start) / 1e6;
		if (opt.openFirst && !openedFirst && elapsedMs > 1500)
		{
			openedFirst = true;
			app.openViewer(0);
		}
		if (!opt.openDialog.empty() && !openedDialog && elapsedMs > 800)
		{
			openedDialog = true;
			app.openDialogByName(opt.openDialog);
			dirty = true;
		}
		if (!opt.screenshot.empty() && !screenshotTaken && elapsedMs > opt.delayMs)
		{
			screenshotTaken = true;
			runFrame(renderer, app, ui, in, window, pw / scale, ph / scale, 0.f);
			saveScreenshot(renderer, opt.screenshot);
			SDL_RenderPresent(renderer);
			running = false;
		}
		if (app.quitConfirmed())
		{
			running = false;
		}
	}

	// remember the window
	auto &s = app.settings();
	s.windowMaximized = (SDL_GetWindowFlags(window) & SDL_WINDOW_MAXIMIZED) != 0;
	if (!s.windowMaximized && opt.width == 0)
	{
		SDL_GetWindowSize(window, &s.windowW, &s.windowH);
	}
	if (opt.screenshot.empty())
	{
		s.save();
	}
	SDL_HideWindow(window); // the shutdown below must not look like a frozen window
	for (auto &[k, c] : cursors)
	{
		SDL_DestroyCursor(c);
	}
	MainQueue::setWakeUp({});
	return 0;
}
