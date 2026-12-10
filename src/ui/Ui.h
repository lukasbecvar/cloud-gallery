#pragma once

#include "ui/Gfx.h"
#include <SDL3/SDL.h>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace cg
{
    struct Theme
    {
        bool dark = true;
        Color bg, sidebar, surface, surface2, hover, border, text, textDim, accent, accentHover, accentSoft, danger, success, warning, scrim;
        float radius = 6;
        static Theme make(bool dark);
    };

    struct Input
    {
        float mx = -1e6f, my = -1e6f;
        bool down[3] = {}, pressed[3] = {}, released[3] = {};
        int clicks = 0;
        float wheelY = 0;
        bool wheelPrecise = false;
        bool touch = false;
        std::string text;
        std::vector<SDL_Keycode> keys;
        SDL_Keymod mods = SDL_KMOD_NONE;
        bool moved = false;
        float pinchScale = 1.f, pinchX = 0, pinchY = 0;
        bool pinching = false;

        bool key(SDL_Keycode k) const
        {
            for (auto c : keys)
            {
                if (c == k)
                {
                    return true;
                }
            }
            return false;
        }
        bool ctrl() const { return (mods & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0; }
        bool shift() const { return (mods & SDL_KMOD_SHIFT) != 0; }
    };

    enum class ButtonStyle { Primary, Flat, Ghost, Danger, Outline };

    struct MenuItem
    {
        std::string label;
        std::string icon;
        std::function<void()> action;
        bool enabled = true;
        bool checked = false;
        bool danger = false;
        bool separator = false;
        static MenuItem sep()
        {
            MenuItem m;
            m.separator = true;
            return m;
        }
    };

    class Ui
    {
        public:
            using Id = uint64_t;
            Ui(Gfx &g): g(g) {}
            Gfx &g;
            Theme t;
            Input in;
            float W = 0, H = 0;
            float dt = 0;
            double time = 0;
            void begin(const Input &input, float w, float h, float dtSeconds);
            void end();
            bool wantsRedraw() const { return m_redraw; }
            void redraw() { m_redraw = true; }
            SDL_SystemCursor cursor() const { return m_cursor; }
            void setCursor(SDL_SystemCursor c) { m_cursor = c; }
            Id id(std::string_view s) const;
            Id id(std::string_view s, uint64_t n) const;
            void pushId(std::string_view s);
            void popId();
            void setLayer(int l) { m_layer = l; }
            int layer() const { return m_layer; }
            void setModalLayer(int l) { m_modalLayer = l; }
            bool inputOk() const { return m_layer >= m_modalLayer && !m_menuOpenAtFrameStart; }
            bool hovering(const Rect &r) const;

            struct Hit
            {
                bool hovered = false, held = false, clicked = false, rightClicked = false, doubleClicked = false;
                bool longPressed = false; // left button held ~0.4 s without moving (fires once)
                bool dragStarted = false; // moved after pressing (non-touch) or after a long press
                float dx = 0, dy = 0; // movement since press
            };
            Hit interact(Id id, const Rect &r, bool allowLongPress = false);
            Id activeId() const { return m_active; }
            bool pointerConsumed() const { return m_consumed; }
            void consumePointer() { m_consumed = true; }
            void setPointerBlocked(bool blocked) { m_pointerBlocked = blocked; } // pointer is over an on-top overlay; lower layers must not receive it
            bool pointerBlocked() const { return m_pointerBlocked; }

            // animation helper: exponential approach to target; keeps redrawing until settled
            float anim(Id id, float target, float speed = 16.f, float initial = -1e9f);

            // widgets
            bool button(Id id, const Rect &r, std::string_view label, std::string_view icon = {}, ButtonStyle style = ButtonStyle::Flat);
            bool iconButton(Id id, const Rect &r, std::string_view icon, std::string_view tip = {}, Color color = Color{0, 0, 0, 0}, Color hoverBg = Color{0, 0, 0, 0});
            bool checkbox(Id id, const Rect &r, std::string_view label, bool &value);
            bool toggle(Id id, const Rect &r, bool &value);
            bool slider(Id id, const Rect &r, float &value, float lo, float hi, float step = 0);
            
            // returns true when Enter was pressed
            bool textField(Id id, const Rect &r, std::string &text, std::string_view placeholder, std::string_view icon = {});
            void focus(Id id) { m_focusRequest = id; }
            void blur();
            bool focused(Id id) const { return m_focus == id; }
            bool textInputActive() const { return m_focus != 0; }
            void progressBar(const Rect &r, float v, Color c);
            void tooltip(std::string_view text); // for the widget hovered right now
            void label(const Rect &r, std::string_view s, Color c, float size = 14, FontWeight w = FontWeight::Regular, int align = 0);

            // scroll area: returns the current offset; draw content at y - offset inside the clip
            float beginScroll(Id id, const Rect &view, float contentH, float step = 260.f);
            void endScroll();
            const std::vector<Rect> &scrollbars() const { return m_scrollbars; } // grab areas of this frame's scrollbars
            void scrollTo(Id id, float offset, bool animate = true);
            void scrollIntoView(Id id, float top, float bottom);
            float scrollOffset(Id id) const;

            // context menus (drawn on top at end())
            void openMenu(float x, float y, std::vector<MenuItem> items, float width = 240);
            bool menuOpen() const { return m_menuOpen; }
            void closeMenu() { m_menuOpen = false; }

            // clipboard
            static void copy(const std::string &s) { SDL_SetClipboardText(s.c_str()); }

        private:
            struct Scroll
            {
                float offset = 0, target = 0, contentH = 0, viewH = 0;
                float velocity = 0;
                bool dragging = false;
                float grabY = 0, grabOffset = 0;
                double lastWheel = 0;
            };
            struct ScrollFrame
            {
                Id id;
                Rect view;
            };

            void drawMenu();
            void drawTooltip();
            size_t caretFromX(const std::string &s, float size, float x0, float mx);
            bool m_redraw = false;
            SDL_SystemCursor m_cursor = SDL_SYSTEM_CURSOR_DEFAULT;
            std::vector<uint64_t> m_idStack;
            int m_layer = 0, m_modalLayer = 0;
            Id m_active = 0; // pressed widget
            float m_pressX = 0, m_pressY = 0;
            double m_pressTime = 0;
            bool m_longFired = false, m_dragStarted = false;
            bool m_consumed = false;
            bool m_pointerBlocked = false;
            Id m_hot = 0, m_lastHot = 0;
            double m_hotSince = 0;
            std::map<Id, float> m_anims;
            std::map<Id, Scroll> m_scrolls;
            std::vector<ScrollFrame> m_scrollStack;
            std::vector<Rect> m_scrollbars;
            Id m_touchScroll = 0; // scroll area being dragged by finger
            Id m_focus = 0, m_focusRequest = 0;
            size_t m_caret = 0, m_anchor = 0;
            float m_textScroll = 0;
            double m_caretBlink = 0;
            bool m_menuOpen = false, m_menuOpenAtFrameStart = false;
            float m_menuX = 0, m_menuY = 0, m_menuW = 240;
            std::vector<MenuItem> m_menu;
            double m_menuOpenedAt = 0;
            std::string m_tip, m_tipPending;
            Rect m_tipAnchor{};
    };
}
