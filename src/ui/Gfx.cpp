#include "ui/Gfx.h"
#include "core/Assets.h"
#include "core/Util.h"
#include "ui/Font.h"

#define NANOSVG_IMPLEMENTATION
#define NANOSVGRAST_IMPLEMENTATION

#include <nanosvg.h>
#include <nanosvgrast.h>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace cg
{
    Rect Rect::intersect(const Rect &o) const
    {
        const float nx = std::max(x, o.x), ny = std::max(y, o.y);
        const float nr = std::min(right(), o.right()), nb = std::min(bottom(), o.bottom());
        return {nx, ny, std::max(0.f, nr - nx), std::max(0.f, nb - ny)};
    }

    namespace
    {
        SDL_Texture *makeTexture(SDL_Renderer *r, int w, int h, const std::vector<uint8_t> &rgba)
        {
            SDL_Texture *t = SDL_CreateTexture(r, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, w, h);
            if (!t)
            {
                return nullptr;
            }
            SDL_UpdateTexture(t, nullptr, rgba.data(), w * 4);
            SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
            SDL_SetTextureScaleMode(t, SDL_SCALEMODE_LINEAR);
            return t;
        }

        void tint(SDL_Texture *t, Color c, float opacity = 1.f)
        {
            SDL_SetTextureColorMod(t, c.r, c.g, c.b);
            SDL_SetTextureAlphaMod(t, uint8_t(c.a * opacity));
        }
    }

    Gfx::Gfx() = default;
    Gfx::~Gfx()
    {
        for (auto &[k, t] : m_corners)
        {
            SDL_DestroyTexture(t);
        }
        for (auto &[k, t] : m_icons)
        {
            SDL_DestroyTexture(t);
        }
        if (m_shadowTex)
        {
            SDL_DestroyTexture(m_shadowTex);
        }
    }

    bool Gfx::init(SDL_Renderer *renderer)
    {
        m_r = renderer;
        SDL_SetRenderDrawBlendMode(m_r, SDL_BLENDMODE_BLEND);
        const Asset reg = asset("fonts/Inter-Regular.ttf"), semi = asset("fonts/Inter-SemiBold.ttf");
        m_regular = std::make_unique<Font>(m_r, reg.data, reg.size);
        m_semibold = std::make_unique<Font>(m_r, semi.data, semi.size);

        // soft shadow: blurred rounded square, drawn as a 9-slice
        const int S = 96, pad = 24;
        std::vector<float> a(size_t(S) * S, 0.f);
        for (int y = pad; y < S - pad; ++y)
            for (int x = pad; x < S - pad; ++x)
                a[size_t(y) * S + x] = 1.f;
        for (int pass = 0; pass < 3; ++pass)
        {
            std::vector<float> t(a.size());
            const int R = 6;
            for (int y = 0; y < S; ++y)
            {
                for (int x = 0; x < S; ++x)
                {
                    float s = 0;
                    int n = 0;
                    for (int k = -R; k <= R; ++k)
                    {
                        if (x + k >= 0 && x + k < S)
                        {
                            s += a[size_t(y) * S + x + k];
                            ++n;
                        }
                    }
                    t[size_t(y) * S + x] = s / n;
                }
            }
            for (int y = 0; y < S; ++y)
            {
                for (int x = 0; x < S; ++x)
                {
                    float s = 0;
                    int n = 0;
                    for (int k = -R; k <= R; ++k)
                    {
                        if (y + k >= 0 && y + k < S)
                        {
                            s += t[size_t(y + k) * S + x];
                            ++n;
                        }
                    }
                    a[size_t(y) * S + x] = s / n;
                }
            }
        }
        std::vector<uint8_t> rgba(size_t(S) * S * 4, 255);
        for (size_t i = 0; i < a.size(); ++i)
        {
            rgba[i * 4 + 3] = uint8_t(std::clamp(a[i], 0.f, 1.f) * 255);
        }
        m_shadowTex = makeTexture(m_r, S, S, rgba);
        return m_regular->ok() && m_semibold->ok();
    }

    void Gfx::setScale(float s)
    {
        if (std::abs(s - m_scale) > 0.001f)
        {
            for (auto &[k, t] : m_corners)
            {
                SDL_DestroyTexture(t);
            }
            m_corners.clear();
            for (auto &[k, t] : m_icons)
            {
                SDL_DestroyTexture(t);
            }
            m_icons.clear();
        }
        m_scale = s;
        SDL_SetRenderScale(m_r, s, s);
    }

    void Gfx::clear(Color c)
    {
        SDL_SetRenderDrawColor(m_r, c.r, c.g, c.b, c.a);
        SDL_RenderClear(m_r);
    }

    Font *Gfx::font(FontWeight w)
    {
        return w == FontWeight::SemiBold ? m_semibold.get() : m_regular.get();
    }

    SDL_Texture *Gfx::cornerTexture(int R, int thick, bool inverse)
    {
        const uint64_t key = (uint64_t(R) << 32) | (uint64_t(thick) << 1) | (inverse ? 1 : 0);
        auto it = m_corners.find(key);
        if (it != m_corners.end())
        {
            return it->second;
        }
        std::vector<uint8_t> rgba(size_t(R) * R * 4, 255);
        const int ss = 4;
        for (int y = 0; y < R; ++y)
        {
            for (int x = 0; x < R; ++x)
            {
                int inside = 0;
                for (int sy = 0; sy < ss; ++sy)
                {
                    for (int sx = 0; sx < ss; ++sx)
                    {
                        const float px = x + (sx + 0.5f) / ss, py = y + (sy + 0.5f) / ss;
                        const float d = std::hypot(R - px, R - py);
                        const bool in = thick > 0 ? (d <= R && d >= R - thick) : d <= R;
                        inside += in;
                    }
                }
                float cov = float(inside) / (ss * ss);
                if (inverse)
                {
                    cov = 1.f - cov;
                }
                rgba[(size_t(y) * R + x) * 4 + 3] = uint8_t(cov * 255 + 0.5f);
            }
        }
        SDL_Texture *t = makeTexture(m_r, R, R, rgba);
        SDL_SetTextureScaleMode(t, SDL_SCALEMODE_NEAREST);
        m_corners[key] = t;
        return t;
    }

    void Gfx::drawCorners(const Rect &r, float radius, Color c, int thickPx, bool inverse)
    {
        const int R = std::max(1, int(std::lround(radius * m_scale)));
        SDL_Texture *t = cornerTexture(R, thickPx, inverse);
        tint(t, c);
        const float rr = R / m_scale;
        const SDL_FRect tl{r.x, r.y, rr, rr}, tr{r.right() - rr, r.y, rr, rr}, bl{r.x, r.bottom() - rr, rr, rr}, br{r.right() - rr, r.bottom() - rr, rr, rr};
        SDL_RenderTextureRotated(m_r, t, nullptr, &tl, 0, nullptr, SDL_FLIP_NONE);
        SDL_RenderTextureRotated(m_r, t, nullptr, &tr, 0, nullptr, SDL_FLIP_HORIZONTAL);
        SDL_RenderTextureRotated(m_r, t, nullptr, &bl, 0, nullptr, SDL_FLIP_VERTICAL);
        SDL_RenderTextureRotated(m_r, t, nullptr, &br, 0, nullptr, SDL_FlipMode(SDL_FLIP_HORIZONTAL | SDL_FLIP_VERTICAL));
    }

    void Gfx::fillRect(const Rect &r, Color c, float radius)
    {
        if (r.empty() || c.a == 0)
        {
            return;
        }
        radius = std::min({radius, r.w / 2, r.h / 2});
        SDL_SetRenderDrawColor(m_r, c.r, c.g, c.b, c.a);
        if (radius * m_scale < 0.75f)
        {
            const SDL_FRect f{r.x, r.y, r.w, r.h};
            SDL_RenderFillRect(m_r, &f);
            return;
        }
        const float rr = std::lround(radius * m_scale) / m_scale;
        const SDL_FRect mid{r.x, r.y + rr, r.w, r.h - 2 * rr}, top{r.x + rr, r.y, r.w - 2 * rr, rr}, bot{r.x + rr, r.bottom() - rr, r.w - 2 * rr, rr};
        SDL_RenderFillRect(m_r, &mid);
        SDL_RenderFillRect(m_r, &top);
        SDL_RenderFillRect(m_r, &bot);
        drawCorners(r, radius, c, 0, false);
    }

    void Gfx::strokeRect(const Rect &r, Color c, float radius, float width)
    {
        if (r.empty() || c.a == 0)
        {
            return;
        }
        radius = std::min({radius, r.w / 2, r.h / 2});
        SDL_SetRenderDrawColor(m_r, c.r, c.g, c.b, c.a);
        const int thick = std::max(1, int(std::lround(width * m_scale)));
        const float t = thick / m_scale;
        const float rr = radius * m_scale < 0.75f ? 0.f : std::lround(radius * m_scale) / m_scale;
        const SDL_FRect edges[4] = {{r.x + rr, r.y, r.w - 2 * rr, t}, {r.x + rr, r.bottom() - t, r.w - 2 * rr, t}, {r.x, r.y + rr, t, r.h - 2 * rr}, {r.right() - t, r.y + rr, t, r.h - 2 * rr}};
        SDL_RenderFillRects(m_r, edges, 4);
        if (rr > 0)
        {
            drawCorners(r, radius, c, thick, false);
        }
    }

    void Gfx::gradientV(const Rect &r, Color top, Color bottom)
    {
        auto fc = [](Color c)
        {
            return SDL_FColor{c.r / 255.f, c.g / 255.f, c.b / 255.f, c.a / 255.f};
        };
        const SDL_Vertex v[4] = {{{r.x, r.y}, fc(top), {0, 0}}, {{r.right(), r.y}, fc(top), {0, 0}}, {{r.right(), r.bottom()}, fc(bottom), {0, 0}}, {{r.x, r.bottom()}, fc(bottom), {0, 0}}};
        const int idx[6] = {0, 1, 2, 0, 2, 3};
        SDL_RenderGeometry(m_r, nullptr, v, 4, idx, 6);
    }

    void Gfx::gradientH(const Rect &r, Color left, Color right)
    {
        auto fc = [](Color c)
        {
            return SDL_FColor{c.r / 255.f, c.g / 255.f, c.b / 255.f, c.a / 255.f};
        };
        const SDL_Vertex v[4] = {{{r.x, r.y}, fc(left), {0, 0}}, {{r.right(), r.y}, fc(right), {0, 0}}, {{r.right(), r.bottom()}, fc(right), {0, 0}}, {{r.x, r.bottom()}, fc(left), {0, 0}}};
        const int idx[6] = {0, 1, 2, 0, 2, 3};
        SDL_RenderGeometry(m_r, nullptr, v, 4, idx, 6);
    }

    void Gfx::ring(float cx, float cy, float radius, float thickness, float startTurns, float sweepTurns, Color c)
    {
        sweepTurns = std::clamp(sweepTurns, 0.f, 1.f);
        if (sweepTurns <= 0 || radius <= 0 || thickness <= 0)
        {
            return;
        }
        // enough segments to look round on the output pixels (HiDPI included)
        const int segments = std::clamp(int(std::ceil(radius * m_scale * sweepTurns * 1.6f)), 6, 160);
        const float ro = radius, ri = std::max(0.f, radius - thickness);
        const SDL_FColor col{c.r / 255.f, c.g / 255.f, c.b / 255.f, c.a / 255.f};
        std::vector<SDL_Vertex> v;
        std::vector<int> idx;
        v.reserve(size_t(segments + 1) * 2);
        idx.reserve(size_t(segments) * 6);
        for (int i = 0; i <= segments; ++i)
        {
            const float a = (startTurns + sweepTurns * float(i) / float(segments)) * 6.2831853f - 1.5707963f;
            const float ca = std::cos(a), sa = std::sin(a);
            v.push_back({{cx + ca * ro, cy + sa * ro}, col, {0, 0}});
            v.push_back({{cx + ca * ri, cy + sa * ri}, col, {0, 0}});
            if (i > 0)
            {
                const int b = (i - 1) * 2;
                idx.insert(idx.end(), {b, b + 1, b + 2, b + 1, b + 3, b + 2});
            }
        }
        SDL_RenderGeometry(m_r, nullptr, v.data(), int(v.size()), idx.data(), int(idx.size()));
    }

    void Gfx::shadow(const Rect &r, float radius, float spread, Color c)
    {
        (void)radius;
        const float S = 96, P = 24, s = spread;
        const Rect o{r.x - s, r.y - s + s * 0.35f, r.w + 2 * s, r.h + 2 * s};
        tint(m_shadowTex, c);
        const float sx[4] = {0, 2 * P, S - 2 * P, S}, dx[4] = {o.x, o.x + 2 * s, o.right() - 2 * s, o.right()};
        const float sy[4] = {0, 2 * P, S - 2 * P, S}, dy[4] = {o.y, o.y + 2 * s, o.bottom() - 2 * s, o.bottom()};
        for (int j = 0; j < 3; ++j)
        {
            for (int i = 0; i < 3; ++i)
            {
                const SDL_FRect src{sx[i], sy[j], sx[i + 1] - sx[i], sy[j + 1] - sy[j]};
                const SDL_FRect dst{dx[i], dy[j], dx[i + 1] - dx[i], dy[j + 1] - dy[j]};
                if (dst.w > 0 && dst.h > 0)
                {
                    SDL_RenderTexture(m_r, m_shadowTex, &src, &dst);
                }
            }
        }
    }

    void Gfx::line(float x1, float y1, float x2, float y2, Color c, float width)
    {
        SDL_SetRenderDrawColor(m_r, c.r, c.g, c.b, c.a);
        if (x1 == x2 || y1 == y2)
        {
            const SDL_FRect f{std::min(x1, x2), std::min(y1, y2), std::max(std::abs(x2 - x1), width), std::max(std::abs(y2 - y1), width)};
            SDL_RenderFillRect(m_r, &f);
        }
        else
        {
            SDL_RenderLine(m_r, x1, y1, x2, y2);
        }
    }

    float Gfx::textWidth(FontWeight w, float size, std::string_view s)
    {
        const int px = std::max(1, int(std::lround(readable(size) * m_scale)));
        return font(w)->width(s, px) / m_scale;
    }

    void Gfx::text(FontWeight w, float size, float x, float y, std::string_view s, Color c)
    {
        Font *f = font(w);
        const int px = std::max(1, int(std::lround(readable(size) * m_scale)));
        float penX = std::round(x * m_scale);
        const float baseY = std::round(y * m_scale + (lineHeight(size) * m_scale - px) / 2 + f->ascent(px));
        uint32_t prev = 0;
        SDL_Texture *lastTex = nullptr;
        for (uint32_t cp : utf8Decode(s))
        {
            if (prev)
            {
                penX += f->kern(prev, cp, px);
            }
            const Font::Glyph &g = f->glyph(cp, px);
            if (g.tex)
            {
                if (g.tex != lastTex)
                {
                    tint(g.tex, c);
                    lastTex = g.tex;
                }
                const SDL_FRect dst{std::round(penX + g.xoff) / m_scale, (baseY + g.yoff) / m_scale, g.w / m_scale, g.h / m_scale};
                SDL_RenderTexture(m_r, g.tex, &g.src, &dst);
            }
            penX += g.advance;
            prev = cp;
        }
    }

    std::string Gfx::ellipsize(FontWeight w, float size, std::string_view s, float maxW, bool middle)
    {
        if (textWidth(w, size, s) <= maxW)
        {
            return std::string(s);
        }
        const std::string ell = "…";
        if (middle)
        {
            const auto cps = utf8Decode(s);
            size_t keep = cps.size();
            while (keep > 2)
            {
                --keep;
                const size_t head = (keep + 1) / 2, tail = keep / 2;
                std::string out;
                for (size_t i = 0; i < head; ++i)
                {
                    out += utf8Encode(cps[i]);
                }
                out += ell;
                for (size_t i = cps.size() - tail; i < cps.size(); ++i)
                {
                    out += utf8Encode(cps[i]);
                }
                if (textWidth(w, size, out) <= maxW)
                {
                    return out;
                }
            }
            return ell;
        }
        std::string cur(s);
        while (!cur.empty())
        {
            cur.erase(utf8PrevBoundary(cur, cur.size()));
            if (textWidth(w, size, cur + ell) <= maxW)
            {
                return trim(cur) + ell;
            }
        }
        return ell;
    }

    void Gfx::textIn(FontWeight w, float size, const Rect &r, std::string_view s, Color c, int align, bool middleEllipsis)
    {
        const std::string t = ellipsize(w, size, s, r.w, middleEllipsis);
        const float tw = textWidth(w, size, t);
        const float x = align == 1 ? r.x + (r.w - tw) / 2 : align == 2 ? r.right() - tw : r.x;
        text(w, size, x, r.y + (r.h - lineHeight(size)) / 2, t, c);
    }

    std::vector<std::string> Gfx::wrap(FontWeight w, float size, std::string_view s, float maxW)
    {
        std::vector<std::string> lines;
        for (const std::string &para : split(s, '\n', false))
        {
            std::string line;
            for (const std::string &word : split(para, ' '))
            {
                const std::string candidate = line.empty() ? word : line + " " + word;
                if (!line.empty() && textWidth(w, size, candidate) > maxW)
                {
                    lines.push_back(line);
                    line = word;
                }
                else
                {
                    line = candidate;
                }
            }
            lines.push_back(line);
        }
        return lines;
    }

    float Gfx::textBlock(FontWeight w, float size, const Rect &r, std::string_view s, Color c, int align)
    {
        float y = r.y;
        for (const auto &l : wrap(w, size, s, r.w))
        {
            const float tw = textWidth(w, size, l);
            const float x = align == 1 ? r.x + (r.w - tw) / 2 : align == 2 ? r.right() - tw : r.x;
            text(w, size, x, y, l, c);
            y += lineHeight(size);
        }
        return y - r.y;
    }

    SDL_Surface *createAppIconSurface(int px)
    {
        if (px <= 0)
        {
            return nullptr;
        }
        const Asset a = asset("icons/app.svg");
        if (!a)
        {
            return nullptr;
        }
        std::string svg(a.view()); // nanosvg parses in place
        NSVGimage *img = nsvgParse(svg.data(), "px", 96);
        if (!img)
        {
            return nullptr;
        }
        NSVGrasterizer *rast = nsvgCreateRasterizer();
        if (!rast)
        {
            nsvgDelete(img);
            return nullptr;
        }
        std::vector<uint8_t> rgba(size_t(px) * px * 4, 0);
        const float sc = px / std::max(img->width, img->height);
        nsvgRasterize(rast, img, 0, 0, sc, rgba.data(), px, px, px * 4);
        nsvgDeleteRasterizer(rast);
        nsvgDelete(img);
        SDL_Surface *surface = SDL_CreateSurface(px, px, SDL_PIXELFORMAT_RGBA32);
        if (!surface)
        {
            return nullptr;
        }
        if (surface->pitch == px * 4)
        {
            std::memcpy(surface->pixels, rgba.data(), rgba.size());
        }
        else
        {
            for (int y = 0; y < px; ++y)
            {
                std::memcpy(static_cast<uint8_t *>(surface->pixels) + size_t(y) * surface->pitch, rgba.data() + size_t(y) * px * 4, size_t(px) * 4);
            }
        }
        return surface;
    }

    SDL_Texture *Gfx::svgTexture(std::string_view name, int px, bool white)
    {
        const std::string key = std::string(name) + "@" + std::to_string(px) + (white ? "w" : "c");
        auto it = m_icons.find(key);
        if (it != m_icons.end())
        {
            return it->second;
        }
        SDL_Texture *t = nullptr;
        const Asset a = asset("icons/" + std::string(name) + ".svg");
        if (a)
        {
            std::string svg(a.view()); // nanosvg parses in place
            if (NSVGimage *img = nsvgParse(svg.data(), "px", 96))
            {
                NSVGrasterizer *rast = nsvgCreateRasterizer();
                std::vector<uint8_t> rgba(size_t(px) * px * 4, 0);
                const float sc = px / std::max(img->width, img->height);
                nsvgRasterize(rast, img, 0, 0, sc, rgba.data(), px, px, px * 4);
                if (white) // monochrome glyph: alpha = coverage, tinted at draw time
                {
                    for (size_t i = 0; i < rgba.size(); i += 4)
                        rgba[i] = rgba[i + 1] = rgba[i + 2] = 255;
                }
                t = makeTexture(m_r, px, px, rgba);
                nsvgDeleteRasterizer(rast);
                nsvgDelete(img);
            }
        }
        m_icons[key] = t;
        return t;
    }

    void Gfx::icon(std::string_view name, const Rect &r, Color c)
    {
        const int px = std::max(1, int(std::lround(std::min(r.w, r.h) * m_scale)));
        SDL_Texture *t = svgTexture(name, px, true);
        if (!t)
        {
            return;
        }
        tint(t, c);
        const float s = px / m_scale;
        const SDL_FRect dst{std::round((r.cx() - s / 2) * m_scale) / m_scale, std::round((r.cy() - s / 2) * m_scale) / m_scale, s, s};
        SDL_RenderTexture(m_r, t, nullptr, &dst);
    }

    void Gfx::svg(std::string_view name, const Rect &r)
    {
        const int px = std::max(1, int(std::lround(std::min(r.w, r.h) * m_scale)));
        SDL_Texture *t = svgTexture(name, px, false);
        if (!t)
        {
            return;
        }
        SDL_SetTextureColorMod(t, 255, 255, 255);
        SDL_SetTextureAlphaMod(t, 255);
        const float s = px / m_scale;
        const SDL_FRect dst{r.cx() - s / 2, r.cy() - s / 2, s, s};
        SDL_RenderTexture(m_r, t, nullptr, &dst);
    }

    void Gfx::image(SDL_Texture *tex, const Rect &dst, bool cover, float radius, Color bg, float opacity)
    {
        if (!tex || dst.empty())
        {
            return;
        }
        float tw, th;
        SDL_GetTextureSize(tex, &tw, &th);
        SDL_SetTextureColorMod(tex, 255, 255, 255);
        SDL_SetTextureAlphaMod(tex, uint8_t(255 * std::clamp(opacity, 0.f, 1.f)));
        SDL_FRect src{0, 0, tw, th}, out{dst.x, dst.y, dst.w, dst.h};
        const float ta = tw / th, da = dst.w / dst.h;
        if (cover)
        {
            if (ta > da)
            {
                src.w = th * da;
                src.x = (tw - src.w) / 2;
            }
            else
            {
                src.h = tw / da;
                src.y = (th - src.h) / 2;
            }
        }
        else
        {
            if (ta > da)
            {
                out.h = dst.w / ta;
                out.y = dst.y + (dst.h - out.h) / 2;
            }
            else
            {
                out.w = dst.h * ta;
                out.x = dst.x + (dst.w - out.w) / 2;
            }
        }
        SDL_RenderTexture(m_r, tex, &src, &out);
        if (radius > 0 && bg.a > 0) // mask the corners with the background color
        {
            drawCorners({out.x, out.y, out.w, out.h}, radius, bg, 0, true);
        }
    }

    void Gfx::imageExact(SDL_Texture *tex, const Rect &dst, float opacity)
    {
        if (!tex)
        {
            return;
        }
        SDL_SetTextureColorMod(tex, 255, 255, 255);
        SDL_SetTextureAlphaMod(tex, uint8_t(255 * std::clamp(opacity, 0.f, 1.f)));
        const SDL_FRect out{dst.x, dst.y, dst.w, dst.h};
        SDL_RenderTexture(m_r, tex, nullptr, &out);
    }

    void Gfx::pushClip(const Rect &r)
    {
        Rect c = m_clips.empty() ? r : m_clips.back().intersect(r);
        m_clips.push_back(c);
        const SDL_Rect pr{int(std::floor(c.x * m_scale)), int(std::floor(c.y * m_scale)), int(std::ceil(c.w * m_scale)), int(std::ceil(c.h * m_scale))};
        SDL_SetRenderScale(m_r, 1, 1); // clip rect is in output pixels
        SDL_SetRenderClipRect(m_r, &pr);
        SDL_SetRenderScale(m_r, m_scale, m_scale);
    }

    void Gfx::popClip()
    {
        if (!m_clips.empty())
        {
            m_clips.pop_back();
        }
        if (m_clips.empty())
        {
            SDL_SetRenderClipRect(m_r, nullptr);
        }
        else
        {
            const Rect &c = m_clips.back();
            const SDL_Rect pr{int(std::floor(c.x * m_scale)), int(std::floor(c.y * m_scale)), int(std::ceil(c.w * m_scale)), int(std::ceil(c.h * m_scale))};
            SDL_SetRenderScale(m_r, 1, 1);
            SDL_SetRenderClipRect(m_r, &pr);
            SDL_SetRenderScale(m_r, m_scale, m_scale);
        }
    }

    Rect Gfx::clip() const
    {
        return m_clips.empty() ? Rect{-1e6f, -1e6f, 2e6f, 2e6f} : m_clips.back();
    }
}
