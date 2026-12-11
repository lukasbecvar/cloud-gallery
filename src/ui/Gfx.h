#pragma once

#include <SDL3/SDL.h>
#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace cg
{
    struct Color
    {
        uint8_t r = 0, g = 0, b = 0, a = 255;
        static constexpr Color rgb(uint32_t hex, uint8_t a = 255) { return Color{uint8_t(hex >> 16), uint8_t(hex >> 8), uint8_t(hex), a}; }
        Color alpha(float f) const { return Color{r, g, b, uint8_t(a * (f < 0 ? 0 : f > 1 ? 1 : f))}; }
        Color mix(Color o, float t) const
        {
            auto m = [t](uint8_t x, uint8_t y)
            {
                return uint8_t(x + (y - x) * t);
            };
            return Color{m(r, o.r), m(g, o.g), m(b, o.b), m(a, o.a)};
        }
    };

    struct Rect
    {
        float x = 0, y = 0, w = 0, h = 0;
        float right() const { return x + w; }
        float bottom() const { return y + h; }
        float cx() const { return x + w / 2; }
        float cy() const { return y + h / 2; }
        bool contains(float px, float py) const { return px >= x && py >= y && px < x + w && py < y + h; }
        Rect inset(float d) const { return {x + d, y + d, w - 2 * d, h - 2 * d}; }
        Rect inset(float dx, float dy) const { return {x + dx, y + dy, w - 2 * dx, h - 2 * dy}; }
        Rect intersect(const Rect &o) const;
        bool empty() const { return w <= 0 || h <= 0; }
    };

    SDL_Surface *createAppIconSurface(int px); // caller owns; rendered from embedded assets/icons/app.svg

    enum class FontWeight { Regular, SemiBold };
    class Font;

    class Gfx
    {
        public:
            Gfx();
            ~Gfx();
            bool init(SDL_Renderer *renderer);
            void setScale(float s);
            float scale() const { return m_scale; }
            SDL_Renderer *renderer() const { return m_r; }
            void clear(Color c);
            void fillRect(const Rect &r, Color c, float radius = 0);
            void strokeRect(const Rect &r, Color c, float radius = 0, float width = 1);
            void gradientV(const Rect &r, Color top, Color bottom);
            void gradientH(const Rect &r, Color left, Color right);
            void ring(float cx, float cy, float radius, float thickness, float startTurns, float sweepTurns, Color c); // arc in turns (1 = full circle), clockwise from 12 o'clock
            void shadow(const Rect &r, float radius, float spread, Color c);
            void line(float x1, float y1, float x2, float y2, Color c, float width = 1);
            float textWidth(FontWeight w, float size, std::string_view s);
            float readable(float size) const { return (size < 13.f ? size + 1.f : size) * m_textScale; } // small UI text is drawn a pixel larger so it stays legible; Settings → Text size scales all of it
            void setTextScale(float s) { m_textScale = std::clamp(s, 0.8f, 1.4f); }
            float lineHeight(float size) const { return readable(size) * 1.3f; }
            void text(FontWeight w, float size, float x, float y, std::string_view s, Color c);
            void textIn(FontWeight w, float size, const Rect &r, std::string_view s, Color c, int align = 0, bool middleEllipsis = false);
            std::string ellipsize(FontWeight w, float size, std::string_view s, float maxW, bool middle = false);
            std::vector<std::string> wrap(FontWeight w, float size, std::string_view s, float maxW);
            float textBlock(FontWeight w, float size, const Rect &r, std::string_view s, Color c, int align = 0);
            void icon(std::string_view name, const Rect &r, Color c);
            void svg(std::string_view name, const Rect &r);
            void image(SDL_Texture *tex, const Rect &dst, bool cover, float radius = 0, Color bg = Color{0, 0, 0, 0}, float opacity = 1.f);
            void imageExact(SDL_Texture *tex, const Rect &dst, float opacity = 1.f);
            void pushClip(const Rect &r);
            void popClip();
            Rect clip() const;

        private:
            struct Corner;
            SDL_Texture *cornerTexture(int radiusPx, int thicknessPx, bool inverse);
            SDL_Texture *svgTexture(std::string_view name, int px, bool white);
            void drawCorners(const Rect &r, float radius, Color c, int thicknessPx, bool inverse);
            Font *font(FontWeight w);
            SDL_Renderer *m_r = nullptr;
            float m_scale = 1.f;
            float m_textScale = 1.f;
            std::map<uint64_t, SDL_Texture *> m_corners;
            std::map<std::string, SDL_Texture *> m_icons;
            SDL_Texture *m_shadowTex = nullptr;
            std::unique_ptr<Font> m_regular, m_semibold;
            std::vector<Rect> m_clips;
    };
}
