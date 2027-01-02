#include "app/Views.h"
#include "core/Log.h"
#include "core/Util.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <map>

namespace cg
{
	namespace
	{
		Rect frame(Ui &ui, const char *title, float w, float h, double openedAt, uint64_t animKey, bool &closeReq)
		{
			Gfx &g = ui.g;
			const Theme &t = ui.t;
			const bool mobile = ui.W < 600;
			const float pad = mobile ? 12 : 24;
			const float margin = mobile ? 8 : 12;
			w = std::clamp(w, 1.f, std::max(1.f, ui.W - 2 * margin));
			h = std::clamp(h, 1.f, std::max(1.f, ui.H - 2 * margin));
			const float header = mobile ? 52 : 64;
			const float footerH = mobile ? 108 : 72;
			const float a = ui.anim(ui.id("dlg-anim", animKey), 1.f, 18.f, 0.f);
			g.fillRect({0, 0, ui.W, ui.H}, t.scrim.alpha(a));
			const Rect r{ui.W / 2 - w / 2, ui.H / 2 - h / 2 + (1 - a) * 16, w, h};
			g.shadow(r, 8, 24, Color::rgb(0x000000, uint8_t(0x70 * a)));
			g.fillRect(r, t.surface, 8);
			g.strokeRect(r, t.border, 8);
			g.text(FontWeight::SemiBold, mobile ? 18 : 20, r.x + pad, r.y + (mobile ? 12 : 20), title, t.text);
			if (ui.in.key(SDLK_ESCAPE) || ui.in.key(SDLK_AC_BACK))
			{
				closeReq = true;
			}
			if (ui.in.pressed[0] && !r.contains(ui.in.mx, ui.in.my) && !ui.menuOpen() && SDL_GetTicks() / 1000.0 - openedAt > 0.2)
			{
				closeReq = true;
			}
			return {r.x + pad, r.y + header, r.w - 2 * pad, std::max(0.f, r.h - header - footerH)};
		}

		int footer(Ui &ui, const Rect &content, const char *primary, bool primaryEnabled, bool danger, const char *cancel = "Cancel")
		{
			const bool mobile = ui.W < 600;
			const float y = content.bottom() + (mobile ? 12 : 16);
			int res = 0;
			if (mobile)
			{
				const Rect pr{content.x, y, content.w, 42};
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
				if (cancel && ui.button(ui.id("dlg-cancel"), {content.x, y + 48, content.w, 42}, cancel, "", ButtonStyle::Ghost))
				{
					res = -1;
				}
			}
			else
			{
				const float pw = std::min(content.w, std::max(100.f, ui.g.textWidth(FontWeight::SemiBold, 14, primary) + 36));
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
				if (cancel && ui.button(ui.id("dlg-cancel"), {std::max(content.x, pr.x - 104), y, 96, 40}, cancel, "", ButtonStyle::Ghost))
				{
					res = -1;
				}
			}
			if (primaryEnabled && (ui.in.key(SDLK_RETURN) || ui.in.key(SDLK_KP_ENTER)))
			{
				res = 1;
			}
			return res;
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
				const float h = 64 + 50 + (d.pendingFiles.empty() ? 0 : 26) + 44 + 72;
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
				std::vector<std::string> names;
				for (const auto &id : app.m_settings.enabledInOrder())
				{
					names.push_back(app.hostName(id));
				}
				for (const auto &id : app.m_settings.activePhotoStorages())
				{
					names.push_back(app.hostName(id));
				}
				std::vector<std::string> videoNames;
				for (const auto &id : app.m_settings.activeVideoHosts())
				{
					videoNames.push_back(app.hostName(id));
				}
				g.textBlock(FontWeight::Regular, 12, {c.x, y + 4, c.w, 40}, "Photos go to " + join(names, ", ") + ", videos to " + join(videoNames, " and ") + ". Hosts are set in Settings.", t.textDim);
				const int f = footer(ui, c, "Create", true, false);
				if (f == 1 || submit)
				{
					const std::string gid = app.createGallery(d.text);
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
			case App::Dialog::AddLinks:
			{
				auto take = [&d](const std::string &text)
				{
					for (const std::string &l : findLinks(text))
					{
						if (std::find(d.links.begin(), d.links.end(), l) == d.links.end())
						{
							d.links.push_back(l);
						}
					}
				};
				if (findLinks(d.text).size() > 1)
				{
					take(d.text);
					d.text.clear();
				}
				const auto gal = app.m_db.gallery(d.targetId);
				const std::string title = "Add from links" + (gal ? " to “" + gal->name + "”" : std::string());
				constexpr float rowH = 32;
				constexpr size_t maxRows = 6;
				const size_t shown = std::min(d.links.size(), maxRows);
				const float listH = d.links.empty() ? 0.f : shown * rowH + (d.links.size() > maxRows ? 22.f : 0.f) + 10;
				const Rect c = frame(ui, title.c_str(), 560, 64 + 40 + 10 + listH + 40 + 66 + 72, d.openedAt, uint64_t(d.kind), closeReq);
				const Ui::Id field = ui.id("al-links");
				if (SDL_GetTicks() / 1000.0 - d.openedAt < 0.05)
				{
					ui.focus(field);
				}
				const bool typed = !findLinks(d.text).empty();
				const bool enter = ui.textField(field, {c.x, c.y, c.w - 48, 40}, d.text, "https://…  paste one or more links", "link");
				const bool plus = ui.iconButton(ui.id("al-plus"), {c.right() - 40, c.y, 40, 40}, "plus", "Add to the list (Enter)", typed ? t.accent : t.textDim);
				bool submitAll = false;
				if ((enter || plus) && typed)
				{
					take(d.text);
					d.text.clear();
					ui.focus(field);
				}
				else if (enter && trim(d.text).empty() && !d.links.empty())
				{
					submitAll = true;
				}
				float y = c.y + 50;
				int removeAt = -1;
				for (size_t i = 0; i < shown; ++i)
				{
					const size_t idx = d.links.size() - shown + i;
					const Rect row{c.x, y, c.w, rowH - 4};
					g.fillRect(row, t.surface2, t.radius);
					g.textIn(FontWeight::Regular, 13, {row.x + 10, row.y, row.w - 48, row.h}, d.links[idx], t.text, 0, true);
					if (ui.iconButton(ui.id("al-remove", uint64_t(idx)), {row.right() - 30, row.y + 1, 26, 26}, "close", "Remove", t.textDim))
					{
						removeAt = int(idx);
					}
					y += rowH;
				}
				if (d.links.size() > maxRows)
				{
					g.textIn(FontWeight::Regular, 12, {c.x, y, c.w, 18}, "… and " + std::to_string(d.links.size() - maxRows) + " more above", t.textDim);
					y += 22;
				}
				if (removeAt >= 0)
				{
					d.links.erase(d.links.begin() + removeAt);
				}
				if (!d.links.empty())
				{
					y += 10;
				}
				ui.checkbox(ui.id("al-link-only"), {c.x, y, c.w, 32}, "Keep at the links only, don't upload anywhere", d.linkOnly);
				y += 40;
				const char *where = d.linkOnly ? "Each file is downloaded once to check it and show it; it stays only at its link, a single copy that counts as complete."
					: "Each file is downloaded, added like one from disk and uploaded to the gallery's hosts.";
				g.textBlock(FontWeight::Regular, 12, {c.x, y, c.w, 62}, std::string("Direct links to JPG, PNG, GIF or videos from any site; a page link works when the page shares its picture or video, an Imgbox gallery link adds all its images. ") + where, t.textDim);
				const size_t count = d.links.size() + (typed ? findLinks(d.text).size() : 0);
				const std::string label = count > 1 ? "Add " + std::to_string(count) + " links" : "Add";
				const bool ok = count > 0 && gal.has_value();
				const int f = footer(ui, c, label.c_str(), ok, false);
				if (ok && (f == 1 || submitAll))
				{
					take(d.text);
					app.addFiles(d.targetId, d.links, d.linkOnly);
					d.links.clear();
					d.text.clear();
					app.closeDialog();
					ui.blur();
				}
				else if (f == -1 || closeReq)
				{
					d.links.clear();
					app.closeDialog();
					ui.blur();
				}
				break;
			}
			case App::Dialog::RenameImage:
			{
				const Rect c = frame(ui, d.title.c_str(), 440, 64 + 50 + 44 + 72, d.openedAt, uint64_t(d.kind), closeReq);
				const Ui::Id field = ui.id("rni-name");
				if (SDL_GetTicks() / 1000.0 - d.openedAt < 0.05)
				{
					ui.focus(field);
				}
				const float suffixW = d.suffix.empty() ? 0.f : g.textWidth(FontWeight::Regular, 14, d.suffix) + 12;
				const bool submit = ui.textField(field, {c.x, c.y, c.w - suffixW, 40}, d.text, "Name");
				if (!d.suffix.empty())
				{
					g.textIn(FontWeight::Regular, 14, {c.right() - suffixW + 8, c.y, suffixW, 40}, d.suffix, t.textDim);
				}
				g.textBlock(FontWeight::Regular, 12, {c.x, c.y + 50, c.w, 40}, "The name changes in the app (also for Save original). The copies on the hosts keep their original file name.", t.textDim);
				const bool ok = !trim(d.text).empty();
				const int f = footer(ui, c, "Save", ok, false);
				if (f == 1 || (submit && ok))
				{
					app.renameImage(d.targetId, d.text);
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
				const Rect c = frame(ui, d.title.c_str(), 440, 64 + lines.size() * g.lineHeight(14) + 16 + (d.optionLabel.empty() ? 0 : 42) + 72, d.openedAt, uint64_t(d.kind), closeReq);
				g.textBlock(FontWeight::Regular, 14, c, d.body, t.textDim);
				if (!d.optionLabel.empty())
				{
					ui.checkbox(ui.id("confirm-option"), {c.x, c.y + lines.size() * g.lineHeight(14) + 10, c.w, 32}, d.optionLabel, d.option);
				}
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
				const bool mobile = ui.W < 600;
#ifdef SDL_PLATFORM_ANDROID
				const bool fullScreen = true;
#else
				const bool fullScreen = mobile || ui.H > ui.W;
#endif
				const Rect c = frame(ui, "Settings", fullScreen ? ui.W - 16 : std::min(960.f, ui.W - 48), fullScreen ? ui.H - 16 : std::min(740.f, ui.H - 48), d.openedAt, uint64_t(d.kind), closeReq);
				struct Tab
				{
					const char *icon, *label, *shortLabel;
				};
				static const Tab tabs[] = {{"cloud-upload", "Hosts", "Hosts"}, {"image-plus", "Uploads", "Uploads"}, {"sun", "Appearance", "Look"}, {"download", "Storage", "Storage"}, {"share", "Backup", "Backup"}, {"info", "About", "About"}};
				constexpr int nTabs = int(std::size(tabs));
				int &tab = d.settingsTab;
				tab = std::clamp(tab, 0, nTabs - 1);

				Rect panel = c;
				if (mobile)
				{
					const float bw = c.w / nTabs;
					for (int i = 0; i < nTabs; ++i)
					{
						const Rect b{c.x + i * bw, c.y, bw, 54};
						const Ui::Hit hh = ui.interact(ui.id("set-tab", uint64_t(i)), b);
						g.fillRect(b.inset(2), i == tab ? t.accentSoft : t.hover.alpha(hh.hovered ? 1.f : 0.f), t.radius);
						g.icon(tabs[i].icon, {b.cx() - 10, b.y + 8, 20, 20}, i == tab ? t.accent : t.textDim);
						g.textIn(i == tab ? FontWeight::SemiBold : FontWeight::Regular, 10, {b.x + 2, b.y + 31, b.w - 4, 16}, tabs[i].shortLabel, i == tab ? t.accent : t.textDim, 1);
						if (hh.clicked)
						{
							tab = i;
						}
					}
					g.fillRect({c.x, c.y + 59, c.w, 1}, t.border);
					panel = {c.x, c.y + 72, c.w, std::max(0.f, c.h - 72)};
				}
				else
				{
					const float navW = 200;
					for (int i = 0; i < nTabs; ++i)
					{
						const Rect b{c.x, c.y + i * 44, navW - 20, 40};
						const Ui::Hit hh = ui.interact(ui.id("set-tab", uint64_t(i)), b);
						const float hv = ui.anim(ui.id("set-tab-hover", uint64_t(i)), hh.hovered ? 1.f : 0.f, 20.f);
						g.fillRect(b, i == tab ? t.accentSoft : t.hover.alpha(hv), t.radius);
						g.icon(tabs[i].icon, {b.x + 12, b.cy() - 9, 18, 18}, i == tab ? t.accent : t.textDim);
						g.textIn(i == tab ? FontWeight::SemiBold : FontWeight::Regular, 14, {b.x + 42, b.y, b.w - 48, b.h}, tabs[i].label, i == tab ? t.text : t.textDim.mix(t.text, hv));
						if (hh.clicked)
						{
							tab = i;
						}
					}
					g.fillRect({c.x + navW - 1, c.y, 1, c.h}, t.border);
					panel = {c.x + navW + 24, c.y, c.w - navW - 24, c.h};
				}

				static float measured[nTabs] = {};
				const Ui::Id sid = ui.id("settings-scroll", uint64_t(tab));
				const float off = ui.beginScroll(sid, {panel.x - 8, panel.y, panel.w + 16, panel.h}, std::max(panel.h, measured[tab]));
				const float x = panel.x, w = panel.w, top = panel.y - off;
				float y = top;

				auto heading = [&](const char *title, const std::string &desc)
				{
					g.text(FontWeight::SemiBold, 18, x, y, title, t.text);
					y += 30;
					if (!desc.empty())
					{
						y += g.textBlock(FontWeight::Regular, 13, {x, y, w, 400}, desc, t.textDim);
					}
					y += 16;
				};
				static std::map<std::string, float> groupH;
				std::string groupKey;
				float groupY = 0;
				int rowNo = 0;
				auto beginGroup = [&](const std::string &key, const char *label = nullptr)
				{
					if (label)
					{
						g.text(FontWeight::SemiBold, 11, x + 2, y, label, t.textDim);
						y += 22;
					}
					groupKey = key;
					groupY = y;
					rowNo = 0;
					if (const float h = groupH[key]; h > 0)
					{
						g.fillRect({x, y, w, h}, t.bg.mix(t.surface2, 0.6f), t.radius + 2);
						g.strokeRect({x, y, w, h}, t.border, t.radius + 2);
					}
				};
				auto endGroup = [&]
				{
					groupH[groupKey] = y - groupY;
					y += 24;
				};
				const float pad = 16;
				const HostHealth *rowHealth = nullptr;
				auto healthBadge = [&](const HostHealth &health, float bx, float by, float bh)
				{
					using State = HostHealth::State;
					if (health.state == State::Unknown && !health.checking)
					{
						return;
					}
					const bool first = health.state == State::Unknown;
					const Color c = first ? t.textDim : health.state == State::Live ? t.success : health.state == State::Problem ? t.warning : t.danger;
					g.fillRect({bx, by + bh / 2 - 4, 8, 8}, c, 4);
					g.textIn(FontWeight::Regular, 12, {bx + 13, by, 120, bh}, first ? "Checking…" : health.state == State::Live ? "Live · " + std::to_string(health.ms) + " ms" : health.state == State::Problem ? "Problem" : "Down", c);
				};
				auto rowText = [&](const std::string &title, const std::string &desc, float controlW) -> float
				{
					const float tw = std::max(80.f, w - 2 * pad - controlW - (controlW > 0 ? 16 : 0));
					const auto titleLines = g.wrap(FontWeight::Regular, 14, title, tw);
					const auto descLines = desc.empty() ? std::vector<std::string>{} : g.wrap(FontWeight::Regular, 12, desc, tw);
					const float textH = titleLines.size() * g.lineHeight(14) + (descLines.empty() ? 0.f : 3 + descLines.size() * g.lineHeight(12));
					const float h = std::max(58.f, textH + 26);
					if (rowNo > 0)
					{
						g.fillRect({x + pad, y, w - 2 * pad, 1}, t.border);
					}
					float ty = y + (h - textH) / 2;
					if (rowHealth)
					{
						healthBadge(*rowHealth, x + pad + g.textWidth(FontWeight::Regular, 14, title) + 12, ty, g.lineHeight(14));
					}
					ty += g.textBlock(FontWeight::Regular, 14, {x + pad, ty, tw, h}, title, t.text);
					if (!desc.empty())
					{
						g.textBlock(FontWeight::Regular, 12, {x + pad, ty + 3, tw, h}, desc, t.textDim);
					}
					return h;
				};
				auto toggleRow = [&](const char *idName, const std::string &title, const std::string &desc, bool &value) -> bool
				{
					const float h = rowText(title, desc, 44);
					const bool changed = ui.toggle(ui.id(idName), {x + w - pad - 40, y + h / 2 - 20, 44, 40}, value);
					y += h;
					++rowNo;
					return changed;
				};
				auto sliderRow = [&](const char *idName, const std::string &title, const std::string &desc, float &value, float lo, float hi, float step, const std::string &valueText) -> bool
				{
					const float controlW = mobile ? 0.f : 300.f;
					float h = rowText(title, desc, controlW);
					Rect sr{x + w - pad - controlW, y + h / 2 - 20, controlW - 76, 40};
					Rect vr{x + w - pad - 70, y + h / 2 - 20, 70, 40};
					if (mobile)
					{
						sr = {x + pad - 8, y + h - 10, w - 2 * pad - 70, 40};
						vr = {x + w - pad - 70, y + h - 10, 70, 40};
						h += 38;
					}
					const bool changed = ui.slider(ui.id(idName), sr, value, lo, hi, step);
					g.textIn(FontWeight::SemiBold, 14, vr, valueText, t.text, 2);
					y += h;
					++rowNo;
					return changed;
				};
				auto openFolder = [](const std::string &path)
				{
					std::string url = "file://";
					for (char ch : path)
					{
						url += ch == ' ' ? std::string("%20") : std::string(1, ch == '\\' ? '/' : ch);
					}
					SDL_OpenURL(url.c_str());
				};

				if (tab == 0)
				{
					heading("Hosts", "Used by every gallery. Photos are uploaded to every enabled image host, at least 2, videos to every enabled video host. The order decides where photos are loaded from first.");
					if (nowMs() - app.m_hostsCheckedAt > 60'000 || app.m_hostHealth.size() < app.m_registry->photoHostIds().size())
					{
						app.checkHosts(true);
					}
					beginGroup("host-status");
					{
						const bool checking = std::any_of(app.m_hostHealth.begin(), app.m_hostHealth.end(), [](const auto &kv) { return kv.second.checking; });
						const float h = rowText("Host status", "Checked every 5 minutes: whether uploads and stored files answer. A real upload can still be refused.", 120);
						if (ui.button(ui.id("hosts-check"), {x + w - pad - 110, y + h / 2 - 18, 110, 36}, checking ? "Checking…" : "Check now", "", ButtonStyle::Outline) && !checking)
						{
							app.checkHosts(true);
						}
						y += h;
						++rowNo;
					}
					endGroup();
					auto healthText = [&](const std::string &id, const std::string &text)
					{
						const HostHealth &health = app.m_hostHealth[id];
						return health.bad() && (!isStorageHost(id) || app.hostInUse(id)) ? health.detail : text;
					};
					beginGroup("hosts", "IMAGE HOSTS");
					for (size_t i = 0; i < s.hostOrder.size(); ++i)
					{
						const std::string id = s.hostOrder[i];
						const auto *p = app.m_registry->get(id);
						bool on = std::find(s.enabledHosts.begin(), s.enabledHosts.end(), id) != s.enabledHosts.end();
						const Ui::Id hid = ui.id("set-host", std::hash<std::string>{}(id));
						char mb[32];
						std::snprintf(mb, sizeof mb, "%.0f MB", p ? p->maxFileSize() / 1e6 : 0.0);
						const std::string meta = mobile ? std::string(p && p->supportsGalleries() ? "Gallery link" : "Images only") + "  ·  " + mb
							: std::string(p && p->supportsGalleries() ? "Gallery with a link" : "Images only, no gallery link") + "  ·  up to " + mb;
						const float h = 64;
						if (rowNo > 0)
						{
							g.fillRect({x + pad, y, w - 2 * pad, 1}, t.border);
						}
						const Rect badge{x + pad, y + h / 2 - 14, 28, 28};
						g.fillRect(badge, on ? t.accentSoft : t.surface2, 14);
						g.textIn(FontWeight::SemiBold, 13, badge, std::to_string(i + 1), on ? t.accent : t.textDim, 1);
						const float tx = badge.right() + 14, tw = w - (tx - x) - pad - 140;
						g.textIn(FontWeight::SemiBold, 14, {tx, y + 13, tw, 20}, app.hostName(id), on ? t.text : t.textDim, 0, true);
						g.textIn(FontWeight::Regular, 12, {tx, y + 34, tw, 18}, mobile && app.m_hostHealth[id].bad() ? app.m_hostHealth[id].state == HostHealth::State::Down ? "Does not answer" : "Works only partly" : healthText(id, meta), t.textDim, 0, true);
						healthBadge(app.m_hostHealth[id], tx + g.textWidth(FontWeight::SemiBold, 14, app.hostName(id)) + 12, y + 13, 20);
						if (ui.toggle(hid, {x + w - pad - 40, y + h / 2 - 20, 44, 40}, on))
						{
							app.setImageHostEnabled(id, on);
						}
						if (i > 0 && ui.iconButton(hid ^ 1, {x + w - pad - 128, y + h / 2 - 17, 34, 34}, "arrow-up", "Load from it earlier"))
						{
							s.moveHost(id, -1);
						}
						if (i + 1 < s.hostOrder.size() && ui.iconButton(hid ^ 2, {x + w - pad - 90, y + h / 2 - 17, 34, 34}, "arrow-down", "Load from it later"))
						{
							s.moveHost(id, 1);
						}
						y += h;
						++rowNo;
					}
					auto storageText = [&](const std::string &id, bool on, const char *text)
					{
						return on && !s.storageReady(id) ? std::string("Counts as off until the access data below is saved.") : std::string(text);
					};
					for (const std::string id : {kB2HostId, kBunnyHostId})
					{
						bool on = s.storageWanted(id, false);
						rowHealth = app.hostInUse(id) ? &app.m_hostHealth[id] : nullptr;
						if (toggleRow(("set-storage-" + id).c_str(), app.hostName(id), healthText(id, storageText(id, on, "Your own paid storage: an extra copy on top of the 2 image hosts.")), on))
						{
							app.setStoragePhotos(id, on);
						}
					}
					endGroup();
					beginGroup("video-hosts", "VIDEO HOSTS");
					for (const std::string &id : s.videoHostOrder)
					{
						bool on = std::find(s.enabledVideoHosts.begin(), s.enabledVideoHosts.end(), id) != s.enabledVideoHosts.end();
						const bool catbox = id == kVideoHostId;
						const bool locked = catbox && on && s.activeVideoHosts().size() <= 1;
						const std::string desc = !catbox ? storageText(id, on, "Your own paid storage. Every video is one whole file.")
							: std::string("Free and without an account, never encrypted. Anonymous files are deleted after 2 years without access.") + (locked ? " Stays on: at least one video host is needed." : "");
						rowHealth = catbox || app.hostInUse(id) ? &app.m_hostHealth[id] : nullptr;
						if (toggleRow(("set-vhost-" + id).c_str(), app.hostName(id), healthText(id, desc), on))
						{
							app.setVideoHostEnabled(id, on);
						}
					}
					rowHealth = nullptr;
					endGroup();

					struct Field
					{
						const char *label, *hint;
						std::string *value;
						bool secret = false;
						std::string text;
					};
					static std::map<std::string, std::vector<Field>> forms;
					static double openedAt = -1;
					if (openedAt != d.openedAt)
					{
						openedAt = d.openedAt;
						forms[kB2HostId] = {{"Key ID", "keyID", &s.b2KeyId}, {"Application key", "applicationKey", &s.b2Key, true}};
						forms[kBunnyHostId] = {{"Username (name of the storage)", "my-storage", &s.bunnyZone}, {"Hostname", "storage.bunnycdn.com", &s.bunnyHost}, {"Password", "password, not the read-only one", &s.bunnyKey, true}};
						for (auto &[id, fields] : forms)
						{
							for (Field &f : fields)
							{
								f.text = f.secret ? std::string() : *f.value;
							}
						}
					}
					bool anyStorage = false;
					for (const std::string id : {kB2HostId, kBunnyHostId})
					{
						if (!s.storageWanted(id, false) && !s.storageWanted(id, true))
						{
							continue;
						}
						anyStorage = true;
						beginGroup(id, id == kB2HostId ? "BACKBLAZE B2 ACCESS" : "BUNNY STORAGE ACCESS");
						y += 14;
						const float fieldW = w - 2 * pad;
						bool changed = false, complete = true;
						int index = 0;
						for (Field &f : forms[id])
						{
							g.text(FontWeight::Regular, 12, x + pad, y, f.label, t.textDim);
							y += 20;
							const bool saved = f.secret && !f.value->empty();
							ui.textField(ui.id(("storage-" + id).c_str(), uint64_t(index++)), {x + pad, y, fieldW, 40}, f.text, saved ? "saved – paste a new one to replace it" : f.hint);
							y += 50;
							const std::string typed = trim(f.text);
							changed = changed || (f.secret ? !typed.empty() : typed != *f.value);
							complete = complete && (!typed.empty() || saved);
						}
						if (ui.button(ui.id(("storage-save-" + id).c_str()), {x + pad, y, 160, 38}, changed ? "Save and test" : "Test", "check", complete ? ButtonStyle::Primary : ButtonStyle::Outline) && complete)
						{
							for (Field &f : forms[id])
							{
								if (const std::string typed = trim(f.text); !typed.empty())
								{
									*f.value = typed;
								}
								f.text = f.secret ? std::string() : *f.value;
							}
							ui.blur();
							app.testStorage(id);
						}
						if (s.storageReady(id) && ui.button(ui.id(("storage-forget-" + id).c_str()), {x + pad + 170, y, 130, 38}, "Remove access", "", ButtonStyle::Ghost))
						{
							for (Field &f : forms[id])
							{
								if (f.value != &s.bunnyHost)
								{
									f.value->clear();
									f.text.clear();
								}
							}
							app.testStorage(id);
						}
						y += 50;
						if (const auto &status = app.m_storageStatus[id]; !status.text.empty())
						{
							y += g.textBlock(FontWeight::Regular, 13, {x + pad, y, fieldW, 300}, status.text, status.ok ? t.success : status.failed ? t.danger : t.textDim) + 10;
						}
						y += g.textBlock(FontWeight::Regular, 12, {x + pad, y, fieldW, 200}, id == kB2HostId
							? "On the Backblaze web create a private bucket and an application key for that one bucket with Read and Write access. Set spending limits under Caps & Alerts there. Exports carry it only with passwords included."
							: "On the Bunny web open the storage and its access information. Do not connect a pull zone, it would make the files public. Exports carry it only with passwords included.", t.textDim) + 14;
						endGroup();
					}
					if (anyStorage)
					{
						beginGroup("storage-encrypt");
						bool encrypt = s.encryptPhotos;
						if (toggleRow("storage-encrypt", "Encrypt", encrypt ? "On: your storage holds only unreadable files. The keys are in the library and its exports, without them the files cannot be opened." : "OFF: the storage company can see your photos and videos. The same switch is in Uploads, it covers every host but Catbox.", encrypt))
						{
							app.setEncryption(encrypt);
						}
						endGroup();
					}
				}
				else if (tab == 1)
				{
					heading("Uploads", "How new photos and videos are prepared and sent to the hosts.");
					beginGroup("uploads");
					if (toggleRow("set-strip", "Remove EXIF and GPS location", "Recommended: photos on the hosts are public. JPEG photos stay lossless.", s.stripMetadata))
					{
						s.save();
					}
					if (toggleRow("set-adult", "Adult content", "Marks new uploads as adult / NSFW on the hosts that ask for it.", s.adultContent))
					{
						s.save();
						app.m_registry->setRating(s.adultContent ? ContentRating::Adult : ContentRating::Family);
					}
					bool paused = app.m_queue->paused();
					if (toggleRow("set-paused", "Pause uploads", "Running uploads finish, new ones wait. Also in the status bar.", paused))
					{
						app.setUploadsPaused(paused);
					}
					endGroup();

					beginGroup("encrypt", "ENCRYPTION");
					if (toggleRow("set-encrypt", "Encrypt new uploads", "Image hosts get a picture of noise, your own storage unreadable files, also of videos. Only this library can open them: without the database or an export they are lost. Shared links show only noise. Catbox is never encrypted, copies uploaded earlier stay as they are.", s.encryptPhotos))
					{
						app.setEncryption(s.encryptPhotos);
					}
					endGroup();

					beginGroup("unique", "UNIQUE FILE FOR EVERY UPLOAD");
					if (toggleRow("set-unique-photos", "Photos", "Adds an invisible marker to each photo before it is sent. Helps when a host refuses one particular file.", s.uniquePhotoUploads))
					{
						s.save();
						app.applyUploadPacing();
					}
					if (toggleRow("set-unique-videos", "Videos", "Adds a few bytes after each video part. Streaming and restoring cut them off again.", s.uniqueVideoUploads))
					{
						s.save();
						app.applyUploadPacing();
					}
					endGroup();

					beginGroup("upload-speed", "SPEED");
					static const int kSpeeds[] = {256, 512, 1024, 2048, 5120, 10240, 0};
					constexpr int nSpeeds = int(std::size(kSpeeds));
					int speedIndex = nSpeeds - 1;
					for (int i = 0; i < nSpeeds; ++i)
					{
						if (kSpeeds[i] == s.uploadSpeedKBs)
						{
							speedIndex = i;
						}
					}
					auto speedText = [](int kbs) -> std::string
					{
						if (kbs <= 0)
						{
							return "Unlimited";
						}
						return kbs >= 1024 ? std::to_string(kbs / 1024) + " MB/s" : std::to_string(kbs) + " KB/s";
					};
					float speed = float(speedIndex);
					bool pacingChanged = false;
					if (sliderRow("set-up-speed", "Upload speed", "All running uploads together. Lower it to keep the connection usable while a big batch uploads.",
						speed, 0, float(nSpeeds - 1), 1, speedText(kSpeeds[std::clamp(int(std::lround(speed)), 0, nSpeeds - 1)])))
					{
						s.uploadSpeedKBs = kSpeeds[std::clamp(int(std::lround(speed)), 0, nSpeeds - 1)];
						pacingChanged = true;
					}
					float perHost = float(s.uploadsPerHost);
					if (sliderRow("set-up-parallel", "Uploads at once per host", "1 is gentler on the hosts. Catbox always takes one at a time.", perHost, 1, 2, 1, std::to_string(int(std::lround(perHost)))))
					{
						s.uploadsPerHost = std::clamp(int(std::lround(perHost)), 1, 2);
						pacingChanged = true;
					}
					float pause = float(s.uploadPauseSec);
					if (sliderRow("set-up-pause", "Pause between uploads", "Wait on each host before the next file. Helps against rate limits with many files.", pause, 0, 30, 1, std::to_string(int(std::lround(pause))) + " s"))
					{
						s.uploadPauseSec = std::clamp(int(std::lround(pause)), 0, 30);
						pacingChanged = true;
					}
					if (pacingChanged)
					{
						app.applyUploadPacing();
					}
					if (ui.in.released[0] && (ui.activeId() == ui.id("set-up-speed") || ui.activeId() == ui.id("set-up-parallel") || ui.activeId() == ui.id("set-up-pause")))
					{
						s.save();
					}
					endGroup();
				}
				else if (tab == 2)
				{
					heading("Appearance", "");
					beginGroup("appearance");
					bool dark = s.darkTheme;
					if (toggleRow("set-dark", "Dark theme", "", dark))
					{
						app.setTheme(dark);
					}
					if (toggleRow("set-dock", "Image dock", "A strip of thumbnails at the bottom of the viewer.", s.imageDock))
					{
						s.save();
					}
					float fs = float(s.textScale);
					if (sliderRow("set-text", "Text size", "Scales all text in the app.", fs, 90, 130, 5, std::to_string(int(fs)) + " %"))
					{
						s.textScale = int(fs);
					}
					if (ui.in.released[0] && ui.activeId() == ui.id("set-text"))
					{
						s.save();
					}
					float ts = float(s.thumbSize);
					if (sliderRow("set-thumbs", "Thumbnail size", "In the grid. Ctrl + mouse wheel changes it too.", ts, 120, 360, 10, std::to_string(int(ts)) + " px"))
					{
						s.thumbSize = int(ts);
					}
					if (ui.in.released[0] && ui.activeId() == ui.id("set-thumbs"))
					{
						s.save();
					}
					endGroup();
				}
				else if (tab == 3)
				{
					heading("Storage", "Downloaded photos and videos are kept in a local cache so they open without the hosts.");
					static auto usageValue = std::make_shared<std::atomic<int64_t>>(-1);
					static auto videoValue = std::make_shared<std::atomic<int64_t>>(0);
					static auto usageBusy = std::make_shared<std::atomic<bool>>(false);
					static double usageAt = -10;
					if (SDL_GetTicks() / 1000.0 - usageAt > 3 && !usageBusy->exchange(true))
					{
						usageAt = SDL_GetTicks() / 1000.0;
						ImageLoader *loader = app.m_loader.get();
						app.m_preparePool->submit([loader, videos = app.cacheSets().videos, value = usageValue, videoBytes = videoValue, busy = usageBusy]
						{
							*videoBytes = loader->usageOf(videos);
							*value = loader->usage();
							*busy = false;
						});
					}
					const int64_t usage = std::max<int64_t>(0, usageValue->load());
					const int64_t videoUsage = std::min(usage, videoValue->load());
					const int64_t limit = int64_t(s.cacheLimitMb) * 1024 * 1024;

					static const int steps[] = {100, 250, 500, 750, 1024, 1536, 2048, 3072, 4096, 5120, 6144, 8192, 10240, 16384, 20480, 30720, 51200, 76800, 102400, 153600, 204800};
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
					const int shownMb = steps[std::clamp(int(std::lround(fv)), 0, nSteps - 1)];
					char lim[32];
					if (shownMb < 1024)
					{
						std::snprintf(lim, sizeof lim, "%d MB", shownMb);
					}
					else
					{
						std::snprintf(lim, sizeof lim, shownMb < 10240 ? "%.1f GB" : "%.0f GB", shownMb / 1024.0);
					}
					beginGroup("usage", "CACHE");
					{
						const float h = 92;
						g.textIn(FontWeight::Regular, 14, {x + pad, y + 12, w - 2 * pad - 180, 22}, "Used space", t.text);
						g.textIn(FontWeight::SemiBold, 14, {x + w - pad - 180, y + 12, 180, 22}, formatSize(usage) + " of " + std::string(lim), t.text, 2);
						const Rect bar{x + pad, y + 44, w - 2 * pad, 8};
						g.fillRect(bar, t.surface2, 4);
						const float total = float(std::max<int64_t>(limit, usage));
						const float pw = total > 0 ? bar.w * float(usage - videoUsage) / total : 0.f;
						const float vw = total > 0 ? bar.w * float(videoUsage) / total : 0.f;
						g.fillRect({bar.x, bar.y, std::max(0.f, pw + vw), bar.h}, t.success, 4);
						g.fillRect({bar.x, bar.y, std::max(0.f, pw), bar.h}, t.accent, 4);
						float lx = bar.x;
						auto legend = [&](Color col, const std::string &text)
						{
							g.fillRect({lx, y + 66, 10, 10}, col, 5);
							g.textIn(FontWeight::Regular, 12, {lx + 16, y + 61, 220, 20}, text, t.textDim);
							lx += 16 + g.textWidth(FontWeight::Regular, 12, text) + 22;
						};
						legend(t.accent, "Photos " + formatSize(usage - videoUsage));
						legend(t.success, "Videos " + formatSize(videoUsage));
						y += h;
						++rowNo;
					}
					if (sliderRow("set-cache", "Cache limit", "Above it the files used least recently are removed.", fv, 0, float(nSteps - 1), 1, lim))
					{
						s.cacheLimitMb = steps[std::clamp(int(fv), 0, nSteps - 1)];
						app.m_loader->setLimit(int64_t(s.cacheLimitMb) * 1024 * 1024);
					}
					if (ui.in.released[0] && ui.activeId() == ui.id("set-cache"))
					{
						s.save();
					}
					bool keepVideos = s.videoCache;
					if (toggleRow("set-video-cache", "Keep videos in the cache", "Off: videos always stream from their host and are never stored here. Turning it off removes the videos from the cache.", keepVideos))
					{
						app.setVideoCache(keepVideos);
					}
					{
						const float bw = mobile ? w - 2 * pad : 170.f;
						float h = rowText("Clear the cache", "Everything, photos only or videos only. Originals that no host stores unchanged are always kept.", mobile ? 0.f : bw);
						Rect br{x + w - pad - bw, y + h / 2 - 19, bw, 38};
						if (mobile)
						{
							br = {x + pad, y + h - 6, bw, 38};
							h += 44;
						}
						if (ui.button(ui.id("set-clear"), br, "Clear cache…", "trash", ButtonStyle::Ghost))
						{
							std::vector<MenuItem> items;
							items.push_back({"Clear everything", "trash", [&app] { app.clearCache(App::CacheKind::All); usageAt = -10; }});
							items.push_back({"Clear photos only", "image", [&app] { app.clearCache(App::CacheKind::Photos); usageAt = -10; }});
							items.push_back({"Clear videos only", "play", [&app] { app.clearCache(App::CacheKind::Videos); usageAt = -10; }});
							ui.openMenu(std::max(x, br.right() - 260), br.bottom() + 4, std::move(items), 260);
						}
						y += h;
						++rowNo;
					}
					endGroup();
				}
				else if (tab == 4)
				{
					heading("Backup & transfer", "Export every gallery and the app settings into one small .cgallery file – links only, no image files – and import it on another device. Importing merges: nothing is duplicated, newer changes win. The settings are used only after you confirm it.");
					beginGroup("backup");
					toggleRow("set-secrets", "Include passwords, edit and delete links", "Also the access data of your own storage. Keep such a file private: anyone who has it can read and delete everything there and your images on the hosts.", d.exportSecrets);
					{
						const float bw = mobile ? (w - 2 * pad - 8) / 2 : 160.f;
						float h = rowText("Library file", "", mobile ? 0.f : 2 * bw + 8);
						Rect er{x + w - pad - 2 * bw - 8, y + h / 2 - 20, bw, 40};
						if (mobile)
						{
							er = {x + pad, y + h - 6, bw, 40};
							h += 46;
						}
						const Rect ir{er.right() + 8, er.y, bw, er.h};
						if (ui.button(ui.id("set-export"), er, "Export…", "download", ButtonStyle::Primary))
						{
							app.chooseExport(d.exportSecrets);
						}
						if (ui.button(ui.id("set-import"), ir, "Import…", "cloud-upload", ButtonStyle::Ghost))
						{
							app.chooseImport();
						}
						y += h;
						++rowNo;
					}
					endGroup();
				}
				else
				{
					heading("About", std::string(kAppName) + " " + kAppVersion + " – photos on free image hosts, videos on Catbox, optionally both on your own storage. MIT license.");
					beginGroup("folders", "FOLDERS");
					auto folderRow = [&](const char *idName, const std::string &title, const std::string &path)
					{
						const float bw = 90;
						const float h = rowText(title, path, bw);
						if (ui.button(ui.id(idName), {x + w - pad - bw, y + h / 2 - 17, bw, 34}, "Open", "external", ButtonStyle::Ghost))
						{
							openFolder(path);
						}
						y += h;
						++rowNo;
					};
					folderRow("set-open-data", "Library and settings", app.m_dataDir);
					folderRow("set-open-cache", "Cache", app.m_cacheDir);
					folderRow("set-open-logs", "Logs", parentDir(log::failedLogPath()));
					endGroup();
					beginGroup("author", "AUTHOR");
					{
						const float bw = 110;
						const float h = rowText("Lukáš Bečvář", "becvar.xyz", bw);
						if (ui.button(ui.id("set-web"), {x + w - pad - bw, y + h / 2 - 17, bw, 34}, "Website", "external", ButtonStyle::Ghost))
						{
							app.openUrl("https://becvar.xyz");
						}
						y += h;
						++rowNo;
					}
					endGroup();
				}
				measured[tab] = y - top + 8;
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
