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

using namespace cg;

namespace
{
    struct Options
    {
        std::string dataDir, screenshot, newGallery, exportPath, importPath, openDialog;
        std::vector<std::string> files;
        int delayMs = 3000, width = 0, height = 0;
        bool openFirst = false, light = false, exportNoSecrets = false, help = false;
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
        const bool maximized = (SDL_GetWindowFlags(win) & (SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN)) != 0;
        if (!maximized)
        {
            // a wide border is easy to grab, but over a scrollbar at the window edge it would swallow the scrollbar:
            // there only the outermost pixels resize the window
            const bool overScrollbar = std::any_of(c.scrollbars.begin(), c.scrollbars.end(), [&](const Rect &sb) { return sb.contains(x, y); });
            const float b = 12, side = overScrollbar ? 4.f : b;
            const bool l = x < side, r = x >= W - side, t = y < b, bo = y >= H - b;
            if (t && l)
            {
                return SDL_HITTEST_RESIZE_TOPLEFT;
            }
            if (t && r)
            {
                return SDL_HITTEST_RESIZE_TOPRIGHT;
            }
            if (bo && l)
            {
                return SDL_HITTEST_RESIZE_BOTTOMLEFT;
            }
            if (bo && r)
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

    SDL_SystemCursor resizeCursor(SDL_HitTestResult hit)
    {
        switch (hit)
        {
            case SDL_HITTEST_RESIZE_TOPLEFT: return SDL_SYSTEM_CURSOR_NW_RESIZE;
            case SDL_HITTEST_RESIZE_TOP: return SDL_SYSTEM_CURSOR_N_RESIZE;
            case SDL_HITTEST_RESIZE_TOPRIGHT: return SDL_SYSTEM_CURSOR_NE_RESIZE;
            case SDL_HITTEST_RESIZE_RIGHT: return SDL_SYSTEM_CURSOR_E_RESIZE;
            case SDL_HITTEST_RESIZE_BOTTOMRIGHT: return SDL_SYSTEM_CURSOR_SE_RESIZE;
            case SDL_HITTEST_RESIZE_BOTTOM: return SDL_SYSTEM_CURSOR_S_RESIZE;
            case SDL_HITTEST_RESIZE_BOTTOMLEFT: return SDL_SYSTEM_CURSOR_SW_RESIZE;
            case SDL_HITTEST_RESIZE_LEFT: return SDL_SYSTEM_CURSOR_W_RESIZE;
            default: return SDL_SYSTEM_CURSOR_COUNT;
        }
    }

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
    const SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_FULLSCREEN;
#else
    const SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_BORDERLESS | SDL_WINDOW_HIDDEN;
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
    SDL_SetRenderVSync(renderer, 1);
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
        const std::string gid = app.createGallery(opt.newGallery, app.settings().enabledInOrder());
        app.addFiles(gid, opt.files);
    }
#ifndef SDL_PLATFORM_ANDROID
    HitCtx hit{&app, window};
    SDL_SetWindowHitTest(window, hitTest, &hit);
    if (early.windowMaximized && !opt.width)
    {
        SDL_MaximizeWindow(window);
    }
    SDL_ShowWindow(window);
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

    while (running)
    {
        SDL_Event e;
        const bool needFrame = dirty || ui.wantsRedraw() || app.busy();
        if (SDL_WaitEventTimeout(&e, needFrame ? 16 : 1000))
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
                                // android sidebar: swipe right from the left screen edge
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

        in.mods = SDL_GetModState(); // Ctrl/Shift held while clicking: also when pressed before the window had focus
        const Uint64 frameStart = SDL_GetTicksNS();
        ui.begin(in, pw / scale, ph / scale, dt);
        app.frame(ui);
        ui.end();
        app.chrome().scrollbars = ui.scrollbars();
        const Uint64 frameNs = SDL_GetTicksNS() - frameStart; // the app's own work, without waiting for vsync
        SDL_RenderPresent(renderer);
        static const Uint64 slowFrameNs = Uint64(std::max(1, SDL_getenv("CG_SLOW_FRAME_MS") ? std::atoi(SDL_getenv("CG_SLOW_FRAME_MS")) : 100)) * 1'000'000; // CG_SLOW_FRAME_MS: threshold
        if (frameNs > slowFrameNs)
        {
            log::warn("perf", "slow frame: " + std::to_string(frameNs / 1'000'000) + " ms"); // shows when and how long the UI stood still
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
#ifndef SDL_PLATFORM_ANDROID
            {
                float mx = 0, my = 0;
                SDL_GetMouseState(&mx, &my);
                const SDL_Point p{int(mx), int(my)};
                const SDL_SystemCursor rc = resizeCursor(hitTest(window, &p, &hit));
                if (rc != SDL_SYSTEM_CURSOR_COUNT)
                {
                    c = rc;
                }
            }
#endif
            if (!cursors.count(c))
            {
                cursors[c] = SDL_CreateSystemCursor(c);
            }
            SDL_SetCursor(cursors[c]);
        }

        // text input (IME / on-screen keyboard)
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
            ui.begin(in, pw / scale, ph / scale, 0.f);
            app.frame(ui);
            ui.end();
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
    for (auto &[k, c] : cursors)
    {
        SDL_DestroyCursor(c);
    }
    MainQueue::setWakeUp({});
    return 0;
}
