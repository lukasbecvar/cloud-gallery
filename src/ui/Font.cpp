#include "ui/Font.h"
#include "core/Util.h"
#include <stb_truetype.h>
#include <cmath>

namespace cg
{
    namespace
    {
        constexpr int kPage = 1024;
    }

    Font::Font(SDL_Renderer *r, const uint8_t *ttf, size_t size): m_r(r), m_data(ttf, ttf + size)
    {
        m_info = new stbtt_fontinfo;
        m_ok = stbtt_InitFont(m_info, m_data.data(), stbtt_GetFontOffsetForIndex(m_data.data(), 0)) != 0;
    }

    Font::~Font()
    {
        for (auto &p : m_pages)
            SDL_DestroyTexture(p.tex);
        delete m_info;
    }

    float Font::ascent(int px) const
    {
        int asc, desc, gap;
        stbtt_GetFontVMetrics(m_info, &asc, &desc, &gap);
        return asc * stbtt_ScaleForPixelHeight(m_info, float(px)) * 0.93f;
    }

    float Font::kern(uint32_t a, uint32_t b, int px) const
    {
        return stbtt_GetCodepointKernAdvance(m_info, int(a), int(b)) * stbtt_ScaleForPixelHeight(m_info, float(px));
    }

    const Font::Glyph &Font::glyph(uint32_t cp, int px)
    {
        const uint64_t key = (uint64_t(px) << 32) | cp;
        auto it = m_glyphs.find(key);
        if (it != m_glyphs.end())
        {
            return it->second;
        }

        Glyph g;
        const float scale = stbtt_ScaleForPixelHeight(m_info, float(px));
        int adv, lsb;
        int index = stbtt_FindGlyphIndex(m_info, int(cp));
        if (index == 0 && cp != ' ')
        {
            index = stbtt_FindGlyphIndex(m_info, 0xFFFD);
        }
        stbtt_GetGlyphHMetrics(m_info, index, &adv, &lsb);
        g.advance = adv * scale;
        int x0, y0, x1, y1;
        stbtt_GetGlyphBitmapBox(m_info, index, scale, scale, &x0, &y0, &x1, &y1);
        const int w = x1 - x0, h = y1 - y0;
        if (w > 0 && h > 0)
        {
            std::vector<uint8_t> alpha(size_t(w) * h);
            stbtt_MakeGlyphBitmap(m_info, alpha.data(), w, h, w, scale, scale, index);
            if (m_pages.empty() || m_pages.back().x + w + 1 > kPage)
            {
                if (!m_pages.empty())
                {
                    Page &p = m_pages.back();
                    p.x = 0;
                    p.y += p.rowH + 1;
                    p.rowH = 0;
                }
            }
            if (m_pages.empty() || m_pages.back().y + h + 1 > kPage)
            {
                Page p;
                p.tex = SDL_CreateTexture(m_r, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, kPage, kPage);
                SDL_SetTextureBlendMode(p.tex, SDL_BLENDMODE_BLEND);
                SDL_SetTextureScaleMode(p.tex, SDL_SCALEMODE_LINEAR);
                std::vector<uint8_t> clear(size_t(kPage) * kPage * 4, 0);
                SDL_UpdateTexture(p.tex, nullptr, clear.data(), kPage * 4);
                m_pages.push_back(p);
            }
            Page &p = m_pages.back();
            std::vector<uint8_t> rgba(size_t(w) * h * 4);
            for (size_t i = 0; i < alpha.size(); ++i)
            {
                rgba[i * 4 + 0] = rgba[i * 4 + 1] = rgba[i * 4 + 2] = 255;
                rgba[i * 4 + 3] = alpha[i];
            }
            SDL_Rect dst{p.x, p.y, w, h};
            SDL_UpdateTexture(p.tex, &dst, rgba.data(), w * 4);
            g.tex = p.tex;
            g.src = SDL_FRect{float(p.x), float(p.y), float(w), float(h)};
            g.w = float(w);
            g.h = float(h);
            p.x += w + 1;
            if (h > p.rowH)
            {
                p.rowH = h;
            }
        }
        g.xoff = float(x0);
        g.yoff = float(y0);
        return m_glyphs.emplace(key, g).first->second;
    }

    float Font::width(std::string_view utf8, int px)
    {
        float w = 0;
        uint32_t prev = 0;
        for (uint32_t cp : utf8Decode(utf8))
        {
            if (prev)
            {
                w += kern(prev, cp, px);
            }
            w += glyph(cp, px).advance;
            prev = cp;
        }
        return w;
    }
}
