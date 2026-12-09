#pragma once

#include <SDL3/SDL.h>
#include <cstdint>
#include <map>
#include <string_view>
#include <vector>

struct stbtt_fontinfo;

namespace cg
{
    class Font
    {
        public:
            struct Glyph
            {
                SDL_Texture *tex = nullptr;
                SDL_FRect src{};
                float xoff = 0, yoff = 0, advance = 0, w = 0, h = 0;
            };
            Font(SDL_Renderer *r, const uint8_t *ttf, size_t size);
            ~Font();
            Font(const Font &) = delete;
            Font &operator=(const Font &) = delete;
            bool ok() const { return m_ok; }
            const Glyph &glyph(uint32_t cp, int px);
            float ascent(int px) const;
            float kern(uint32_t a, uint32_t b, int px) const;
            float width(std::string_view utf8, int px);

        private:
            struct Page
            {
                SDL_Texture *tex = nullptr;
                int x = 0, y = 0, rowH = 0;
            };
            SDL_Renderer *m_r;
            std::vector<uint8_t> m_data;
            stbtt_fontinfo *m_info = nullptr;
            bool m_ok = false;
            std::map<uint64_t, Glyph> m_glyphs;
            std::vector<Page> m_pages;
    };
}
