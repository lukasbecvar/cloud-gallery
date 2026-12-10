#include "ui/Ui.h"
#include "core/Util.h"
#include <algorithm>
#include <cmath>

namespace cg
{
    Theme Theme::make(bool dark)
    {
        Theme t;
        t.dark = dark;
        if (dark)
        {
            t.bg = Color::rgb(0x0d0f13);
            t.sidebar = Color::rgb(0x13161c);
            t.surface = Color::rgb(0x1a1e26);
            t.surface2 = Color::rgb(0x232833);
            t.hover = Color::rgb(0xffffff, 0x12);
            t.border = Color::rgb(0x2a303c);
            t.text = Color::rgb(0xe9ebf1);
            t.textDim = Color::rgb(0xa9b0bf); // secondary text: still readable at small sizes on every surface
            t.accentSoft = Color::rgb(0x8b5cf6, 0x33);
            t.scrim = Color::rgb(0x000000, 0xc8);
        }
        else
        {
            t.bg = Color::rgb(0xf4f5f8);
            t.sidebar = Color::rgb(0xffffff);
            t.surface = Color::rgb(0xffffff);
            t.surface2 = Color::rgb(0xeceef3);
            t.hover = Color::rgb(0x000000, 0x0d);
            t.border = Color::rgb(0xe1e4ea);
            t.text = Color::rgb(0x161920);
            t.textDim = Color::rgb(0x4e5768);
            t.accentSoft = Color::rgb(0x8b5cf6, 0x22);
            t.scrim = Color::rgb(0x000000, 0xa0);
        }
        t.accent = Color::rgb(0x8b5cf6);
        t.accentHover = Color::rgb(0x7c4dee);
        t.danger = Color::rgb(0xef4444);
        t.success = Color::rgb(0x22c55e);
        t.warning = Color::rgb(0xf59e0b);
        return t;
    }

    void Ui::begin(const Input &input, float w, float h, float dtSeconds)
    {
        in = input;
        W = w;
        H = h;
        m_scrollbars.clear();
        dt = std::min(dtSeconds, 0.1f);
        time += dt;
        m_redraw = false;
        m_cursor = SDL_SYSTEM_CURSOR_DEFAULT;
        m_layer = 0;
        m_modalLayer = 0;
        m_consumed = false;
        m_pointerBlocked = false;
        m_idStack.clear();
        m_tipPending.clear();
        m_menuOpenAtFrameStart = m_menuOpen;
        if (m_focusRequest)
        {
            m_focus = m_focusRequest;
            m_focusRequest = 0;
            m_caret = m_anchor = std::string::npos; // resolved by textField
        }
        if (in.pressed[0] || in.pressed[1] || in.pressed[2])
        {
            m_pressX = in.mx;
            m_pressY = in.my;
            m_pressTime = time;
            m_longFired = false;
            m_dragStarted = false;
        }
        if (m_active && !in.down[0] && !in.down[1] && !in.down[2] && !in.released[0] && !in.released[1] && !in.released[2])
        {
            m_active = 0;
        }
        if (m_active && in.down[0] && !m_longFired && time - m_pressTime > 0.4)
        {
            redraw(); // long-press timer needs a frame
        }
    }

    void Ui::end()
    {
        // menu & tooltip float above everything
        if (m_menuOpen)
        {
            drawMenu();
        }
        drawTooltip();
        if (in.released[0] || in.released[1] || in.released[2])
        {
            m_active = 0;
            m_touchScroll = 0;
        }
    }

    Ui::Id Ui::id(std::string_view s) const
    {
        uint64_t h = m_idStack.empty() ? 1469598103934665603ull : m_idStack.back();
        for (unsigned char c : s)
        {
            h ^= c;
            h *= 1099511628211ull;
        }
        return h ? h : 1;
    }

    Ui::Id Ui::id(std::string_view s, uint64_t n) const
    {
        uint64_t h = id(s);
        for (int i = 0; i < 8; ++i)
        {
            h ^= (n >> (i * 8)) & 0xff;
            h *= 1099511628211ull;
        }
        return h ? h : 1;
    }

    void Ui::pushId(std::string_view s)
    {
        m_idStack.push_back(id(s));
    }

    void Ui::popId()
    {
        if (!m_idStack.empty())
        {
            m_idStack.pop_back();
        }
    }

    bool Ui::hovering(const Rect &r) const
    {
        if (!inputOk() || m_pointerBlocked)
        {
            return false;
        }
        const Rect clip = g.clip();
        return r.contains(in.mx, in.my) && clip.contains(in.mx, in.my);
    }

    Ui::Hit Ui::interact(Id id, const Rect &r, bool allowLongPress)
    {
        Hit h;
        h.hovered = hovering(r) && !m_consumed && (m_active == 0 || m_active == id);
        if (h.hovered)
        {
            if (m_hot != id)
            {
                m_hot = id;
                m_hotSince = time;
            }
            m_lastHot = id;
        }
        if (h.hovered && !m_touchScroll && (in.pressed[0] || in.pressed[1] || in.pressed[2]) && m_active == 0)
        {
            m_active = id;
            if (in.pressed[0] && in.clicks >= 2)
            {
                h.doubleClicked = true;
            }
        }
        if (m_active == id)
        {
            h.held = in.down[0] || in.down[1] || in.down[2];
            h.dx = in.mx - m_pressX;
            h.dy = in.my - m_pressY;
            const bool movedFar = std::hypot(h.dx, h.dy) > (in.touch ? 12.f : 6.f);
            if (allowLongPress && in.down[0] && !m_longFired && !movedFar && time - m_pressTime > 0.4)
            {
                m_longFired = true;
                h.longPressed = true;
                redraw();
            }
            if (in.down[0] && movedFar && !m_dragStarted && (!in.touch || m_longFired))
            {
                m_dragStarted = true;
                h.dragStarted = true;
            }
            if (in.released[0] && hovering(r) && !m_longFired && !m_dragStarted)
            {
                h.clicked = true;
            }
            if (in.released[2] && hovering(r))
            {
                h.rightClicked = true;
            }
            // touch: a long press without moving acts like a right click
            if (in.released[0] && in.touch && m_longFired && !m_dragStarted && hovering(r))
            {
                h.rightClicked = true;
            }
            if (h.held)
            {
                m_consumed = true;
            }
        }
        return h;
    }

    float Ui::anim(Id id, float target, float speed, float initial)
    {
        auto it = m_anims.find(id);
        if (it == m_anims.end())
        {
            it = m_anims.emplace(id, initial > -1e8f ? initial : target).first;
        }
        float &v = it->second;
        const float k = 1.f - std::exp(-speed * dt);
        v += (target - v) * k;
        if (std::abs(target - v) > 0.002f * std::max(1.f, std::abs(target)))
        {
            redraw();
        }
        else
        {
            v = target;
        }
        return v;
    }

    void Ui::label(const Rect &r, std::string_view s, Color c, float size, FontWeight w, int align)
    {
        g.textIn(w, size, r, s, c, align);
    }

    bool Ui::button(Id id, const Rect &r, std::string_view label, std::string_view icon, ButtonStyle style)
    {
        const Hit h = interact(id, r);
        if (h.hovered)
        {
            setCursor(SDL_SYSTEM_CURSOR_POINTER);
        }
        const float hv = anim(id, h.hovered ? 1.f : 0.f, 20.f);
        Color bg{0, 0, 0, 0}, fg = t.text;
        switch (style)
        {
            case ButtonStyle::Primary:
                bg = t.accent.mix(t.accentHover, hv);
                fg = Color::rgb(0xffffff);
                break;
            case ButtonStyle::Danger:
                bg = t.danger.mix(Color::rgb(0xdc2626), hv);
                fg = Color::rgb(0xffffff);
                break;
            case ButtonStyle::Flat: bg = t.hover.alpha(hv); break;
            case ButtonStyle::Ghost:
                bg = t.hover.alpha(hv);
                fg = t.textDim.mix(t.text, hv);
                break;
            case ButtonStyle::Outline:
                bg = t.hover.alpha(hv);
                g.strokeRect(r, t.border, t.radius);
                break;
        }
        if (h.held)
        {
            bg = bg.a ? bg.mix(Color::rgb(0x000000, bg.a), 0.15f) : t.hover;
        }
        g.fillRect(r, bg, t.radius);
        if (style == ButtonStyle::Outline)
        {
            g.strokeRect(r, t.border, t.radius);
        }
        const float iconSize = 18;
        const float tw = label.empty() ? 0 : g.textWidth(FontWeight::SemiBold, 14, label);
        const float total = tw + (icon.empty() ? 0 : iconSize + (label.empty() ? 0 : 8));
        float x = r.x + (r.w - total) / 2;
        if (!icon.empty())
        {
            g.icon(icon, {x, r.cy() - iconSize / 2, iconSize, iconSize}, fg);
            x += iconSize + 8;
        }
        if (!label.empty())
        {
            g.textIn(FontWeight::SemiBold, 14, {x, r.y, r.right() - x, r.h}, label, fg);
        }
        return h.clicked;
    }

    bool Ui::iconButton(Id id, const Rect &r, std::string_view icon, std::string_view tip, Color color, Color hoverBg)
    {
        const Hit h = interact(id, r);
        if (h.hovered)
        {
            setCursor(SDL_SYSTEM_CURSOR_POINTER);
            if (!tip.empty())
            {
                tooltip(tip);
            }
        }
        const float hv = anim(id, h.hovered ? 1.f : 0.f, 20.f);
        const Color bg = hoverBg.a ? hoverBg : t.hover;
        g.fillRect(r, bg.alpha(hv * (h.held ? 1.6f : 1.f)), t.radius);
        const float s = std::min(20.f, std::min(r.w, r.h) - 12);
        g.icon(icon, {r.cx() - s / 2, r.cy() - s / 2, s, s}, color.a ? color : t.text);
        return h.clicked;
    }

    bool Ui::checkbox(Id id, const Rect &r, std::string_view label, bool &value)
    {
        const Hit h = interact(id, r);
        if (h.hovered)
        {
            setCursor(SDL_SYSTEM_CURSOR_POINTER);
        }
        const Rect box{r.x, r.cy() - 9, 18, 18};
        const float on = anim(id, value ? 1.f : 0.f, 24.f);
        g.fillRect(box, t.accent.alpha(on), 4);
        if (on < 1)
        {
            g.strokeRect(box, t.textDim.alpha(1 - on), 4, 1.5f);
        }
        if (on > 0.01f)
        {
            g.icon("check", box.inset(2), Color::rgb(0xffffff).alpha(on));
        }
        g.textIn(FontWeight::Regular, 14, {r.x + 28, r.y, r.w - 28, r.h}, label, t.text);
        if (h.clicked)
        {
            value = !value;
        }
        return h.clicked;
    }

    bool Ui::toggle(Id id, const Rect &r, bool &value)
    {
        const Hit h = interact(id, r);
        if (h.hovered)
        {
            setCursor(SDL_SYSTEM_CURSOR_POINTER);
        }
        const Rect track{r.x, r.cy() - 11, 40, 22};
        const float on = anim(id, value ? 1.f : 0.f, 18.f);
        g.fillRect(track, t.surface2.mix(t.accent, on), 11);
        if (on < 0.5f)
        {
            g.strokeRect(track, t.border, 11);
        }
        const float kx = track.x + 3 + on * 18;
        g.fillRect({kx, track.y + 3, 16, 16}, Color::rgb(0xffffff), 8);
        if (h.clicked)
        {
            value = !value;
        }
        return h.clicked;
    }

    bool Ui::slider(Id id, const Rect &r, float &value, float lo, float hi, float step)
    {
        const Hit h = interact(id, r);
        if (h.hovered)
        {
            setCursor(SDL_SYSTEM_CURSOR_POINTER);
        }
        bool changed = false;
        if (h.held && in.down[0])
        {
            float v = lo + std::clamp((in.mx - r.x - 8) / (r.w - 16), 0.f, 1.f) * (hi - lo);
            if (step > 0)
            {
                v = lo + std::round((v - lo) / step) * step;
            }
            if (v != value)
            {
                value = v;
                changed = true;
            }
        }
        const float f = hi > lo ? (value - lo) / (hi - lo) : 0;
        const Rect track{r.x + 8, r.cy() - 2, r.w - 16, 4};
        g.fillRect(track, t.surface2, 2);
        g.fillRect({track.x, track.y, track.w * f, 4}, t.accent, 2);
        const float kx = track.x + track.w * f;
        const float ks = anim(id, h.hovered || h.held ? 16.f : 13.f, 20.f);
        g.fillRect({kx - ks / 2, r.cy() - ks / 2, ks, ks}, t.accent, ks / 2);
        return changed;
    }

    void Ui::progressBar(const Rect &r, float v, Color c)
    {
        g.fillRect(r, t.surface2, r.h / 2);
        g.fillRect({r.x, r.y, r.w * std::clamp(v, 0.f, 1.f), r.h}, c, r.h / 2);
    }

    void Ui::tooltip(std::string_view text)
    {
        m_tipPending = std::string(text);
        m_tipAnchor = {in.mx, in.my, 0, 0};
    }

    void Ui::drawTooltip()
    {
        if (m_tipPending.empty() || m_menuOpen || in.down[0])
        {
            m_tip.clear();
            return;
        }
        if (time - m_hotSince < 0.55)
        {
            redraw();
            return;
        }
        const float tw = g.textWidth(FontWeight::Regular, 13, m_tipPending);
        Rect r{m_tipAnchor.x + 12, m_tipAnchor.y + 20, tw + 16, 26};
        if (r.right() > W - 4)
        {
            r.x = W - 4 - r.w;
        }
        if (r.bottom() > H - 4)
        {
            r.y = m_tipAnchor.y - 32;
        }
        g.shadow(r, 6, 8, Color::rgb(0x000000, 0x50));
        g.fillRect(r, t.dark ? Color::rgb(0x2a3040) : Color::rgb(0x1e2230), 5);
        g.textIn(FontWeight::Regular, 13, r.inset(8, 0), m_tipPending, Color::rgb(0xffffff));
    }

    size_t Ui::caretFromX(const std::string &s, float size, float x0, float mx)
    {
        size_t best = 0;
        float bestD = 1e9f;
        for (size_t i = 0;; i = utf8NextBoundary(s, i))
        {
            const float x = x0 + g.textWidth(FontWeight::Regular, size, std::string_view(s).substr(0, i));
            const float d = std::abs(x - mx);
            if (d < bestD)
            {
                bestD = d;
                best = i;
            }
            if (i >= s.size())
            {
                break;
            }
        }
        return best;
    }

    void Ui::blur()
    {
        if (m_focus)
        {
            m_focus = 0;
            redraw();
        }
    }

    bool Ui::textField(Id id, const Rect &r, std::string &text, std::string_view placeholder, std::string_view icon)
    {
        const Hit h = interact(id, r);
        if (h.hovered)
        {
            setCursor(SDL_SYSTEM_CURSOR_TEXT);
        }
        const float size = 14;
        const float padL = icon.empty() ? 10.f : 34.f;
        const Rect inner{r.x + padL, r.y, r.w - padL - 10, r.h};
        if (in.pressed[0] && inputOk())
        {
            if (h.hovered)
            {
                m_focus = id;
                m_caret = m_anchor = caretFromX(text, size, inner.x - m_textScroll, in.mx);
                m_caretBlink = time;
            }
            else if (m_focus == id && !r.contains(in.mx, in.my))
            {
                m_focus = 0;
            }
        }
        const bool foc = m_focus == id;
        if (foc && (m_caret == std::string::npos || m_caret > text.size()))
        {
            m_caret = text.size();
            m_anchor = 0; // focus request: select all
        }
        if (foc && h.held && in.down[0] && !in.pressed[0])
        {
            m_caret = caretFromX(text, size, inner.x - m_textScroll, in.mx);
        }

        bool submitted = false;
        if (foc && inputOk())
        {
            auto selLo = [&]
            {
                return std::min(m_caret, m_anchor);
            };
            auto selHi = [&]
            {
                return std::max(m_caret, m_anchor);
            };
            auto eraseSel = [&]
            {
                if (m_caret != m_anchor)
                {
                    text.erase(selLo(), selHi() - selLo());
                    m_caret = m_anchor = selLo();
                    return true;
                }
                return false;
            };
            if (!in.text.empty())
            {
                eraseSel();
                text.insert(m_caret, in.text);
                m_caret = m_anchor = m_caret + in.text.size();
                m_caretBlink = time;
            }
            for (SDL_Keycode k : in.keys)
            {
                const bool sh = in.shift();
                m_caretBlink = time;
                if (k == SDLK_BACKSPACE)
                {
                    if (!eraseSel() && m_caret > 0)
                    {
                        const size_t p = utf8PrevBoundary(text, m_caret);
                        text.erase(p, m_caret - p);
                        m_caret = m_anchor = p;
                    }
                }
                else if (k == SDLK_DELETE)
                {
                    if (!eraseSel() && m_caret < text.size())
                    {
                        text.erase(m_caret, utf8NextBoundary(text, m_caret) - m_caret);
                    }
                }
                else if (k == SDLK_LEFT)
                {
                    m_caret = (!sh && m_caret != m_anchor) ? selLo() : utf8PrevBoundary(text, m_caret);
                    if (!sh)
                    {
                        m_anchor = m_caret;
                    }
                }
                else if (k == SDLK_RIGHT)
                {
                    m_caret = (!sh && m_caret != m_anchor) ? selHi() : utf8NextBoundary(text, m_caret);
                    if (!sh)
                    {
                        m_anchor = m_caret;
                    }
                }
                else if (k == SDLK_HOME)
                {
                    m_caret = 0;
                    if (!sh)
                    {
                        m_anchor = m_caret;
                    }
                }
                else if (k == SDLK_END)
                {
                    m_caret = text.size();
                    if (!sh)
                    {
                        m_anchor = m_caret;
                    }
                }
                else if (k == SDLK_A && in.ctrl())
                {
                    m_anchor = 0;
                    m_caret = text.size();
                }
                else if ((k == SDLK_C || k == SDLK_X) && in.ctrl() && m_caret != m_anchor)
                {
                    copy(text.substr(selLo(), selHi() - selLo()));
                    if (k == SDLK_X)
                    {
                        eraseSel();
                    }
                }
                else if (k == SDLK_V && in.ctrl())
                {
                    if (char *clip = SDL_GetClipboardText())
                    {
                        std::string s = clip;
                        SDL_free(clip);
                        s.erase(std::remove(s.begin(), s.end(), '\n'), s.end());
                        eraseSel();
                        text.insert(m_caret, s);
                        m_caret = m_anchor = m_caret + s.size();
                    }
                }
                else if (k == SDLK_RETURN || k == SDLK_KP_ENTER)
                {
                    submitted = true;
                }
                else if (k == SDLK_ESCAPE)
                {
                    m_focus = 0;
                }
            }
        }

        g.fillRect(r, t.surface2, t.radius);
        g.strokeRect(r, foc ? t.accent : t.border, t.radius, foc ? 1.5f : 1.f);
        if (!icon.empty())
        {
            g.icon(icon, {r.x + 10, r.cy() - 8, 16, 16}, t.textDim);
        }
        g.pushClip(inner);
        const float caretX = g.textWidth(FontWeight::Regular, size, std::string_view(text).substr(0, std::min(m_caret, text.size())));
        if (foc) // keep the caret visible
        {
            if (caretX - m_textScroll > inner.w - 2)
            {
                m_textScroll = caretX - inner.w + 2;
            }
            if (caretX - m_textScroll < 0)
            {
                m_textScroll = caretX;
            }
        }
        const float x0 = inner.x - (foc ? m_textScroll : 0);
        const float ty = r.y + (r.h - g.lineHeight(size)) / 2;
        if (text.empty() && !placeholder.empty())
        {
            g.text(FontWeight::Regular, size, inner.x, ty, placeholder, t.textDim);
        }
        if (foc && m_caret != m_anchor)
        {
            const size_t lo = std::min(m_caret, m_anchor), hi = std::max(m_caret, m_anchor);
            const float sx = g.textWidth(FontWeight::Regular, size, std::string_view(text).substr(0, lo));
            const float ex = g.textWidth(FontWeight::Regular, size, std::string_view(text).substr(0, hi));
            g.fillRect({x0 + sx, r.cy() - 10, ex - sx, 20}, t.accent.alpha(0.35f));
        }
        g.text(FontWeight::Regular, size, x0, ty, text, t.text);
        if (foc && std::fmod(time - m_caretBlink, 1.0) < 0.55)
        {
            g.fillRect({x0 + caretX, r.cy() - 9, 1.5f, 18}, t.text);
        }
        g.popClip();
        if (foc)
        {
            redraw(); // caret blink
        }
        return submitted;
    }

    float Ui::beginScroll(Id id, const Rect &view, float contentH, float step)
    {
        Scroll &s = m_scrolls[id];
        s.contentH = contentH;
        s.viewH = view.h;
        const float maxOff = std::max(0.f, contentH - view.h);
        if (hovering(view) && in.wheelY != 0 && !in.ctrl())
        {
            if (in.wheelPrecise)
            {
                s.target = std::clamp(s.target - in.wheelY * 40.f, 0.f, maxOff);
                s.offset = s.target;
            }
            else
            {
                s.target = std::clamp(s.target - in.wheelY * step, 0.f, maxOff);
            }
            in.wheelY = 0; // consumed by the innermost area
        }
        // touch: drag content with the finger, with inertia
        if (in.touch && in.pressed[0] && hovering(view) && !m_touchScroll)
        {
            s.grabY = in.my, s.grabOffset = s.offset, s.velocity = 0;
        }
        if (in.touch && in.down[0] && !m_touchScroll && hovering(view) && std::abs(in.my - m_pressY) > 12 && !m_longFired && s.grabOffset >= 0)
        {
            m_touchScroll = id;
            m_active = 0; // cancel the press on the item below
        }
        if (m_touchScroll == id)
        {
            const float off = std::clamp(s.grabOffset - (in.my - s.grabY), 0.f, maxOff);
            s.velocity = dt > 0 ? (off - s.offset) / dt : 0;
            s.offset = s.target = off;
            m_consumed = true;
            if (in.released[0])
            {
                s.target = std::clamp(s.offset + s.velocity * 0.25f, 0.f, maxOff);
                m_touchScroll = 0;
            }
        }
        s.target = std::clamp(s.target, 0.f, maxOff);
        if (std::abs(s.target - s.offset) > 0.5f)
        {
            s.offset += (s.target - s.offset) * (1.f - std::exp(-18.f * dt));
            redraw();
        }
        else
        {
            s.offset = s.target;
        }
        m_scrollStack.push_back({id, view});
        g.pushClip(view);
        return std::round(s.offset * g.scale()) / g.scale();
    }

    void Ui::endScroll()
    {
        g.popClip();
        if (m_scrollStack.empty())
        {
            return;
        }
        const ScrollFrame f = m_scrollStack.back();
        m_scrollStack.pop_back();
        Scroll &s = m_scrolls[f.id];
        if (s.contentH <= f.view.h + 1)
        {
            return;
        }
        // scrollbar
        const float trackH = f.view.h - 8;
        const float thumbH = std::max(32.f, trackH * f.view.h / s.contentH);
        const float maxOff = s.contentH - f.view.h;
        const float thumbY = f.view.y + 4 + (trackH - thumbH) * (s.offset / maxOff);
        const Rect hit{f.view.right() - 12, f.view.y, 12, f.view.h};
        m_scrollbars.push_back(hit); // the window keeps its resize border thin here (see the hit test in main)
        const Id bar = f.id ^ 0x5a5a5a5a;
        const Hit h = interact(bar, hit);
        if (h.held && in.down[0])
        {
            if (in.pressed[0])
            {
                s.dragging = true;
                s.grabY = in.my;
                s.grabOffset = s.offset;
            }
            if (s.dragging)
            {
                s.target = s.offset = std::clamp(s.grabOffset + (in.my - s.grabY) * maxOff / (trackH - thumbH), 0.f, maxOff);
            }
        }
        else
        {
            s.dragging = false;
        }
        const float vis = anim(bar, h.hovered || s.dragging ? 1.f : 0.45f, 12.f);
        const float w = h.hovered || s.dragging ? 6.f : 4.f;
        g.fillRect({f.view.right() - w - 3, thumbY, w, thumbH}, t.textDim.alpha(vis * 0.7f), w / 2);
    }

    void Ui::scrollTo(Id id, float offset, bool animate)
    {
        Scroll &s = m_scrolls[id];
        s.target = std::max(0.f, offset);
        if (!animate)
        {
            s.offset = s.target;
        }
        redraw();
    }

    void Ui::scrollIntoView(Id id, float top, float bottom)
    {
        Scroll &s = m_scrolls[id];
        if (top < s.target)
        {
            scrollTo(id, top);
        }
        else if (bottom > s.target + s.viewH)
        {
            scrollTo(id, bottom - s.viewH);
        }
    }

    float Ui::scrollOffset(Id id) const
    {
        auto it = m_scrolls.find(id);
        return it == m_scrolls.end() ? 0.f : it->second.offset;
    }

    void Ui::openMenu(float x, float y, std::vector<MenuItem> items, float width)
    {
        m_menu = std::move(items);
        m_menuOpen = true;
        m_menuX = x;
        m_menuY = y;
        m_menuW = width;
        m_menuOpenedAt = time;
        redraw();
    }

    void Ui::drawMenu()
    {
        const float itemH = 34, sepH = 9, pad = 6;
        float h = pad * 2;
        float w = m_menuW;
        for (const auto &m : m_menu)
        {
            h += m.separator ? sepH : itemH;
            if (!m.separator)
            {
                w = std::max(w, g.textWidth(FontWeight::Regular, 14, m.label) + 70);
            }
        }
        Rect r{m_menuX, m_menuY, w, h};
        if (r.right() > W - 6)
        {
            r.x = std::max(6.f, W - 6 - r.w);
        }
        if (r.bottom() > H - 6)
        {
            r.y = std::max(6.f, m_menuY - r.h);
        }
        const float a = anim(id("##menu-anim", uint64_t(m_menuOpenedAt * 1000)), 1.f, 22.f, 0.f);
        g.shadow(r, t.radius, 14, Color::rgb(0x000000, uint8_t(0x60 * a)));
        g.fillRect(r, t.surface.alpha(a), 8);
        g.strokeRect(r, t.border.alpha(a), 8);

        // input: this runs after the frame, so check the pointer directly
        const bool clickInside = r.contains(in.mx, in.my);
        float y = r.y + pad;
        std::function<void()> fire;
        for (size_t i = 0; i < m_menu.size(); ++i)
        {
            const MenuItem &m = m_menu[i];
            if (m.separator)
            {
                g.fillRect({r.x + 8, y + sepH / 2, r.w - 16, 1}, t.border);
                y += sepH;
                continue;
            }
            const Rect ir{r.x + pad, y, r.w - 2 * pad, itemH};
            const bool hov = m.enabled && ir.contains(in.mx, in.my);
            if (hov)
            {
                g.fillRect(ir, t.hover, 5);
                m_cursor = SDL_SYSTEM_CURSOR_POINTER;
            }
            const Color fg = !m.enabled ? t.textDim.alpha(0.6f) : m.danger ? t.danger : t.text;
            if (m.checked)
            {
                g.icon("check", {ir.x + 8, ir.cy() - 8, 16, 16}, t.accent);
            }
            else if (!m.icon.empty())
            {
                g.icon(m.icon, {ir.x + 8, ir.cy() - 8, 16, 16}, m.danger ? t.danger : t.textDim);
            }
            g.textIn(FontWeight::Regular, 14, {ir.x + 34, ir.y, ir.w - 40, ir.h}, m.label, fg);
            if (hov && in.released[0] && m_menuOpenAtFrameStart && time - m_menuOpenedAt > 0.15)
            {
                fire = m.action;
            }
            y += itemH;
        }
        if (fire)
        {
            m_menuOpen = false;
            fire();
            redraw();
        }
        else if (m_menuOpenAtFrameStart && (in.pressed[0] || in.pressed[2]) && !clickInside)
        {
            m_menuOpen = false; // click outside closes
            redraw();
        }
        else if (in.key(SDLK_ESCAPE))
        {
            m_menuOpen = false;
            redraw();
        }
    }
}
