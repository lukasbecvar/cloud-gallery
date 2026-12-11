#include "app/Views.h"
#include "core/Util.h"
#include <algorithm>
#include <cmath>

namespace cg
{
    namespace
    {
        constexpr float kTitleH = 40;
        constexpr float kSidebarW = 284;
        constexpr float kNarrow = 760;
        constexpr float kStatusH = 28;

        std::string sortLabel(const std::string &m)
        {
            if (m == "name")
            {
                return "Name";
            }
            if (m == "newest")
            {
                return "Newest";
            }
            if (m == "oldest")
            {
                return "Oldest";
            }
            if (m == "size")
            {
                return "Largest";
            }
            if (m == "updated")
            {
                return "Recently changed";
            }
            if (m == "random")
            {
                return "Random";
            }
            return "Custom order";
        }

        // index of the slot under the pointer during a drag
        int dropSlot(float pos, float start, float itemSize, int count)
        {
            return std::clamp(int(std::floor((pos - start) / itemSize)), 0, std::max(0, count - 1));
        }

        // where item `i` is shown while item `from` is being dragged to `to`
        int shiftedSlot(int i, int from, int to)
        {
            if (from < 0 || i == from)
            {
                return i;
            }
            if (from < to && i > from && i <= to)
            {
                return i - 1;
            }
            if (to < from && i >= to && i < from)
            {
                return i + 1;
            }
            return i;
        }
    }

    std::string Views::images(int n)
    {
        return n == 1 ? "1 image" : std::to_string(n) + " images";
    }

    void Views::spinner(Ui &ui, float cx, float cy, float r, Color c)
    {
        const int n = 8;
        const double t = ui.time * 1.6;
        for (int i = 0; i < n; ++i)
        {
            const float a = float(i) / n * 6.2831853f;
            const float phase = float(std::fmod(t - double(i) / n + 10.0, 1.0));
            const float s = r * 0.22f;
            ui.g.fillRect({cx + std::cos(a) * r - s, cy + std::sin(a) * r - s, 2 * s, 2 * s}, c.alpha(0.2f + 0.8f * (1 - phase)), s);
        }
        ui.redraw();
    }

    void Views::shimmer(Ui &ui, const Rect &r, float radius, bool downloading)
    {
        Gfx &g = ui.g;
        const Theme &t = ui.t;
        // a soft highlight sweeps across the placeholder; a host download also shows a pulsing download icon
        const double period = downloading ? 1.1 : 1.6;
        const float phase = float(std::fmod(ui.time, period) / period);
        const float band = std::max(36.f, r.w * 0.55f);
        const float x = r.x - band + (r.w + band) * phase;
        const Color hi = t.dark ? Color::rgb(0xffffff, 0x16) : Color::rgb(0xffffff, 0xb0);
        g.pushClip(r);
        g.gradientH({x, r.y, band / 2, r.h}, hi.alpha(0), hi);
        g.gradientH({x + band / 2, r.y, band / 2, r.h}, hi, hi.alpha(0));
        g.popClip();
        if (downloading)
        {
            const float s = std::clamp(std::min(r.w, r.h) * 0.22f, 14.f, 28.f);
            const float pulse = 0.55f + 0.45f * float(std::sin(ui.time * 4.0));
            g.icon("download", {r.cx() - s / 2, r.cy() - s / 2, s, s}, t.textDim.alpha(pulse));
        }
        (void)radius;
        ui.redraw();
    }

    void Views::defaultThumb(Ui &ui, const Rect &r, bool video)
    {
        // same look for every item without a picture: the theme surface with a photo icon (videos get their play badge on top)
        Gfx &g = ui.g;
        const Theme &t = ui.t;
        if (!video)
        {
            const float s = std::clamp(std::min(r.w, r.h) * 0.34f, 18.f, 68.f);
            g.icon("image", {r.cx() - s / 2, r.cy() - s / 2, s, s}, t.textDim.alpha(0.55f));
        }
    }

    bool Views::restoreOverlay(App &app, Ui &ui, const ImageItem &it, const Rect &r, Ui::Id id, bool compact, bool onImage)
    {
        Gfx &g = ui.g;
        const Theme &t = ui.t;
        const VideoRestore *restore = app.videoRestore(it.row.id);
        if (!restore)
        {
            return false;
        }
        const bool running = restore->state == VideoRestore::State::Running && restore->downloading();
        const bool failed = restore->state == VideoRestore::State::Failed;
        const bool done = restore->state == VideoRestore::State::Done && restore->downloading();
        if (!running && !failed && !done)
        {
            return false; // staged/cached original: nothing was downloaded
        }
        const float a = ui.anim(id ^ 0x51, running || failed ? 1.f : 0.f, done ? 5.f : 10.f, 0.f); // fades out after success
        if (a < 0.01f)
        {
            return false;
        }
        const float p = ui.anim(id ^ 0x52, done ? 1.f : restore->progress(), 6.f, 0.f);
        const Color fg = onImage ? Color::rgb(0xffffff) : t.text;
        g.fillRect(r, (onImage ? Color::rgb(0x000000, 0x96) : t.bg.alpha(0.55f)).alpha(a), compact ? 4 : t.radius);
        const float radius = compact ? std::min(r.w, r.h) * 0.34f : std::clamp(std::min(r.w, r.h) * 0.17f, 18.f, 34.f);
        const float thick = compact ? 3.f : std::max(3.f, radius * 0.15f);
        const float cy = compact ? r.cy() : r.cy() - 8;
        g.ring(r.cx(), cy, radius, thick, 0.f, 1.f, fg.alpha(0.22f * a));
        if (failed)
        {
            g.ring(r.cx(), cy, radius, thick, 0.f, 1.f, t.danger.alpha(a));
            const float s = radius * 0.9f;
            g.icon("alert", {r.cx() - s / 2, cy - s / 2, s, s}, t.danger.alpha(a));
        }
        else
        {
            g.ring(r.cx(), cy, radius, thick, 0.f, std::max(0.02f, p), (done ? t.success : t.accent).alpha(a));
            if (done)
            {
                const float s = radius * 0.9f;
                g.icon("check", {r.cx() - s / 2, cy - s / 2, s, s}, t.success.alpha(a));
            }
            else
            {
                const std::string pct = std::to_string(int(std::lround(restore->progress() * 100))) + "%";
                g.textIn(FontWeight::SemiBold, compact ? 9.f : std::clamp(radius * 0.5f, 11.f, 16.f), {r.cx() - radius, cy - radius, radius * 2, radius * 2}, pct, fg.alpha(a), 1);
            }
        }
        if (!compact)
        {
            const int parts = restore->parts.load();
            const std::string label = failed ? "Download failed" : "Part " + std::to_string(std::clamp(restore->part.load(), 1, std::max(1, parts))) + "/" + std::to_string(parts);
            g.textIn(FontWeight::SemiBold, 12, {r.x + 6, cy + radius + 6, r.w - 12, 18}, label, (failed ? t.danger : fg).alpha(a), 1, true);
        }
        if (failed && ui.hovering(r))
        {
            ui.tooltip((restore->error.empty() ? std::string("Downloading the video failed") : restore->error) + "\nClick to try again");
        }
        if (running || a < 0.99f)
        {
            ui.redraw(); // progress comes from a worker: keep drawing only while it moves or fades
        }
        return true;
    }

    void Views::draw(App &app, Ui &ui)
    {
        Gfx &g = ui.g;
        const Theme &t = ui.t;
        g.clear(t.bg);
        const bool mobile = app.m_chrome.titleH == 0 && !(SDL_GetWindowFlags(app.m_window) & SDL_WINDOW_BORDERLESS);
        float top = 0;
        app.m_chrome.noDrag.clear();
        if (!mobile)
        {
            app.m_chrome.titleH = kTitleH;
            titleBar(app, ui, {0, 0, ui.W, kTitleH});
            top = kTitleH;
        }
        const bool narrow = ui.W < kNarrow;
        const Rect body{0, top, ui.W, ui.H - top - kStatusH};
        const Rect statusR{0, ui.H - kStatusH, ui.W, kStatusH};
        const Rect popupR = transfersRect(app, ui);
        ui.setPointerBlocked(!popupR.empty() && popupR.contains(ui.in.mx, ui.in.my)); // the transfers popup is rendered on top
        if (!narrow)
        {
            sidebar(app, ui, {0, top, kSidebarW, body.h});
            g.fillRect({kSidebarW, top, 1, body.h}, t.border);
        }
        const Rect main = narrow ? body : Rect{kSidebarW + 1, top, ui.W - kSidebarW - 1, body.h};
        if (app.m_galleries.empty())
        {
            emptyState(app, ui, main, narrow);
        }
        else
        {
            galleryView(app, ui, main, narrow);
        }
        if (narrow && app.m_drawerOpen)
        {
            const float a = ui.anim(ui.id("drawer"), 1.f, 18.f, 0.f);
            g.fillRect(body, t.scrim.alpha(0.6f * a));
            if (ui.in.pressed[0] && ui.in.mx > std::min(320.f, ui.W * 0.86f))
            {
                app.m_drawerOpen = false;
            }
            const float w = std::min(320.f, ui.W * 0.86f);
            sidebar(app, ui, {-w * (1 - a), top, w, body.h});
        }
        ui.setPointerBlocked(false); // render on-top panels with pointer access restored
        statusBar(app, ui, statusR);
        transfersPopup(app, ui);
        if (app.m_dropHover)
        {
            dropOverlay(app, ui);
        }
    }

    void Views::titleBar(App &app, Ui &ui, const Rect &r)
    {
        Gfx &g = ui.g;
        const Theme &t = ui.t;
        g.fillRect(r, t.sidebar);
        g.fillRect({r.x, r.bottom() - 1, r.w, 1}, t.border);
        g.svg("app", {r.x + 12, r.cy() - 10, 20, 20});
        g.text(FontWeight::SemiBold, 13, r.x + 40, r.cy() - g.lineHeight(13) / 2, kAppName, t.text);
        const float nameW = g.textWidth(FontWeight::SemiBold, 13, kAppName);
        if (const GalleryRow *gal = app.currentGallery())
        {
            g.textIn(FontWeight::Regular, 13, {r.x + 48 + nameW, r.y, r.w - 360 - nameW, r.h}, "—  " + gal->name, t.textDim);
        }
        else if (app.virtualView())
        {
            g.textIn(FontWeight::Regular, 13, {r.x + 48 + nameW, r.y, r.w - 360 - nameW, r.h}, app.searchMode() ? "—  Search" : "—  All images", t.textDim);
        }
        const bool maximized = (SDL_GetWindowFlags(app.m_window) & SDL_WINDOW_MAXIMIZED) != 0;
        app.m_chrome.maximized = maximized;
        float x = r.right() - 46 * 3;
        const Rect themeBtn{x - 42, r.y + 5, 34, 30};
        app.m_chrome.noDrag.push_back(themeBtn);
        if (ui.iconButton(ui.id("theme"), themeBtn, t.dark ? "sun" : "moon", t.dark ? "Light theme" : "Dark theme", t.text))
        {
            app.setTheme(!t.dark);
        }

        struct B
        {
            const char *icon;
            const char *tip;
            int act;
        };

        const B buttons[] = {{"win-min", "Minimize", 0}, {maximized ? "win-restore" : "win-max", maximized ? "Restore" : "Maximize", 1}, {"close", "Close", 2}};
        for (const B &b : buttons)
        {
            const Rect br{x, r.y, 46, r.h - 1};
            app.m_chrome.noDrag.push_back(br);
            const Ui::Id id = ui.id("win", uint64_t(b.act));
            const Ui::Hit h = ui.interact(id, br);
            const bool closeHover = b.act == 2 && h.hovered;
            g.fillRect(br, closeHover ? Color::rgb(0xe5484d) : t.hover.alpha(h.hovered ? 1.f : 0.f));
            g.icon(b.icon, {br.cx() - 8, br.cy() - 8, 16, 16}, closeHover ? Color::rgb(0xffffff) : t.text);
            if (h.hovered)
            {
                ui.tooltip(b.tip);
            }
            if (h.clicked)
            {
                if (b.act == 0)
                {
                    SDL_MinimizeWindow(app.m_window);
                }
                else if (b.act == 1)
                {
                    maximized ? SDL_RestoreWindow(app.m_window) : SDL_MaximizeWindow(app.m_window);
                }
                else if (app.requestQuit())
                {
                    SDL_Event e{};
                    e.type = SDL_EVENT_QUIT;
                    SDL_PushEvent(&e);
                }
            }
            x += 46;
        }
    }

    void Views::openGalleryMenu(App &app, Ui &ui, const std::string &id, float x, float y)
    {
        std::vector<MenuItem> items;
        items.push_back({"Open", "images", [&app, id] { app.selectGallery(id); }});
        items.push_back({"Slideshow", "presentation", [&app, id]
        {
            app.selectGallery(id);
            app.openViewer(0, true);
        }});
        items.push_back({"Add images…", "image-plus", [&app, id]
        {
            app.selectGallery(id);
            app.chooseFilesToAdd(id);
        }});
        items.push_back({"Rename…", "edit", [&app, id]
        {
            app.m_dialog.targetId = id;
            if (auto g = app.m_db.gallery(id))
            {
                app.m_dialog.text = g->name;
            }
            app.openDialog(App::Dialog::Rename);
        }});
        items.push_back(MenuItem::sep());
        for (const auto &[host, url] : app.galleryLinks(id))
        {
            items.push_back({"Copy gallery link – " + host, "link", [&app, url = url, host = host] { app.copy(url, "gallery link (" + host + ")"); }});
        }
        items.push_back({"Copy direct links of all images", "copy", [&app, id] { app.copy(app.galleryCode(id, "links"), "direct links"); }});
        items.push_back({"Hosts…", "cloud-upload", [&app, id] { app.openGalleryHosts(id); }});
        items.push_back({"Retry failed uploads", "refresh", [&app, id] { app.retryFailed(id); }});
        items.push_back(MenuItem::sep());
        MenuItem del{"Delete from app…", "trash", [&app, id]
        {
            const auto g = app.m_db.gallery(id);
            app.confirm("Delete gallery?", "“" + (g ? g->name : std::string()) + "” will be removed from this app together with its image links. " "Copies on the image hosts are not touched, but without the links you won't find them again.", "Delete", [&app, id] { app.deleteGallery(id); });
        }};
        del.danger = true;
        items.push_back(del);
        ui.openMenu(x, y, std::move(items), 260);
    }

    void Views::sidebar(App &app, Ui &ui, const Rect &r)
    {
        Gfx &g = ui.g;
        const Theme &t = ui.t;
        g.fillRect(r, t.sidebar);
        const float pad = 14;
        float y = r.y + pad;
        const bool mobileMenu = app.m_chrome.titleH == 0;
        auto openNewGallery = [&app]
        {
            app.m_dialog.text.clear();
            app.m_dialog.pendingFiles.clear();
            app.m_dialog.hosts = app.m_settings.enabledInOrder();
            app.openDialog(App::Dialog::NewGallery);
            app.m_drawerOpen = false;
        };

        if (!mobileMenu)
        {
            // "New gallery" and "Import" side by side (no folder import on Android: its folder picker gives URIs that cannot be listed)
#ifndef SDL_PLATFORM_ANDROID
            const float importW = 108;
#else
            const float importW = 0;
#endif
            const float newW = r.w - 2 * pad - (importW > 0 ? importW + 8 : 0);
            if (ui.button(ui.id("new-gallery"), {r.x + pad, y, newW, 40}, "New gallery", "plus", ButtonStyle::Primary))
            {
                openNewGallery();
            }
            if (importW > 0)
            {
                const Rect ir{r.x + pad + newW + 8, y, importW, 40};
                if (ui.button(ui.id("import-folder"), ir, "Import", "image-plus", ButtonStyle::Ghost))
                {
                    app.chooseImportFolder();
                }
                if (ui.hovering(ir))
                {
                    ui.tooltip("Import folders: each becomes a gallery with its name (files with names a gallery already has are skipped). You can also drop folders on the window.");
                }
            }
            y += 40 + 12;
        }
        else
        {
            y += 4;
        }

        // "All images": every image of every gallery in one view
        if (!app.m_galleries.empty())
        {
            const Rect row{r.x, y, r.w, 44};
            const bool selected = app.allMode();
            const Ui::Id id = ui.id("all-images");
            const Ui::Hit h = ui.interact(id, row);
            const float hv = ui.anim(id ^ 1, h.hovered ? 1.f : 0.f, 20.f);
            g.fillRect(row.inset(6, 1), selected ? t.accentSoft : t.hover.alpha(hv), t.radius);
            g.icon("images", {row.x + 26, row.cy() - 11, 22, 22}, selected ? t.accent : t.textDim);
            int total = 0;
            for (const auto &gal : app.m_galleries)
            {
                total += gal.imageCount;
            }
            g.textIn(selected ? FontWeight::SemiBold : FontWeight::Regular, 14, {row.x + 72, row.y, row.w - 140, row.h}, "All images", t.text);
            g.textIn(FontWeight::Regular, 12, {row.right() - 90, row.y, 74, row.h}, std::to_string(total), t.textDim, 2);
            if (h.hovered)
            {
                ui.setCursor(SDL_SYSTEM_CURSOR_POINTER);
            }
            if (h.clicked)
            {
                app.selectGallery(kAllImagesId);
                app.m_drawerOpen = false;
            }
            y += 44 + 14;
        }
        else
        {
            y += 6;
        }

        g.text(FontWeight::SemiBold, 11, r.x + pad, y, "GALLERIES", t.textDim);
        const Rect sortBtn{r.right() - pad - 28, y - 6, 28, 28};
        const bool customSort = app.m_settings.gallerySort == "custom";
        if (ui.iconButton(ui.id("gallery-sort"), sortBtn, "sort", "Sort galleries", customSort ? t.textDim : t.accent))
        {
            std::vector<MenuItem> items;
            const std::pair<const char *, const char *> modes[] = {{"custom", "Custom order (drag to reorder)"}, {"oldest", "Oldest first"}, {"newest", "Newest first"}, {"updated", "Recently changed"}, {"name", "Name"}};
            for (const auto &[m, label] : modes)
            {
                MenuItem it{label, "", [&app, m = std::string(m)]
                {
                    app.m_settings.gallerySort = m;
                    app.m_settings.save();
                    app.reloadGalleries();
                }};
                it.checked = app.m_settings.gallerySort == m;
                items.push_back(it);
            }
            ui.openMenu(sortBtn.x, sortBtn.bottom() + 4, items, 250);
        }
        y += 26;


        // list
        const float footerH = mobileMenu ? 108 : 52;
        const Rect listR{r.x, y, r.w, std::max(0.f, r.bottom() - footerH - y)};
        std::vector<int> visible;
        std::set<std::string> withResults; // galleries that hold a found photo or video
        if (app.searchMode())
        {
            for (const ImageItem &it : app.m_images)
            {
                withResults.insert(it.row.galleryId);
            }
        }
        for (int i = 0; i < int(app.m_galleries.size()); ++i)
        {
            if (app.m_search.empty() || containsI(app.m_galleries[i].name, app.m_search) || withResults.count(app.m_galleries[i].id))
            {
                visible.push_back(i);
            }
        }
        const float rowH = 62;
        const Ui::Id listId = ui.id("gallery-list");
        const float off = ui.beginScroll(listId, listR, visible.size() * rowH + 8, 180);
        auto &drag = app.m_drag;
        const bool dragging = drag.active && drag.gallery;
        if (dragging)
        {
            drag.to = dropSlot(ui.in.my + off, listR.y, rowH, int(visible.size()));
            ui.setCursor(SDL_SYSTEM_CURSOR_MOVE);
        }
        const bool canReorder = customSort && app.m_search.empty();
        auto drawRow = [&](int vi, const Rect &row, bool lifted)
        {
            const GalleryRow &gal = app.m_galleries[visible[vi]];
            const bool selected = gal.id == app.m_current;
            const Ui::Id id = ui.id("g", std::hash<std::string>{}(gal.id));
            Ui::Hit h;
            if (!lifted && !dragging)
            {
                h = ui.interact(id, row, canReorder || ui.in.touch);
            }
            const float hv = ui.anim(id ^ 1, h.hovered ? 1.f : 0.f, 20.f);
            Color bg = selected ? t.accentSoft : t.hover.alpha(hv);
            if (lifted)
            {
                g.shadow(row, 6, 12, Color::rgb(0x000000, 0x50));
                bg = t.surface2;
            }
            g.fillRect(row.inset(6, 1), bg, t.radius);
            if (lifted)
            {
                g.strokeRect(row.inset(6, 1), t.accent, t.radius);
            }
            const Rect cover{row.x + 14, row.cy() - 23, 46, 46};
            g.fillRect(cover, t.surface2, 5);
            bool coverDrawn = false;
            if (!gal.coverImageId.empty())
            {
                TexEntry *tex = app.texture(gal.coverImageId, 256);
                if (tex->tex)
                {
                    // corner mask = what is behind the cover: the row background composited on the sidebar
                    const Color under = lifted ? t.surface2 : t.sidebar.mix(Color{bg.r, bg.g, bg.b, 255}, bg.a / 255.f);
                    g.image(tex->tex, cover, true, 5, under);
                    coverDrawn = true;
                }
            }
            if (!coverDrawn)
            {
                g.icon("images", cover.inset(13), t.textDim);
            }
            const float tx = cover.right() + 12;
            float rightPad = 16;
            if (gal.pendingCount > 0)
            {
                spinner(ui, row.right() - 26, row.cy(), 7, t.accent);
                rightPad = 40;
            }
            else if (gal.failedCount > 0 || gal.warningCount > 0)
            {
                // red: something has fewer than 2 copies; yellow: only an extra host failed (e.g. 2 of 3)
                g.fillRect({row.right() - 30, row.cy() - 4, 8, 8}, gal.failedCount > 0 ? t.danger : t.warning, 4);
                rightPad = 40;
                if (ui.hovering({row.right() - 36, row.cy() - 10, 20, 20}))
                {
                    ui.tooltip(gal.failedCount > 0 ? std::to_string(gal.failedCount) + " failed uploads – some items have fewer than 2 copies" : std::to_string(gal.warningCount) + (gal.warningCount == 1 ? " extra copy" : " extra copies") + " failed – every item still has 2 copies");
                }
            }
            g.textIn(selected ? FontWeight::SemiBold : FontWeight::Regular, 14, {tx, row.y + 11, row.right() - tx - rightPad, 20}, gal.name, t.text);
            g.textIn(FontWeight::Regular, 12, {tx, row.y + 32, row.right() - tx - rightPad, 18}, images(gal.imageCount), t.textDim);
            if (h.hovered)
            {
                ui.setCursor(SDL_SYSTEM_CURSOR_POINTER);
            }
            if (h.clicked)
            {
                app.selectGallery(gal.id);
                app.m_drawerOpen = false;
            }
            if (h.rightClicked)
            {
                openGalleryMenu(app, ui, gal.id, ui.in.mx, ui.in.my);
            }
            if ((h.longPressed && !ui.in.touch) || (h.dragStarted && canReorder))
            {
                if (canReorder)
                {
                    drag = {};
                    drag.active = true;
                    drag.gallery = true;
                    drag.from = drag.to = vi;
                    drag.grabDy = ui.in.my - row.y;
                }
            }
        };
        for (int vi = 0; vi < int(visible.size()); ++vi)
        {
            if (dragging && vi == drag.from)
            {
                continue;
            }
            const int slot = dragging ? shiftedSlot(vi, drag.from, drag.to) : vi;
            const float targetY = listR.y + slot * rowH - off;
            const float yy = ui.anim(ui.id("gy", std::hash<std::string>{}(app.m_galleries[visible[vi]].id)), targetY, 22.f);
            const Rect row{listR.x, yy, listR.w, rowH};
            if (row.bottom() < listR.y || row.y > listR.bottom())
            {
                continue;
            }
            drawRow(vi, row, false);
        }
        ui.endScroll();
        if (dragging)
        {
            drawRow(drag.from, {listR.x, ui.in.my - drag.grabDy, listR.w, rowH}, true);
            if (ui.in.released[0])
            {
                if (drag.to != drag.from)
                {
                    const GalleryRow moved = app.m_galleries[size_t(visible[drag.from])];
                    app.m_galleries.erase(app.m_galleries.begin() + visible[drag.from]);
                    app.m_galleries.insert(app.m_galleries.begin() + visible[drag.to], moved);
                    app.commitGalleryOrder();
                }
                drag = {};
            }
            ui.redraw();
        }
        if (visible.empty())
        {
            g.textIn(FontWeight::Regular, 14, listR, app.m_galleries.empty() ? "No galleries yet" : "Nothing found", t.textDim, 1);
        }

        const Rect footer{r.x, r.bottom() - footerH, r.w, footerH};
        g.fillRect({footer.x + pad, footer.y, footer.w - 2 * pad, 1}, t.border);
        auto openSettings = [&app]
        {
            app.openDialog(App::Dialog::Settings);
            app.m_drawerOpen = false;
        };
        auto settingsRow = [&](const Rect &row) // icon and label: the whole row opens Settings
        {
            const Ui::Hit h = ui.interact(ui.id("settings"), row);
            const float hv = ui.anim(ui.id("settings") ^ 1, h.hovered ? 1.f : 0.f, 20.f);
            g.fillRect(row, t.hover.alpha(hv), t.radius);
            g.icon("settings", {row.x + 10, row.cy() - 10, 20, 20}, t.textDim.mix(t.text, hv));
            g.textIn(FontWeight::Regular, 13, {row.x + 40, row.y, row.w - 48, row.h}, "Settings", t.textDim.mix(t.text, hv));
            if (h.hovered)
            {
                ui.setCursor(SDL_SYSTEM_CURSOR_POINTER);
            }
            if (h.clicked)
            {
                openSettings();
            }
        };
        if (mobileMenu)
        {
            settingsRow({footer.x + pad - 6, footer.y + 4, footer.w - 2 * pad + 12, 40});
            if (ui.button(ui.id("new-gallery-bottom"), {footer.x + pad, footer.y + 52, footer.w - 2 * pad, 44}, "New gallery", "plus", ButtonStyle::Primary))
            {
                openNewGallery();
            }
        }
        else
        {
            settingsRow({footer.x + pad - 6, footer.cy() - 20, footer.w - 2 * pad + 12, 40});
        }
    }

    void Views::emptyState(App &app, Ui &ui, const Rect &r, bool narrow)
    {
        Gfx &g = ui.g;
        const Theme &t = ui.t;
        if (narrow && ui.iconButton(ui.id("menu"), {r.x + 10, r.y + 10, 40, 40}, "menu"))
        {
            app.m_drawerOpen = true;
        }
        const float w = std::min(r.w - 48, 480.f);
        float y = r.cy() - 150;
        g.svg("app", {r.cx() - 48, y, 96, 96});
        y += 112;
        g.textIn(FontWeight::SemiBold, 28, {r.x, y, r.w, 40}, std::string("Welcome to ") + kAppName, t.text, 1);
        y += 52;
        y += g.textBlock(FontWeight::Regular, 14, {r.cx() - w / 2, y, w, 100}, "Your galleries are stored on free image hosts – every image on at least two of them. " "The app keeps only the links and downloads images back when you need them.", t.textDim, 1);
        y += 22;
        if (ui.button(ui.id("first-gallery"), {r.cx() - 120, y, 240, 42}, "Create your first gallery", "plus", ButtonStyle::Primary))
        {
            app.m_dialog.text.clear();
            app.m_dialog.pendingFiles.clear();
            app.m_dialog.hosts = app.m_settings.enabledInOrder();
            app.openDialog(App::Dialog::NewGallery);
        }
        y += 56;
        g.textIn(FontWeight::Regular, 12, {r.x, y, r.w, 20}, "or just drop images here", t.textDim, 1);
    }

    void Views::galleryView(App &app, Ui &ui, const Rect &r, bool narrow)
    {
        Gfx &g = ui.g;
        const Theme &t = ui.t;
        const GalleryRow *gal = app.currentGallery();
        const bool all = app.virtualView();
        if (!gal && !all)
        {
            if (!app.m_galleries.empty())
            {
                app.selectGallery(app.m_galleries.front().id);
            }
            return;
        }
        if (all && app.m_galleries.empty())
        {
            app.selectGallery(std::string());
            return;
        }
        const std::string gid = all ? app.m_current : gal->id;
        const std::string title = app.searchMode() ? "Search: “" + app.m_shownSearch + "”" : all ? std::string("All images") : gal->name;
        const float padX = narrow ? 10 : 24;
        const bool iconOnly = narrow || r.w < 900; // header buttons lose their labels before they run into the title
        float x = r.x + padX;
        const float hy = r.y + 14, hh = 42;
        if (narrow)
        {
            if (ui.iconButton(ui.id("menu"), {x - 4, hy, 40, 40}, "menu"))
            {
                app.m_drawerOpen = true;
            }
            x += 40;
        }
        float right = r.right() - padX + 6;
        // more
        const Rect moreR{right - 40, hy, 40, hh};
        if (!all && ui.iconButton(ui.id("more"), moreR, "more", "More"))
        {
            std::vector<MenuItem> items;
            items.push_back({"Rename", "edit", [&app, gid]
            {
                app.m_dialog.targetId = gid;
                if (auto gg = app.m_db.gallery(gid))
                {
                    app.m_dialog.text = gg->name;
                }
                app.openDialog(App::Dialog::Rename);
            }});
            items.push_back({"Hosts…", "cloud-upload", [&app, gid] { app.openGalleryHosts(gid); }});
            items.push_back({"Retry failed uploads", "refresh", [&app, gid] { app.retryFailed(gid); }});
            items.push_back(MenuItem::sep());
            MenuItem del{"Delete from app…", "trash", [&app, gid]
            {
                const auto gg = app.m_db.gallery(gid);
                app.confirm("Delete gallery?", "“" + (gg ? gg->name : std::string()) + "” will be removed from this app together with its image links. " "Copies on the image hosts are not touched, but without the links you won't find them again.", "Delete", [&app, gid] { app.deleteGallery(gid); });
            }};
            del.danger = true;
            items.push_back(del);
            ui.openMenu(moreR.right() - 240, moreR.bottom() + 4, items);
        }
        right = all ? moreR.right() : moreR.x - 6;
        if (!all) // new images always go into a real gallery
        {
            const float addW = narrow ? 44 : iconOnly ? 92 : 150;
            if (ui.button(ui.id("add"), {right - addW, hy, addW, hh}, narrow ? "" : iconOnly ? "Add" : "Add images", "image-plus", ButtonStyle::Primary))
            {
                app.chooseFilesToAdd(gid);
            }
            right -= addW + 6;
        }
        const float shareW = iconOnly ? 44 : 100;
        const Rect shareR{right - shareW, hy, shareW, hh};
        if (ui.button(ui.id("share"), shareR, iconOnly ? "" : "Share", "share", ButtonStyle::Flat))
        {
            std::vector<MenuItem> items;
            const auto links = all ? std::vector<std::pair<std::string, std::string>>{} : app.galleryLinks(gid);
            for (const auto &[host, url] : links)
            {
                items.push_back({"Copy gallery link – " + host, "link", [&app, url = url, host = host] { app.copy(url, "gallery link (" + host + ")"); }});
            }
            if (links.empty() && !all)
            {
                MenuItem none{"Gallery links appear after the first upload"};
                none.enabled = false;
                items.push_back(none);
            }
            items.push_back(MenuItem::sep());
            items.push_back({"Copy direct links of all images", "copy", [&app, gid] { app.copy(app.galleryCode(gid, "links"), "direct links"); }});
            items.push_back({"Copy BBCode", "", [&app, gid] { app.copy(app.galleryCode(gid, "bbcode"), "BBCode"); }});
            items.push_back({"Copy HTML", "", [&app, gid] { app.copy(app.galleryCode(gid, "html"), "HTML"); }});
            ui.openMenu(shareR.x, shareR.bottom() + 4, items, 290);
        }
        right -= shareW + 4;
        const float syncW = iconOnly ? 44 : 84;
        const Rect syncR{right - syncW, hy, syncW, hh};
        if (ui.button(ui.id("sync"), syncR, iconOnly ? "" : "Sync", "cloud-upload", ButtonStyle::Ghost))
        {
            app.syncAll();
        }
        if (iconOnly && ui.hovering(syncR))
        {
            ui.tooltip("Sync: check every photo and video on the hosts");
        }
        if (iconOnly && ui.hovering(shareR))
        {
            ui.tooltip("Share links");
        }
        right -= syncW + 4;
        const float refreshW = iconOnly ? 44 : 100;
        const Rect refreshR{right - refreshW, hy, refreshW, hh};
        if (ui.button(ui.id("refresh"), refreshR, iconOnly ? "" : "Refresh", "refresh", ButtonStyle::Ghost))
        {
            app.refresh();
        }
        if (ui.hovering(refreshR))
        {
            ui.tooltip("Refresh (F5)");
        }
        right -= refreshW + 4;
        if (!app.m_images.empty())
        {
            const float slideW = iconOnly ? 44 : 124;
            if (ui.button(ui.id("slideshow"), {right - slideW, hy, slideW, hh}, iconOnly ? "" : "Slideshow", "presentation", ButtonStyle::Flat))
            {
                app.openViewer(0, true);
            }
            right -= slideW + 4;
        }
        const Rect titleR{x, hy, right - x - 8, hh};
        const Ui::Hit th = ui.interact(ui.id("title"), titleR);
        g.textIn(FontWeight::SemiBold, narrow ? 20 : 26, titleR, title, t.text);
        if (th.doubleClicked && !all)
        {
            app.m_dialog.targetId = gid;
            app.m_dialog.text = gal->name;
            app.openDialog(App::Dialog::Rename);
        }

        const float ty = hy + hh + 6, tbh = 34;
        std::vector<std::string> hostNames;
        if (!all)
        {
            for (const auto &h : app.m_currentHosts)
            {
                hostNames.push_back(app.hostName(h));
            }
        }
        float tr = r.right() - padX + 6;
        const bool selecting = !app.m_selected.empty(); // the selection bar takes this row
        if (app.m_settings.viewMode == "grid" && !narrow && !app.m_images.empty() && !selecting)
        {
            float v = float(app.m_settings.thumbSize);
            const Rect sl{tr - 130, ty, 130, tbh};
            if (ui.slider(ui.id("thumb-size"), sl, v, 120, 360, 10))
            {
                app.m_settings.thumbSize = int(v);
            }
            if (ui.hovering(sl))
            {
                ui.tooltip(all ? "Thumbnail size" : "Thumbnail size · tip: hold an image and drag it to reorder");
            }
            if (ui.in.released[0] && ui.activeId() == ui.id("thumb-size"))
            {
                app.m_settings.save();
            }
            tr -= 140;
        }
        if (app.m_images.size() > 1 && !selecting)
        {
            const std::string sl = sortLabel(app.imageSort());
            const float sw = narrow ? 40 : g.textWidth(FontWeight::SemiBold, 14, sl) + 52;
            const Rect sortR{tr - sw, ty, sw, tbh};
            if (ui.button(ui.id("img-sort"), sortR, narrow ? "" : sl, "sort", ButtonStyle::Ghost))
            {
                std::vector<MenuItem> items;
                const std::pair<const char *, const char *> modes[] = {{"custom", all ? "Gallery order" : "Custom order (drag to reorder)"}, {"oldest", "Oldest first"}, {"newest", "Newest first"}, {"name", "Name"}, {"size", "Largest first"}, {"random", app.imageSort() == "random" ? "Random (shuffle again)" : "Random"}};
                for (const auto &[m, label] : modes)
                {
                    MenuItem it{label, "", [&app, m = std::string(m)]
                    {
                        if (m == "random")
                        {
                            app.reshuffle(); // picking it again shuffles again
                        }
                        app.imageSort() = m;
                        app.m_settings.save();
                        app.reloadImages();
                    }};
                    it.checked = app.imageSort() == m;
                    items.push_back(it);
                }
                ui.openMenu(sortR.x, sortR.bottom() + 4, items, 260);
            }
            tr -= sw + 4;
        }
        if (!app.m_images.empty() && !selecting)
        {
            const bool listMode = app.m_settings.viewMode == "list";
            if (ui.iconButton(ui.id("view-list"), {tr - 34, ty, 34, tbh}, "list", "List view", listMode ? t.accent : t.textDim))
            {
                app.m_settings.viewMode = "list";
                app.m_settings.save();
            }
            tr -= 36;
            if (ui.iconButton(ui.id("view-grid"), {tr - 34, ty, 34, tbh}, "grid", "Grid view", listMode ? t.textDim : t.accent))
            {
                app.m_settings.viewMode = "grid";
                app.m_settings.save();
            }
            tr -= 40;
        }
        if (!selecting && !app.m_galleries.empty())
        {
            // search across every gallery, left of the view switches
            const float sw = std::clamp(tr - (r.x + padX) - 140, 120.f, narrow ? 170.f : 260.f);
            ui.textField(ui.id("search"), {tr - sw, ty, sw, tbh}, app.m_search, sw < 200 ? "Search…" : "Search all galleries…", "search");
            if (trim(app.m_search) != app.m_shownSearch || (trim(app.m_search).empty() && app.searchMode()))
            {
                app.onSearchChanged();
            }
            tr -= sw + 10;
        }
        size_t galleryCount = app.m_galleries.size();
        if (app.searchMode())
        {
            std::set<std::string> ids;
            for (const ImageItem &it : app.m_images)
            {
                ids.insert(it.row.galleryId);
            }
            galleryCount = ids.size();
        }
        const std::string summary = all ? images(int(app.m_images.size())) + "  ·  " + (app.searchMode() ? "in " : "") + std::to_string(galleryCount) + (galleryCount == 1 ? " gallery" : " galleries") : images(int(app.m_images.size())) + "  ·  " + join(hostNames, ", ");
        if (!selecting)
        {
            g.textIn(FontWeight::Regular, 13, {r.x + padX, ty, tr - r.x - padX, tbh}, summary, t.textDim);
        }
        else
        {
            const std::vector<std::string> ids = app.selectedIds();
            const Rect bar{r.x + padX - 6, ty - 2, r.w - 2 * padX + 12, tbh + 4};
            g.fillRect(bar, t.accentSoft, t.radius);
            if (ui.iconButton(ui.id("sel-clear"), {bar.x + 4, bar.y + 3, 32, 32}, "close", "Clear the selection (Esc)"))
            {
                app.m_selected.clear();
            }
            g.textIn(FontWeight::SemiBold, 14, {bar.x + 42, bar.y, 160, bar.h}, std::to_string(ids.size()) + " selected", t.text);
            float bx = bar.right() - 4;
            auto action = [&](const char *idName, const char *label, const char *icon, ButtonStyle style)
            {
                const float w = narrow ? 40.f : g.textWidth(FontWeight::SemiBold, 14, label) + 52;
                bx -= w + 4;
                return ui.button(ui.id(idName), {bx, bar.y + 2, w, bar.h - 4}, narrow ? "" : label, icon, style);
            };
            if (action("sel-remove", "Remove", "trash", ButtonStyle::Ghost))
            {
                app.confirm("Remove " + std::to_string(ids.size()) + (ids.size() == 1 ? " item?" : " items?"), "They are removed from the app. Copies on the hosts remain.", "Remove", [&app, ids] { app.removeImages(ids); });
            }
            if (action("sel-links", "Copy links", "link", ButtonStyle::Ghost))
            {
                std::vector<std::string> links;
                for (const ImageItem &it : app.m_images)
                {
                    if (app.m_selected.count(it.row.id))
                    {
                        const std::string c = app.imageCode(it, "links");
                        if (!c.empty())
                        {
                            links.push_back(c);
                        }
                    }
                }
                app.copy(join(links, "\n"), std::to_string(links.size()) + " links");
            }
            if (app.m_galleries.size() > 1 && action("sel-move", "Move to…", "images", ButtonStyle::Primary))
            {
                app.openMoveMenu(ui, ids, bx, bar.bottom() + 4);
            }
            if (!narrow && ids.size() < app.m_images.size() && action("sel-all", "Select all", "check", ButtonStyle::Ghost))
            {
                for (const ImageItem &it : app.m_images)
                {
                    app.m_selected.insert(it.row.id);
                }
            }
        }

        // content
        const Rect content{r.x, ty + tbh + 8, r.w, r.bottom() - (ty + tbh + 8)};
        if (app.m_images.empty() && all)
        {
            g.textIn(FontWeight::Regular, 15, {content.x, content.cy() - 40, content.w, 24}, app.searchMode() ? "No photo or video name contains “" + app.m_shownSearch + "”" : "No images yet – add some to a gallery", t.textDim, 1);
            return;
        }
        if (app.m_images.empty())
        {
            const float w = std::min(content.w - 48, 460.f);
            const Rect card{content.cx() - w / 2, content.cy() - 140, w, 260};
            g.fillRect({card.cx() - 32, card.y + 34, 64, 64}, t.accentSoft, 10);
            g.icon("cloud-upload", {card.cx() - 15, card.y + 51, 30, 30}, t.accent);
            g.textIn(FontWeight::SemiBold, 18, {card.x, card.y + 112, card.w, 28}, app.m_importing ? "Preparing images…" : "Drop images here", t.text, 1);
            g.textIn(FontWeight::Regular, 14, {card.x, card.y + 142, card.w, 22}, "Every image is uploaded to " + std::to_string(hostNames.size()) + " hosts", t.textDim, 1);
            if (ui.button(ui.id("choose"), {card.cx() - 80, card.y + 182, 160, 40}, "Choose files", "", ButtonStyle::Primary))
            {
                app.chooseFilesToAdd(gid);
            }
            return;
        }
        if (app.m_settings.viewMode == "list")
        {
            list(app, ui, content, narrow);
        }
        else
        {
            grid(app, ui, content, narrow);
        }
    }

    void Views::openImageMenu(App &app, Ui &ui, int index, float x, float y)
    {
        if (index < 0 || index >= int(app.m_images.size()))
        {
            return;
        }
        const ImageItem it = app.m_images[size_t(index)];
        const std::string id = it.row.id;
        std::vector<MenuItem> items;
        items.push_back({"Open", "external", [&app, index] { app.openViewer(index); }});
        items.push_back({"Copy direct link", "link", [&app, it] { app.copy(app.imageCode(it, "links"), "direct link"); }});
        for (const auto &hostId : app.m_settings.hostOrder)
        {
            for (const auto &h : it.hosts)
            {
                if (h.hostId == hostId)
                {
                    MenuItem m{"Copy link – " + app.hostName(h.hostId) + (h.status == HostStatus::Ok ? "" : h.status == HostStatus::Failed ? "  (failed)" : h.status == HostStatus::Skipped ? "  (skipped, too large)" : "  (uploading)"), "", [&app, url = h.imageUrl, name = app.hostName(h.hostId)] { app.copy(url, "link " + name); }};
                    m.enabled = h.status == HostStatus::Ok;
                    items.push_back(m);
                }
            }
        }
        items.push_back({"Copy BBCode", "", [&app, it] { app.copy(app.imageCode(it, "bbcode"), "BBCode"); }});
        items.push_back({"Copy HTML", "", [&app, it] { app.copy(app.imageCode(it, "html"), "HTML"); }});
        items.push_back(MenuItem::sep());
        items.push_back({"Rename…", "edit", [&app, id] { app.startRenameImage(id); }});
        if (app.m_galleries.size() > 1)
        {
            items.push_back({"Move to gallery…", "images", [&app, &ui, id, x, y] { app.openMoveMenu(ui, {id}, x, y); }});
        }
        if (!app.m_viewer.open)
        {
            items.push_back({app.m_selected.count(id) ? "Unselect" : "Select", "check", [&app, index] { app.toggleSelected(index, false); }});
        }
        items.push_back({"Set as gallery cover", "star", [&app, id] { app.setCover(id); }});
        items.push_back({"Save original…", "download", [&app, id] { app.chooseSaveOriginal(id); }});
        items.push_back(MenuItem::sep());
        MenuItem rm{"Remove from gallery", "trash", [&app, id] { app.confirm("Remove image?", "The image will be removed from the gallery in the app. Copies on the hosts remain.", "Remove", [&app, id] { app.removeImage(id); }); }};
        rm.danger = true;
        items.push_back(rm);
        ui.openMenu(x, y, std::move(items), 260);
    }

    void Views::tile(App &app, Ui &ui, int index, const Rect &cell, bool lifted)
    {
        Gfx &g = ui.g;
        const Theme &t = ui.t;
        ImageItem &it = app.m_images[size_t(index)];
        const Rect card = cell.inset(5);
        const Ui::Id id = ui.id("tile", std::hash<std::string>{}(it.row.id));
        const auto &drag = app.m_drag;
        // the "…" button lies on the tile: over it the tile takes no click, so the press goes to the button (menu)
        const Rect moreR{card.right() - 38, card.y + 6, 32, 32};
        const bool overMore = !lifted && !drag.active && ui.hovering(moreR);
        Ui::Hit h;
        if (!lifted && !drag.active && !overMore)
        {
            h = ui.interact(id, card, true);
        }
        const float hv = ui.anim(id ^ 2, h.hovered || overMore || lifted ? 1.f : 0.f, 18.f);
        if (lifted)
        {
            g.shadow(card, t.radius, 16, Color::rgb(0x000000, 0x60));
        }
        g.fillRect(card, t.surface2, t.radius);

        const int texSize = card.w * g.scale() > 300 ? 512 : 256;
        TexEntry *tex = app.texture(it.row.id, texSize);
        if (tex->tex)
        {
            const float fade = ui.anim(id ^ 3, 1.f, 10.f, 0.f);
            g.image(tex->tex, card, true, t.radius, lifted ? t.bg : t.bg, fade);
        }
        else if (tex->loading)
        {
            shimmer(ui, card, t.radius, app.m_loader->downloading(it.row.id));
        }
        else if (isVideoMime(it.row.mime))
        {
            // a remote-only video has no frame until it is opened (downloaded); that is not an error
            defaultThumb(ui, card, true);
            if (!app.videoRestore(it.row.id))
            {
                g.textIn(FontWeight::Regular, 12, {card.x + 8, card.cy() + 30, card.w - 16, 18}, "Not downloaded · open to play", t.textDim, 1, true);
            }
        }
        else
        {
            defaultThumb(ui, card, false);
            g.textIn(FontWeight::Regular, 11, {card.x + 8, card.cy() + std::clamp(card.h * 0.17f, 18.f, 34.f) + 6, card.w - 16, 16}, "Unavailable · click to retry", t.textDim.alpha(0.8f), 1, true);
            if (h.hovered)
            {
                ui.tooltip(tex->error);
            }
        }

        // clearly distinguish video thumbnails from photos; a video being restored from Catbox shows its download instead
        const bool restoring = isVideoMime(it.row.mime) && restoreOverlay(app, ui, it, card, id, false, tex->tex != nullptr);
        if (isVideoMime(it.row.mime) && !restoring)
        {
            const float ps = 46;
            const Rect pr{card.cx() - ps / 2, card.cy() - ps / 2, ps, ps};
            g.fillRect(pr, Color::rgb(0x000000, 0x78), ps / 2);
            g.icon("play", pr.inset(11), Color::rgb(0xffffff));
        }

        // filename on hover
        if (hv > 0.01f)
        {
            const Rect band{card.x, card.bottom() - 52, card.w, 52};
            g.pushClip(card);
            g.gradientV(band, Color::rgb(0x000000, 0), Color::rgb(0x000000, uint8_t(176 * hv)));
            g.popClip();
            g.textIn(FontWeight::Regular, 12, {band.x + 10, band.bottom() - 26, band.w - 20, 18}, it.row.originalFilename, Color::rgb(0xffffff).alpha(hv), 0, true);
        }

        // upload badge
        const std::string st = it.state();
        if (st != "ok")
        {
            const size_t total = isVideoMime(it.row.mime) ? it.parts.size() : it.hosts.size();
            const std::string label = std::to_string(it.okHosts()) + "/" + std::to_string(total);
            const float bw = g.textWidth(FontWeight::SemiBold, 12, label) + 30;
            const Rect badge{card.x + 8, card.y + 8, bw, 22};
            const Color bc = st == "failed" ? t.danger : st == "partial" ? t.warning : Color::rgb(0x000000, 0xb0);
            g.fillRect(badge, bc, 4);
            g.icon(st == "failed" || st == "partial" ? "alert" : "cloud-upload", {badge.x + 6, badge.cy() - 7, 14, 14}, Color::rgb(0xffffff));
            g.textIn(FontWeight::SemiBold, 12, {badge.x + 24, badge.y, bw - 26, badge.h}, label, Color::rgb(0xffffff));
            if (ui.hovering(badge))
            {
                const size_t total = isVideoMime(it.row.mime) ? it.parts.size() : it.hosts.size();
                ui.tooltip(it.errors().empty() ? "Uploaded to " + std::to_string(it.okHosts()) + " of " + std::to_string(total) + (isVideoMime(it.row.mime) ? " video parts" : " hosts") : it.errors());
            }
            if (st == "uploading" || st == "pending")
            {
                double sum = 0;
                if (isVideoMime(it.row.mime))
                {
                    for (const MediaPart &part : it.parts)
                    {
                        bool done = false, uploading = false;
                        for (const PartHostRow &hh : it.partHosts)
                        {
                            if (hh.partId != part.id)
                            {
                                continue;
                            }
                            done = done || hh.status == HostStatus::Ok || hh.status == HostStatus::Failed || hh.status == HostStatus::Skipped;
                            uploading = uploading || hh.status == HostStatus::Uploading;
                            break;
                        }
                        if (done)
                        {
                            sum += 1.0;
                        }
                        else if (uploading)
                        {
                            sum += app.m_queue->partProgress(part.id, kVideoHostId);
                        }
                    }
                }
                else
                {
                    for (const auto &hh : it.hosts)
                    {
                        sum += hh.status == HostStatus::Ok || hh.status == HostStatus::Failed || hh.status == HostStatus::Skipped ? 1.0 : hh.status == HostStatus::Uploading ? app.m_queue->progress(hh.imageId, hh.hostId) : 0.0;
                    }
                }
                const size_t total = isVideoMime(it.row.mime) ? it.parts.size() : it.hosts.size();
                const float p = float(sum / std::max<size_t>(1, total));
                const Rect bar{card.x + 8, card.bottom() - 12, card.w - 16, 4};
                g.fillRect(bar, Color::rgb(0x000000, 0x60), 2);
                g.fillRect({bar.x, bar.y, bar.w * ui.anim(id ^ 4, p, 8.f), bar.h}, t.accent, 2);
            }
        }
        
        // selection: accent frame and a check in the corner
        const bool isSelected = app.m_selected.count(it.row.id) > 0;
        const float sa = ui.anim(id ^ 0x61, isSelected ? 1.f : 0.f, 18.f);
        if (sa > 0.01f)
        {
            g.fillRect(card, t.accent.alpha(0.18f * sa), t.radius);
            g.strokeRect(card, t.accent.alpha(sa), t.radius, 3);
        }
        if (!app.m_selected.empty() || isSelected)
        {
            const Rect cb{card.right() - 34, card.bottom() - 34, 26, 26};
            g.fillRect(cb, isSelected ? t.accent : Color::rgb(0x000000, 0x70), 13);
            g.strokeRect(cb, Color::rgb(0xffffff, 0xd0), 13, 1.5f);
            if (isSelected)
            {
                g.icon("check", cb.inset(5), Color::rgb(0xffffff));
            }
        }

        // more button
        if ((hv > 0.5f || overMore) && !lifted)
        {
            const Rect mb = moreR;
            g.fillRect(mb, Color::rgb(0x000000, 0x70), t.radius);
            if (ui.iconButton(ui.id("tile-more", std::hash<std::string>{}(it.row.id)), mb, "more", "", Color::rgb(0xffffff), Color::rgb(0xffffff, 0x30)))
            {
                openImageMenu(app, ui, index, mb.x, mb.bottom() + 4);
            }
        }

        if (h.hovered)
        {
            ui.setCursor(SDL_SYSTEM_CURSOR_POINTER);
        }
        if (h.clicked)
        {
            if (ui.in.ctrl() || ui.in.shift() || !app.m_selected.empty())
            {
                app.toggleSelected(index, ui.in.shift()); // selecting: plain clicks toggle until the selection is empty
            }
            else if (!isVideoMime(it.row.mime) && !tex->tex && !tex->loading)
            {
                app.retryTexture(it.row.id, texSize);
            }
            else
            {
                app.openViewer(index);
            }
        }
        if (h.rightClicked)
        {
            openImageMenu(app, ui, index, ui.in.mx, ui.in.my);
        }
        if (app.imageSort() == "custom" && !app.virtualView() && ((h.longPressed && !ui.in.touch) || h.dragStarted))
        {
            app.m_drag = {};
            app.m_drag.active = true;
            app.m_drag.from = app.m_drag.to = index;
            app.m_drag.grabDx = ui.in.mx - cell.x;
            app.m_drag.grabDy = ui.in.my - cell.y;
        }
    }

    void Views::grid(App &app, Ui &ui, const Rect &r, bool narrow)
    {
        if (ui.in.ctrl() && ui.in.wheelY != 0 && ui.hovering(r))
        {
            int delta = int(std::lround(ui.in.wheelY * 10.f));
            if (delta == 0)
            {
                delta = ui.in.wheelY > 0 ? 1 : -1;
            }
            app.m_settings.thumbSize = std::clamp(app.m_settings.thumbSize + delta, 120, 360);
            app.m_settingsSaveAt = nowMs() + 700;
            ui.in.wheelY = 0; // Ctrl+scroll resizes thumbnails instead of scrolling
        }
        const float padX = narrow ? 6 : 19;
        const float avail = r.w - 2 * padX;
        const int cols = std::max(narrow ? 2 : 3, int(avail / app.m_settings.thumbSize));
        const float cell = std::floor(avail / cols);
        const int n = int(app.m_images.size());
        const int rows = (n + cols - 1) / cols;
        const Ui::Id sid = ui.id("grid-scroll");
        const float off = ui.beginScroll(sid, r, rows * cell + 100, 3 * cell);
        auto &drag = app.m_drag;
        const bool dragging = drag.active && !drag.gallery;
        if (dragging)
        {
            const int col = std::clamp(int((ui.in.mx - r.x - padX) / cell), 0, cols - 1);
            const int row = std::max(0, int((ui.in.my - r.y + off) / cell));
            drag.to = std::clamp(row * cols + col, 0, n - 1);
            ui.setCursor(SDL_SYSTEM_CURSOR_MOVE);
            // auto-scroll near the edges
            if (ui.in.my < r.y + 40)
            {
                ui.scrollTo(sid, off - 12, false);
            }
            if (ui.in.my > r.bottom() - 40)
            {
                ui.scrollTo(sid, off + 12, false);
            }
        }
        const int firstRow = std::max(0, int(off / cell) - 1), lastRow = int((off + r.h) / cell) + 1;
        for (int i = 0; i < n; ++i)
        {
            if (dragging && i == drag.from)
            {
                continue;
            }
            const int slot = dragging ? shiftedSlot(i, drag.from, drag.to) : i;
            const int row = slot / cols, col = slot % cols;
            if (row < firstRow || row > lastRow)
            {
                if (!dragging)
                {
                    continue;
                }
            }
            const Ui::Id pid = ui.id("tilepos", std::hash<std::string>{}(app.m_images[size_t(i)].row.id));
            const float tx = ui.anim(pid, r.x + padX + col * cell, 20.f);
            const float ty = ui.anim(pid ^ 7, r.y + row * cell, 20.f);
            const Rect c{tx, ty - off, cell, cell};
            if (c.bottom() < r.y || c.y > r.bottom())
            {
                continue;
            }
            tile(app, ui, i, c, false);
        }
        ui.endScroll();
        if (dragging)
        {
            tile(app, ui, drag.from, {ui.in.mx - drag.grabDx, ui.in.my - drag.grabDy, cell, cell}, true);
            if (ui.in.released[0])
            {
                if (drag.to != drag.from)
                {
                    ImageItem moved = app.m_images[size_t(drag.from)];
                    app.m_images.erase(app.m_images.begin() + drag.from);
                    app.m_images.insert(app.m_images.begin() + drag.to, std::move(moved));
                    app.commitImageOrder();
                }
                drag = {};
            }
            ui.redraw();
        }
    }

    void Views::list(App &app, Ui &ui, const Rect &r, bool narrow)
    {
        Gfx &g = ui.g;
        const Theme &t = ui.t;
        const float padX = narrow ? 6 : 20, rowH = 68;
        const int n = int(app.m_images.size());
        const Ui::Id sid = ui.id("list-scroll");
        const float off = ui.beginScroll(sid, r, n * rowH + 100, 4 * rowH);
        auto &drag = app.m_drag;
        const bool dragging = drag.active && !drag.gallery;
        if (dragging)
        {
            drag.to = dropSlot(ui.in.my + off, r.y, rowH, n);
            ui.setCursor(SDL_SYSTEM_CURSOR_MOVE);
        }
        auto drawRow = [&](int i, const Rect &row, bool lifted)
        {
            ImageItem &it = app.m_images[size_t(i)];
            const Ui::Id id = ui.id("row", std::hash<std::string>{}(it.row.id));
            // same as the tiles: the row takes no click over its "…" button
            const Rect moreR{row.right() - 44, row.cy() - 18, 36, 36};
            const bool overMore = !lifted && !dragging && ui.hovering(moreR);
            Ui::Hit h;
            if (!lifted && !dragging && !overMore)
            {
                h = ui.interact(id, row, true);
            }
            const float hv = ui.anim(id ^ 1, h.hovered || overMore ? 1.f : 0.f, 20.f);
            if (lifted)
            {
                g.shadow(row, 6, 12, Color::rgb(0x000000, 0x50));
                g.fillRect(row, t.surface2, t.radius);
                g.strokeRect(row, t.accent, t.radius);
            }
            else
            {
                const bool rowSelected = app.m_selected.count(it.row.id) > 0;
                g.fillRect(row, rowSelected ? t.accentSoft : t.hover.alpha(hv), t.radius);
                if (rowSelected)
                {
                    g.strokeRect(row, t.accent, t.radius, 1.5f);
                }
            }
            const Rect th{row.x + 8, row.cy() - 26, 52, 52};
            g.fillRect(th, t.surface2, 4);
            TexEntry *tex = app.texture(it.row.id, 256);
            if (tex->tex)
            {
                g.image(tex->tex, th, true, 4, lifted ? t.surface2 : t.bg);
            }
            else if (tex->loading)
            {
                shimmer(ui, th, 4, false);
            }
            else if (!app.videoRestore(it.row.id))
            {
                defaultThumb(ui, th, isVideoMime(it.row.mime));
                if (!isVideoMime(it.row.mime) && ui.hovering(th))
                {
                    ui.tooltip(tex->error);
                }
            }
            const bool restoring = isVideoMime(it.row.mime) && restoreOverlay(app, ui, it, th, id, true, tex->tex != nullptr);
            if (isVideoMime(it.row.mime) && !restoring)
            {
                const float ps = 24;
                const Rect pr{th.cx() - ps / 2, th.cy() - ps / 2, ps, ps};
                g.fillRect(pr, Color::rgb(0x000000, 0x78), ps / 2);
                g.icon("play", pr.inset(5), Color::rgb(0xffffff));
            }
            float cx = th.right() + 14;
            const float statusW = 150, dateW = row.w > 640 ? 150.f : 0.f;
            const float nameW = row.right() - cx - statusW - dateW - 50;
            g.textIn(FontWeight::Regular, 14, {cx, row.y + 13, nameW, 20}, it.row.originalFilename, t.text, 0, true);
            const VideoRestore *restore = restoring ? app.videoRestore(it.row.id) : nullptr;
            if (restore && restore->state == VideoRestore::State::Running)
            {
                const int parts = restore->parts.load();
                const std::string detail = "Downloading part " + std::to_string(std::clamp(restore->part.load(), 1, std::max(1, parts))) + "/" + std::to_string(parts) + "  ·  " + std::to_string(int(std::lround(restore->progress() * 100))) + "%  ·  " + formatSize(restore->received.load()) + " / " + formatSize(restore->total.load());
                g.textIn(FontWeight::Regular, 12, {cx, row.y + 35, nameW, 18}, detail, t.accent, 0, true);
            }
            else if (restore && restore->state == VideoRestore::State::Failed)
            {
                g.textIn(FontWeight::Regular, 12, {cx, row.y + 35, nameW, 18}, "Download failed – " + (restore->error.empty() ? std::string("click to try again") : restore->error), t.danger, 0, true);
            }
            else if (tex->loading && app.m_loader->downloading(it.row.id))
            {
                g.textIn(FontWeight::Regular, 12, {cx, row.y + 35, nameW, 18}, "Downloading from the hosts…", t.accent.alpha(0.75f + 0.25f * float(std::sin(ui.time * 4.0))), 0, true);
            }
            else
            {
                g.textIn(FontWeight::Regular, 12, {cx, row.y + 35, nameW, 18}, std::to_string(it.row.width) + " × " + std::to_string(it.row.height) + "  ·  " + formatSize(it.row.sizeBytes), t.textDim);
            }
            float rx = row.right() - 50 - statusW;
            if (dateW > 0)
            {
                g.textIn(FontWeight::Regular, 12, {rx - dateW, row.y, dateW, row.h}, formatDateTime(it.row.createdAt), t.textDim);
            }
            const std::string st = it.state();
            const Color dot = st == "ok" ? t.success : st == "failed" ? t.danger : st == "partial" ? t.warning : t.accent;
            const size_t total = isVideoMime(it.row.mime) ? it.parts.size() : it.hosts.size();
            const std::string cnt = std::to_string(it.okHosts()) + "/" + std::to_string(total);
            const std::string label = st == "ok" ? "Backed up " + cnt : st == "failed" ? "Failed" : st == "partial" ? "Partial " + cnt : "Uploading " + cnt;
            g.fillRect({rx, row.cy() - 4, 8, 8}, dot, 4);
            g.textIn(FontWeight::Regular, 12, {rx + 14, row.y, statusW - 14, row.h}, label, t.textDim);
            if (ui.hovering({rx, row.y, statusW, row.h}) && !it.errors().empty())
            {
                ui.tooltip(it.errors());
            }
            if (!lifted)
            {
                if (ui.iconButton(ui.id("row-more", std::hash<std::string>{}(it.row.id)), moreR, "more", "", t.textDim.alpha(0.4f + 0.6f * hv)))
                {
                    openImageMenu(app, ui, i, row.right() - 260, row.cy() + 18);
                }
            }
            if (h.hovered)
            {
                ui.setCursor(SDL_SYSTEM_CURSOR_POINTER);
            }
            if (h.clicked)
            {
                if (ui.in.ctrl() || ui.in.shift() || !app.m_selected.empty())
                {
                    app.toggleSelected(i, ui.in.shift());
                }
                else
                {
                    app.openViewer(i);
                }
            }
            if (h.rightClicked)
            {
                openImageMenu(app, ui, i, ui.in.mx, ui.in.my);
            }
            if (app.imageSort() == "custom" && !app.virtualView() && ((h.longPressed && !ui.in.touch) || h.dragStarted))
            {
                drag = {};
                drag.active = true;
                drag.from = drag.to = i;
                drag.grabDy = ui.in.my - row.y;
            }
        };
        for (int i = 0; i < n; ++i)
        {
            if (dragging && i == drag.from)
            {
                continue;
            }
            const int slot = dragging ? shiftedSlot(i, drag.from, drag.to) : i;
            const float yy = ui.anim(ui.id("rowpos", std::hash<std::string>{}(app.m_images[size_t(i)].row.id)), r.y + slot * rowH, 22.f);
            const Rect row{r.x + padX, yy - off, r.w - 2 * padX, rowH - 4};
            if (row.bottom() < r.y || row.y > r.bottom())
            {
                continue;
            }
            drawRow(i, row, false);
        }
        ui.endScroll();
        if (dragging)
        {
            drawRow(drag.from, {r.x + padX, ui.in.my - drag.grabDy, r.w - 2 * padX, rowH - 4}, true);
            if (ui.in.released[0])
            {
                if (drag.to != drag.from)
                {
                    ImageItem moved = app.m_images[size_t(drag.from)];
                    app.m_images.erase(app.m_images.begin() + drag.from);
                    app.m_images.insert(app.m_images.begin() + drag.to, std::move(moved));
                    app.commitImageOrder();
                }
                drag = {};
            }
            ui.redraw();
        }
    }

    std::string Views::statusText(App &app, bool *problem)
    {
        *problem = app.m_statFailed > 0;
        if (app.m_listingFolders > 0)
        {
            return "Reading folder “" + app.m_listingName + "”…";
        }
        if (app.m_importing > 0)
        {
            return "Preparing " + std::to_string(app.m_importing) + (app.m_importing == 1 ? " file…" : " files…");
        }
        if (const int verifying = app.m_queue->verifyingLeft(); verifying > 0)
        {
            return "Sync: checking the copies on the hosts · " + std::to_string(verifying) + " left";
        }
        if (app.m_statPending > 0)
        {
            return (app.m_queue->paused() ? "Uploads paused · " : "Backing up · ") + std::to_string(app.m_statPending) + " left";
        }
        if (app.m_statFailed > 0)
        {
            return std::to_string(app.m_statFailed) + (app.m_statFailed == 1 ? " upload failed" : " uploads failed");
        }
        if (app.m_statWarning > 0)
        {
            // every item still has its 2 copies; only an extra host failed
            return std::to_string(app.m_statWarning) + (app.m_statWarning == 1 ? " extra copy failed · all backed up" : " extra copies failed · all backed up");
        }
        return "Everything backed up";
    }

    namespace
    {
        void miniBar(Ui &ui, const Rect &bar, float value, bool indeterminate)
        {
            Gfx &g = ui.g;
            const Theme &t = ui.t;
            g.fillRect(bar, t.border, bar.h / 2);
            if (indeterminate) // IntelliJ-style running segment when the total is unknown
            {
                const float seg = bar.w * 0.35f, pos = float(std::fmod(ui.time * 0.9, 1.0)) * (bar.w + seg) - seg;
                g.pushClip(bar);
                g.fillRect({bar.x + pos, bar.y, seg, bar.h}, t.accent, bar.h / 2);
                g.popClip();
                ui.redraw();
            }
            else
            {
                g.fillRect({bar.x, bar.y, bar.w * std::clamp(value, 0.f, 1.f), bar.h}, t.accent, bar.h / 2);
            }
        }
    }

    void Views::statusBar(App &app, Ui &ui, const Rect &r)
    {
        Gfx &g = ui.g;
        const Theme &t = ui.t;
        g.fillRect(r, t.sidebar);
        g.fillRect({r.x, r.y, r.w, 1}, t.border);
        const bool compact = r.w < 640;

        // uploads: active transfers give a real percentage, a queue waiting for a slot runs indeterminate
        const auto active = app.m_queue->active();
        const int uploadsLeft = app.m_statPending + app.m_importing;
        double sum = 0;
        for (const auto &a : active)
        {
            sum += a.progress();
        }
        const float upValue = active.empty() ? 0.f : float(sum / double(active.size()));
        // downloads: video parts have a percentage, images fetched from the hosts do not
        const auto videos = app.runningDownloads();
        const int photos = app.m_loader->downloadingCount();
        const int downloads = int(videos.size()) + photos;
        float downValue = 0;
        for (const VideoRestore *v : videos)
        {
            downValue += v->progress() / float(videos.size());
        }

        float x = r.right() - 6;
        auto segment = [&](const char *idName, const char *icon, const std::string &text, Color color, bool showBar, float value, bool indeterminate, App::Transfers popup, const std::string &tip)
        {
            const float barW = showBar ? (compact ? 44.f : 90.f) : 0.f;
            const float textW = g.textWidth(FontWeight::Regular, 12, text);
            const float w = 10 + 16 + 6 + textW + (showBar ? 10 + barW : 0) + 10;
            const Rect seg{x - w, r.y + 1, w, r.h - 1};
            x -= w;
            const Ui::Id id = ui.id(idName);
            const Ui::Hit h = ui.interact(id, seg);
            const bool openNow = app.m_transfers == popup && popup != App::Transfers::None;
            if (h.hovered || openNow)
            {
                g.fillRect(seg, t.hover);
                ui.setCursor(SDL_SYSTEM_CURSOR_POINTER);
            }
            if (h.hovered && !tip.empty())
            {
                ui.tooltip(tip);
            }
            g.icon(icon, {seg.x + 10, seg.cy() - 8, 16, 16}, color);
            g.textIn(FontWeight::Regular, 12, {seg.x + 32, seg.y, textW + 2, seg.h}, text, color);
            if (showBar)
            {
                miniBar(ui, {seg.right() - 10 - barW, seg.cy() - 2, barW, 4}, value, indeterminate);
            }
            if (h.clicked && popup != App::Transfers::None)
            {
                app.m_transfers = openNow ? App::Transfers::None : popup;
            }
            g.fillRect({seg.x, r.y + 6, 1, r.h - 12}, t.border); // separator
        };

        const std::string downText = downloads == 0 ? (compact ? "0" : "No downloads") : (compact ? std::to_string(downloads) : "Downloading " + std::to_string(downloads));
        segment("sb-down", "download", downText, downloads > 0 ? t.text : t.textDim, downloads > 0, downValue, photos > 0 || downValue <= 0.f, App::Transfers::Downloads, "Downloads: video parts from Catbox and images from the hosts");
        const bool paused = app.m_queue->paused();
        const std::string upText = app.m_importing > 0 ? (compact ? "…" : "Preparing " + std::to_string(app.m_importing)) : paused ? (compact ? "II" : "Paused · " + std::to_string(uploadsLeft) + " waiting") : uploadsLeft == 0 ? (compact ? "0" : "No uploads") : (compact ? std::to_string(uploadsLeft) : "Uploading · " + std::to_string(uploadsLeft) + " left");
        segment("sb-up", paused ? "pause" : "cloud-upload", upText, paused ? t.warning : uploadsLeft > 0 ? t.text : t.textDim, uploadsLeft > 0 && !paused, upValue, active.empty(), App::Transfers::Uploads, paused ? "Uploads are paused" : "Uploads to the hosts");
        {
            // quick pause / resume next to the upload indicator
            const Rect pr{x - 30, r.y + 2, 28, r.h - 4};
            x -= 30;
            if (ui.iconButton(ui.id("sb-pause"), pr, paused ? "play" : "pause", paused ? "Resume uploads" : "Pause uploads", paused ? t.warning : t.textDim))
            {
                app.setUploadsPaused(!paused);
            }
        }
        if (app.m_statFailed > 0)
        {
            segment("sb-failed", "alert", compact ? std::to_string(app.m_statFailed) : std::to_string(app.m_statFailed) + " failed", t.danger, false, 0, false, App::Transfers::Uploads, "Failed uploads (fewer than 2 copies): Retry or Clear");
        }
        if (!compact)
        {
            bool problem = false;
            const std::string status = statusText(app, &problem);
            const Color statusColor = app.m_statPending > 0 ? t.textDim : problem ? t.danger : app.m_statWarning > 0 ? t.warning : t.textDim;
            g.textIn(FontWeight::Regular, 12, {r.x + 14, r.y, std::max(0.f, x - r.x - 24), r.h}, status, statusColor, 0, true);
        }
    }

    namespace
    {
        constexpr float kTrHeader = 56, kTrRow = 58, kTrMore = 34, kTrFailed = 64, kTrEmpty = 52, kTrPad = 10;
        constexpr size_t kTrMaxRows = 7;
    }

    Rect Views::transfersRect(App &app, Ui &ui)
    {
        if (app.m_transfers == App::Transfers::None)
        {
            return {};
        }
        const float w = std::min(480.f, ui.W - 24);
        float h = kTrHeader + kTrPad;
        if (app.m_transfers == App::Transfers::Uploads)
        {
            const size_t active = app.m_queue->active().size();
            const size_t rows = std::min(active, kTrMaxRows);
            h += rows == 0 ? kTrEmpty : float(rows) * kTrRow;
            h += app.m_statPending > int(active) ? kTrMore : 0;
            h += app.m_statFailed > 0 ? kTrFailed : 0;
        }
        else
        {
            const size_t rows = std::min(app.runningDownloads().size(), kTrMaxRows) + (app.m_loader->downloadingCount() > 0 ? 1 : 0);
            h += rows == 0 ? kTrEmpty : float(rows) * kTrRow;
        }
        h = std::min(h, ui.H - kStatusH - 60);
        // opens above the status bar with a gap, never over it
        return {ui.W - w - 12, ui.H - kStatusH - 10 - h, w, h};
    }

    void Views::transfersPopup(App &app, Ui &ui)
    {
        Gfx &g = ui.g;
        const Theme &t = ui.t;
        const Rect r = transfersRect(app, ui);
        if (r.empty())
        {
            return;
        }
        // a click anywhere else closes it (the status bar segments toggle it themselves)
        if (ui.in.pressed[0] && !r.contains(ui.in.mx, ui.in.my) && ui.in.my < ui.H - kStatusH)
        {
            app.m_transfers = App::Transfers::None;
            return;
        }
        const bool uploads = app.m_transfers == App::Transfers::Uploads;
        g.shadow(r, 10, 22, Color::rgb(0x000000, 0x60));
        g.fillRect(r, t.surface, 10);
        g.strokeRect(r, t.border, 10);

        // header: icon, title with a count, pause, close
        g.fillRect({r.x + 14, r.y + 12, 32, 32}, t.accentSoft, 8);
        g.icon(uploads ? "cloud-upload" : "download", {r.x + 20, r.y + 18, 20, 20}, t.accent);
        std::string sub;
        if (uploads)
        {
            sub = app.m_queue->paused() ? "Paused" : app.m_statPending > 0 ? std::to_string(app.m_statPending) + " left" : "All done";
        }
        else
        {
            const int n = int(app.runningDownloads().size()) + app.m_loader->downloadingCount();
            sub = n > 0 ? std::to_string(n) + " running" : "Idle";
        }
        g.textIn(FontWeight::SemiBold, 16, {r.x + 56, r.y + 9, r.w - 210, 22}, uploads ? "Uploads" : "Downloads", t.text);
        g.textIn(FontWeight::Regular, 13, {r.x + 56, r.y + 29, r.w - 210, 18}, sub, t.textDim);
        if (uploads)
        {
            const bool paused = app.m_queue->paused();
            if (ui.button(ui.id("tr-pause"), {r.right() - 154, r.y + 12, 104, 32}, paused ? "Resume" : "Pause", paused ? "play" : "pause", ButtonStyle::Outline))
            {
                app.setUploadsPaused(!paused);
            }
        }
        if (ui.iconButton(ui.id("tr-close"), {r.right() - 44, r.y + 12, 32, 32}, "close", "Close"))
        {
            app.m_transfers = App::Transfers::None;
            return;
        }
        g.fillRect({r.x, r.y + kTrHeader, r.w, 1}, t.border);

        float y = r.y + kTrHeader + kTrPad / 2;
        const float x = r.x + 18, w = r.w - 36;
        g.pushClip(r);
        // one transfer: name on top, detail and percentage under it, a thicker bar at the bottom
        auto row = [&](const std::string &name, const std::string &detail, float value, bool indeterminate)
        {
            const std::string pct = indeterminate ? std::string() : std::to_string(int(std::lround(std::clamp(value, 0.f, 1.f) * 100))) + " %";
            const float pctW = pct.empty() ? 0.f : g.textWidth(FontWeight::SemiBold, 14, pct) + 4;
            g.textIn(FontWeight::Regular, 14, {x, y + 6, w - pctW - 12, 20}, name, t.text, 0, true);
            if (!pct.empty())
            {
                g.textIn(FontWeight::SemiBold, 14, {x + w - pctW, y + 6, pctW, 20}, pct, t.text, 2);
            }
            g.textIn(FontWeight::Regular, 13, {x, y + 26, w, 18}, detail, t.textDim, 0, true);
            miniBar(ui, {x, y + 47, w, 5}, value, indeterminate);
            y += kTrRow;
        };
        auto empty = [&](const char *text)
        {
            g.textIn(FontWeight::Regular, 14, {x, y, w, kTrEmpty - kTrPad}, text, t.textDim, 1);
            y += kTrEmpty;
        };
        if (uploads)
        {
            const auto active = app.m_queue->active();
            for (size_t i = 0; i < active.size() && i < kTrMaxRows; ++i)
            {
                const auto &a = active[i];
                row(a.filename, "to " + app.hostName(a.hostId), float(a.progress()), false);
            }
            if (active.empty())
            {
                empty(app.m_queue->paused() ? "Uploads are paused" : app.m_statPending > 0 ? "Waiting for a free slot…" : "Nothing is uploading");
            }
            if (app.m_statPending > int(active.size()))
            {
                const int more = app.m_statPending - int(active.size());
                g.textIn(FontWeight::Regular, 13, {x, y, w, kTrMore - 8}, "+ " + std::to_string(more) + " more waiting in the queue", t.textDim);
                y += kTrMore;
            }
            // only real failures (an item without its 2 copies); an extra host that failed is not shown here
            if (app.m_statFailed > 0)
            {
                const Rect box{x - 6, y + 2, w + 12, kTrFailed - 12};
                g.fillRect(box, t.danger.alpha(0.12f), 8);
                g.icon("alert", {box.x + 12, box.cy() - 9, 18, 18}, t.danger);
                g.textIn(FontWeight::SemiBold, 14, {box.x + 40, box.y, box.w - 240, box.h}, std::to_string(app.m_statFailed) + (app.m_statFailed == 1 ? " upload failed" : " uploads failed"), t.danger, 0, true);
                const Rect clearR{box.right() - 196, box.cy() - 16, 88, 32}, retryR{box.right() - 100, box.cy() - 16, 92, 32};
                if (ui.button(ui.id("clear-failed"), clearR, "Clear", "close", ButtonStyle::Ghost))
                {
                    app.clearFailedUploads();
                }
                if (ui.hovering(clearR))
                {
                    ui.tooltip("Remove the failed uploads from the queue (asks first)");
                }
                if (ui.button(ui.id("retry-all"), retryR, "Retry", "refresh", ButtonStyle::Primary))
                {
                    app.retryFailed("");
                }
            }
        }
        else
        {
            const auto videos = app.runningDownloads();
            const int photos = app.m_loader->downloadingCount();
            for (size_t i = 0; i < videos.size() && i < kTrMaxRows; ++i)
            {
                const VideoRestore &d = *videos[i];
                const int parts = d.parts.load();
                const std::string detail = "Part " + std::to_string(std::clamp(d.part.load(), 1, std::max(1, parts))) + "/" + std::to_string(parts) + "  ·  " + formatSize(d.received.load()) + " / " + formatSize(d.total.load());
                row(d.name, detail, d.progress(), false);
            }
            if (photos > 0)
            {
                const int restoring = app.m_queue->restoringCount();
                row(std::to_string(photos) + (photos == 1 ? " image" : " images") + " from the hosts", restoring > 0 ? std::to_string(restoring) + " needed for uploads" : "Loading previews and originals", 0, true);
            }
            if (videos.empty() && photos == 0)
            {
                empty("Nothing is downloading");
            }
        }
        g.popClip();
        if (app.m_queue->busy() || !app.runningDownloads().empty())
        {
            ui.redraw();
        }
    }

    void Views::dropOverlay(App &app, Ui &ui)
    {
        (void)app;
        Gfx &g = ui.g;
        const Theme &t = ui.t;
        const Rect r{12, 12, ui.W - 24, ui.H - 24};
        g.fillRect(r, t.bg.alpha(0.85f), 10);
        g.strokeRect(r, t.accent, 10, 3);
        g.icon("cloud-upload", {r.cx() - 28, r.cy() - 50, 56, 56}, t.accent);
        g.textIn(FontWeight::SemiBold, 22, {r.x, r.cy() + 14, r.w, 32}, "Drop images or folders to upload", t.text, 1);
    }

    void Views::drawToast(App &app, Ui &ui)
    {
        Gfx &g = ui.g;
        const double now = SDL_GetTicks() / 1000.0;
        const bool show = app.m_toast.until > now && !app.m_toast.text.empty();
        const float a = ui.anim(ui.id("toast"), show ? 1.f : 0.f, 14.f, 0.f);
        if (a < 0.01f)
        {
            return;
        }
        const float maxW = std::min(560.f, ui.W - 40);
        const auto lines = g.wrap(FontWeight::Regular, 14, app.m_toast.text, maxW - 36);
        float w = 0;
        for (const auto &l : lines)
        {
            w = std::max(w, g.textWidth(FontWeight::Regular, 14, l));
        }
        const float h = lines.size() * g.lineHeight(14) + 22;
        const Rect r{ui.W / 2 - (w + 36) / 2, ui.H - kStatusH - 20 - h + (1 - a) * 12, w + 36, h};
        g.shadow(r, 8, 12, Color::rgb(0x000000, uint8_t(0x50 * a)));
        g.fillRect(r, (ui.t.dark ? Color::rgb(0x2a3040) : Color::rgb(0x1e2230)).alpha(a), 8);
        g.textBlock(FontWeight::Regular, 14, {r.x + 18, r.y + 11, w, h}, app.m_toast.text, Color::rgb(0xffffff).alpha(a), 1);
        if (show && ui.in.pressed[0] && r.contains(ui.in.mx, ui.in.my))
        {
            app.m_toast.until = 0;
        }
    }
}
