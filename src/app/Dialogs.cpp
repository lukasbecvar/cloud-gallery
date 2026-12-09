#include "app/Views.h"
#include "core/Util.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>

namespace cg
{
    namespace
    {
        Rect frame(Ui &ui, const char *title, float w, float h, double openedAt, uint64_t animKey, bool &closeReq)
        {
            Gfx &g = ui.g;
            const Theme &t = ui.t;
            w = std::min(w, ui.W - 24);
            h = std::min(h, ui.H - 24);
            const float a = ui.anim(ui.id("dlg-anim", animKey), 1.f, 18.f, 0.f);
            g.fillRect({0, 0, ui.W, ui.H}, t.scrim.alpha(a));
            const Rect r{ui.W / 2 - w / 2, ui.H / 2 - h / 2 + (1 - a) * 16, w, h};
            g.shadow(r, 8, 24, Color::rgb(0x000000, uint8_t(0x70 * a)));
            g.fillRect(r, t.surface, 8);
            g.strokeRect(r, t.border, 8);
            g.text(FontWeight::SemiBold, 20, r.x + 24, r.y + 20, title, t.text);
            if (ui.in.key(SDLK_ESCAPE) || ui.in.key(SDLK_AC_BACK))
            {
                closeReq = true;
            }
            if (ui.in.pressed[0] && !r.contains(ui.in.mx, ui.in.my) && !ui.menuOpen() && SDL_GetTicks() / 1000.0 - openedAt > 0.2)
            {
                closeReq = true;
            }
            return {r.x + 24, r.y + 64, r.w - 48, r.h - 64 - 72};
        }

        int footer(Ui &ui, const Rect &content, const char *primary, bool primaryEnabled, bool danger, const char *cancel = "Cancel")
        {
            const float y = content.bottom() + 16;
            int res = 0;
            const float pw = std::max(100.f, ui.g.textWidth(FontWeight::SemiBold, 14, primary) + 36);
            const Rect pr{content.right() - pw, y, pw, 40};
            if (primaryEnabled)
            {
                if (ui.button(ui.id("dlg-ok"), pr, primary, "", danger ? ButtonStyle::Danger : ButtonStyle::Primary))
                {
                    res = 1;
                }
            }
            else
            {
                ui.g.fillRect(pr, ui.t.surface2, ui.t.radius);
                ui.g.textIn(FontWeight::SemiBold, 14, pr, primary, ui.t.textDim, 1);
            }
            if (cancel && ui.button(ui.id("dlg-cancel"), {pr.x - 104, y, 96, 40}, cancel, "", ButtonStyle::Ghost))
            {
                res = -1;
            }
            if (primaryEnabled && (ui.in.key(SDLK_RETURN) || ui.in.key(SDLK_KP_ENTER)))
            {
                res = 1;
            }
            return res;
        }

        void section(Ui &ui, float x, float &y, const char *title)
        {
            y += 14;
            ui.g.text(FontWeight::SemiBold, 11, x, y, title, ui.t.textDim);
            y += 24;
        }
    }

    void DialogViews::draw(App &app, Ui &ui)
    {
        Gfx &g = ui.g;
        const Theme &t = ui.t;
        auto &d = app.m_dialog;
        bool closeReq = false;

        switch (d.kind)
        {
            case App::Dialog::NewGallery:
            {
                const auto &all = app.m_settings.hostOrder;
                const float h = 64 + 50 + (d.pendingFiles.empty() ? 0 : 26) + 34 + all.size() * 36 + 50 + 72;
                const Rect c = frame(ui, "New gallery", 460, h, d.openedAt, uint64_t(d.kind), closeReq);
                float y = c.y;
                const Ui::Id field = ui.id("ng-name");
                if (SDL_GetTicks() / 1000.0 - d.openedAt < 0.05)
                {
                    ui.focus(field);
                }
                bool submit = ui.textField(field, {c.x, y, c.w, 40}, d.text, "Gallery name");
                y += 50;
                if (!d.pendingFiles.empty())
                {
                    g.text(FontWeight::Regular, 13, c.x, y, "Uploading " + Views::images(int(d.pendingFiles.size())), t.textDim);
                    y += 26;
                }
                g.text(FontWeight::SemiBold, 14, c.x, y, "Back up to hosts:", t.text);
                y += 30;
                for (const auto &id : all)
                {
                    bool on = std::find(d.hosts.begin(), d.hosts.end(), id) != d.hosts.end();
                    const auto *p = app.m_registry->get(id);
                    const std::string label = app.hostName(id) + (p && !p->supportsGalleries() ? "  · images only, no gallery link" : "");
                    if (ui.checkbox(ui.id("ng-host", std::hash<std::string>{}(id)), {c.x, y, c.w, 32}, label, on))
                    {
                        std::erase(d.hosts, id);
                        if (on)
                        {
                            d.hosts.push_back(id);
                        }
                    }
                    y += 36;
                }
                const bool ok = d.hosts.size() >= 2;
                g.textBlock(FontWeight::Regular, 12, {c.x, y + 4, c.w, 40}, ok ? "If a host deletes an image or goes down, it's loaded from the next one." : "Pick at least 2 hosts.", ok ? t.textDim : t.danger);
                const int f = footer(ui, c, "Create", ok, false);
                if ((f == 1 || (submit && ok)))
                {
                    std::vector<std::string> ordered;
                    for (const auto &id : all)
                    {
                        if (std::find(d.hosts.begin(), d.hosts.end(), id) != d.hosts.end())
                        {
                            ordered.push_back(id);
                        }
                    }
                    const std::string gid = app.createGallery(d.text, ordered);
                    if (!d.pendingFiles.empty())
                    {
                        app.addFiles(gid, d.pendingFiles);
                    }
                    d.pendingFiles.clear();
                    app.closeDialog();
                    ui.blur();
                }
                else if (f == -1 || closeReq)
                {
                    app.closeDialog();
                    ui.blur();
                }
                break;
            }
            case App::Dialog::Rename:
            {
                const Rect c = frame(ui, "Rename gallery", 440, 64 + 50 + 44 + 72, d.openedAt, uint64_t(d.kind), closeReq);
                const Ui::Id field = ui.id("rn-name");
                if (SDL_GetTicks() / 1000.0 - d.openedAt < 0.05)
                {
                    ui.focus(field);
                }
                const bool submit = ui.textField(field, {c.x, c.y, c.w, 40}, d.text, "Gallery name");
                g.textBlock(FontWeight::Regular, 12, {c.x, c.y + 50, c.w, 40}, "The name changes in the app. Anonymous galleries on the hosts keep their original title.", t.textDim);
                const int f = footer(ui, c, "Save", !trim(d.text).empty(), false);
                if (f == 1 || (submit && !trim(d.text).empty()))
                {
                    app.renameGallery(d.targetId, d.text);
                    app.closeDialog();
                    ui.blur();
                }
                else if (f == -1 || closeReq)
                {
                    app.closeDialog();
                    ui.blur();
                }
                break;
            }
            case App::Dialog::Confirm:
            {
                const auto lines = g.wrap(FontWeight::Regular, 14, d.body, 420 - 48);
                const Rect c = frame(ui, d.title.c_str(), 440, 64 + lines.size() * g.lineHeight(14) + 16 + 72, d.openedAt, uint64_t(d.kind), closeReq);
                g.textBlock(FontWeight::Regular, 14, c, d.body, t.textDim);
                const int f = footer(ui, c, d.confirmLabel.c_str(), true, d.danger);
                if (f == 1)
                {
                    auto fn = d.onConfirm;
                    app.closeDialog();
                    if (fn)
                    {
                        fn();
                    }
                }
                else if (f == -1 || closeReq)
                {
                    app.closeDialog();
                }
                break;
            }
            case App::Dialog::UploadTarget:
            {
                const std::string title = "Upload " + Views::images(int(d.pendingFiles.size()));
                const Rect c = frame(ui, title.c_str(), 460, 64 + 40 + 46 + 40 + 72, d.openedAt, uint64_t(d.kind), closeReq);
                float y = c.y;
                bool existing = d.useExisting, fresh = !d.useExisting;
                if (ui.checkbox(ui.id("ut-existing"), {c.x, y, c.w, 32}, "To an existing gallery", existing))
                {
                    d.useExisting = true;
                }
                y += 40;
                const int idx = std::clamp(d.existingIndex, 0, std::max(0, int(app.m_galleries.size()) - 1));
                const Rect combo{c.x + 28, y, c.w - 28, 38};
                const std::string current = app.m_galleries.empty() ? "" : app.m_galleries[size_t(idx)].name;
                if (ui.button(ui.id("ut-combo"), combo, "", "", ButtonStyle::Outline))
                {
                    d.useExisting = true;
                    std::vector<MenuItem> items;
                    for (size_t i = 0; i < app.m_galleries.size(); ++i)
                    {
                        MenuItem m{app.m_galleries[i].name, "", [&d, i]
                        {
                            d.existingIndex = int(i);
                            d.useExisting = true;
                        }};
                        m.checked = int(i) == idx;
                        items.push_back(m);
                    }
                    ui.openMenu(combo.x, combo.bottom() + 4, items, combo.w);
                }
                g.textIn(FontWeight::Regular, 14, {combo.x + 12, combo.y, combo.w - 44, combo.h}, current, d.useExisting ? t.text : t.textDim);
                g.icon("arrow-down", {combo.right() - 28, combo.cy() - 8, 16, 16}, t.textDim);
                y += 46;
                if (ui.checkbox(ui.id("ut-new"), {c.x, y, c.w, 32}, "To a new gallery…", fresh))
                {
                    d.useExisting = false;
                }
                const int f = footer(ui, c, "Upload", true, false);
                if (f == 1)
                {
                    if (d.useExisting && !app.m_galleries.empty())
                    {
                        const std::string gid = app.m_galleries[size_t(idx)].id;
                        app.selectGallery(gid);
                        app.addFiles(gid, d.pendingFiles);
                        d.pendingFiles.clear();
                        app.closeDialog();
                    }
                    else
                    {
                        d.text.clear();
                        d.hosts = app.m_settings.enabledInOrder();
                        app.openDialog(App::Dialog::NewGallery);
                    }
                }
                else if (f == -1 || closeReq)
                {
                    d.pendingFiles.clear();
                    app.closeDialog();
                }
                break;
            }
            case App::Dialog::Settings:
            {
                auto &s = app.m_settings;
                const Rect c = frame(ui, "Settings", 640, 900, d.openedAt, uint64_t(d.kind), closeReq);
                const Ui::Id sid = ui.id("settings-scroll");
                const float contentH = 1000;
                const float off = ui.beginScroll(sid, {c.x - 8, c.y, c.w + 16, c.h}, contentH);
                const float x = c.x;
                float y = c.y - off;
                const float w = c.w;

                section(ui, x, y, "HOSTS");
                y += g.textBlock(FontWeight::Regular, 12, {x, y, w, 40}, "New images are uploaded to every enabled host (at least 2). The order decides where images are downloaded from first.", t.textDim) + 8;
                for (size_t i = 0; i < s.hostOrder.size(); ++i)
                {
                    const std::string id = s.hostOrder[i];
                    const auto *p = app.m_registry->get(id);
                    bool on = std::find(s.enabledHosts.begin(), s.enabledHosts.end(), id) != s.enabledHosts.end();
                    const Ui::Id hid = ui.id("set-host", std::hash<std::string>{}(id));
                    if (ui.toggle(hid, {x, y, 48, 44}, on) && !s.setHostEnabled(id, on))
                    {
                        app.toast("At least 2 hosts must stay enabled");
                    }
                    g.text(FontWeight::SemiBold, 14, x + 56, y + 4, std::to_string(i + 1) + ". " + app.hostName(id), t.text);
                    char mb[32];
                    std::snprintf(mb, sizeof mb, "%.0f MB", p ? p->maxFileSize() / 1e6 : 0.0);
                    g.text(FontWeight::Regular, 12, x + 56, y + 24, std::string(p && p->supportsGalleries() ? "gallery with link" : "images only") + " · max " + mb, t.textDim);
                    if (i > 0 && ui.iconButton(hid ^ 1, {x + w - 80, y + 4, 36, 36}, "arrow-up", "Higher priority"))
                    {
                        s.moveHost(id, -1);
                    }
                    if (i + 1 < s.hostOrder.size() && ui.iconButton(hid ^ 2, {x + w - 40, y + 4, 36, 36}, "arrow-down", "Lower priority"))
                    {
                        s.moveHost(id, 1);
                    }
                    y += 50;
                }

                section(ui, x, y, "UPLOADING");
                auto switchRow = [&](const char *idName, const std::string &label, bool &value)
                {
                    const auto lines = g.wrap(FontWeight::Regular, 14, label, w - 60);
                    const float rh = std::max(40.f, lines.size() * g.lineHeight(14) + 12);
                    const bool changed = ui.toggle(ui.id(idName), {x, y + (rh - 22) / 2 - 9, 48, 40}, value);
                    g.textBlock(FontWeight::Regular, 14, {x + 56, y + (rh - lines.size() * g.lineHeight(14)) / 2, w - 60, rh}, label, t.text);
                    y += rh + 4;
                    return changed;
                };
                if (switchRow("set-strip", "Strip EXIF and GPS location before uploading (recommended – images on hosts are public)", s.stripMetadata))
                {
                    s.save();
                }
                if (switchRow("set-adult", "Adult content (marks uploads as adult/NSFW)", s.adultContent))
                {
                    s.save();
                    app.m_registry->setRating(s.adultContent ? ContentRating::Adult : ContentRating::Family);
                }

                section(ui, x, y, "APPEARANCE");
                bool dark = s.darkTheme;
                if (switchRow("set-dark", "Dark theme", dark))
                {
                    app.setTheme(dark);
                }
                if (switchRow("set-dock", "Image dock (thumbnail strip at the bottom of the viewer)", s.imageDock))
                {
                    s.save();
                }
                g.text(FontWeight::Regular, 14, x, y + 9, "Thumbnail size", t.text);
                float ts = float(s.thumbSize);
                if (ui.slider(ui.id("set-thumbs"), {x + 130, y, w - 130, 40}, ts, 120, 360, 10))
                {
                    s.thumbSize = int(ts);
                }
                if (ui.in.released[0] && ui.activeId() == ui.id("set-thumbs"))
                {
                    s.save();
                }
                y += 48;

                section(ui, x, y, "BACKUP & TRANSFER");
                y += g.textBlock(FontWeight::Regular, 12, {x, y, w, 40}, "Export all galleries to one small .cgallery file (links only – no image files) and import it on another device. " "Importing merges: nothing is duplicated, newer changes win.", t.textDim) + 8;
                switchRow("set-secrets", "Include edit/delete links (keep the file private – anyone with it can delete your images)", d.exportSecrets);
                if (ui.button(ui.id("set-export"), {x, y + 4, 170, 40}, "Export library…", "download", ButtonStyle::Primary))
                {
                    app.chooseExport(d.exportSecrets);
                }
                if (ui.button(ui.id("set-import"), {x + 180, y + 4, 170, 40}, "Import library…", "cloud-upload", ButtonStyle::Ghost))
                {
                    app.chooseImport();
                }
                y += 56;

                section(ui, x, y, "STORAGE");
                static const int steps[] = {100, 250, 500, 750, 1024, 1536, 2048, 3072, 4096, 5120, 6144, 8192, 10240};
                const int nSteps = int(std::size(steps));
                int cur = 0;
                for (int i = 0; i < nSteps; ++i)
                {
                    if (std::abs(steps[i] - s.cacheLimitMb) < std::abs(steps[cur] - s.cacheLimitMb))
                    {
                        cur = i;
                    }
                }
                float fv = float(cur);
                g.text(FontWeight::Regular, 14, x, y + 9, "Cache limit", t.text);
                if (ui.slider(ui.id("set-cache"), {x + 110, y, w - 190, 40}, fv, 0, float(nSteps - 1), 1))
                {
                    s.cacheLimitMb = steps[int(fv)];
                    app.m_loader->setLimit(int64_t(s.cacheLimitMb) * 1024 * 1024);
                }
                if (ui.in.released[0] && ui.activeId() == ui.id("set-cache"))
                {
                    s.save();
                }
                const int mb = steps[int(std::lround(fv))];
                char lim[32];
                if (mb < 1024)
                {
                    std::snprintf(lim, sizeof lim, "%d MB", mb);
                }
                else
                {
                    std::snprintf(lim, sizeof lim, "%.1f GB", mb / 1024.0);
                }
                g.textIn(FontWeight::SemiBold, 14, {x + w - 74, y, 74, 40}, lim, t.text, 2);
                y += 46;
                static int64_t usage = -1;
                static double usageAt = 0;
                if (SDL_GetTicks() / 1000.0 - usageAt > 3)
                {
                    usage = app.m_loader->usage();
                    usageAt = SDL_GetTicks() / 1000.0;
                }
                g.text(FontWeight::Regular, 13, x, y + 10, "Used: " + formatSize(std::max<int64_t>(0, usage)), t.textDim);
                if (ui.button(ui.id("set-clear"), {x + w - 140, y, 140, 38}, "Clear cache", "", ButtonStyle::Ghost))
                {
                    app.m_loader->clearCache();
                    usageAt = 0;
                    app.toast("Cache cleared");
                }
                y += 50;
                y += g.textBlock(FontWeight::Regular, 12, {x, y, w, 40}, "Data: " + app.m_dataDir, t.textDim);
                g.text(FontWeight::Regular, 12, x, y + 4, std::string(kAppName) + " " + kAppVersion, t.textDim);
                ui.endScroll();
                if (footer(ui, c, "Done", true, false, nullptr) != 0 || closeReq)
                {
                    app.closeDialog();
                }
                break;
            }
            default:
                app.closeDialog();
                break;
        }
    }
}
