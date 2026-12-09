// build helper: rasterizes assets/icons/app.svg into PNGs (Android launcher icons, AppImage) and a multi-size .ico
#define NANOSVG_IMPLEMENTATION
#define NANOSVGRAST_IMPLEMENTATION
#include <nanosvg.h>
#include <nanosvgrast.h>
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

static std::vector<unsigned char> render(const std::string &svgText, int px)
{
    std::string copy = svgText;
    NSVGimage *img = nsvgParse(copy.data(), "px", 96);
    std::vector<unsigned char> rgba(size_t(px) * px * 4, 0);
    NSVGrasterizer *r = nsvgCreateRasterizer();
    const float s = px / (img->width > img->height ? img->width : img->height);
    nsvgRasterize(r, img, 0, 0, s, rgba.data(), px, px, px * 4);
    nsvgDeleteRasterizer(r);
    nsvgDelete(img);
    return rgba;
}

static void appendBytes(std::vector<unsigned char> *out, const void *data, int size)
{
    const auto *p = static_cast<const unsigned char *>(data);
    out->insert(out->end(), p, p + size);
}

static void writeCb(void *ctx, void *data, int size)
{
    appendBytes(static_cast<std::vector<unsigned char> *>(ctx), data, size);
}

int main(int argc, char **argv)
{
    if (argc < 4)
    {
        std::fprintf(stderr, "usage: icongen <svg> png <size> <out> | <svg> ico <out>\n");
        return 2;
    }
    std::ifstream f(argv[1], std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string svg = ss.str();
    const std::string mode = argv[2];
    if (mode == "png" && argc >= 5)
    {
        const int px = std::atoi(argv[3]);
        const auto rgba = render(svg, px);
        return stbi_write_png(argv[4], px, px, 4, rgba.data(), px * 4) ? 0 : 1;
    }
    if (mode == "ico")
    {
        const int sizes[] = {16, 24, 32, 48, 64, 128, 256};
        const int n = int(sizeof sizes / sizeof sizes[0]);
        std::vector<std::vector<unsigned char>> pngs;
        for (int s : sizes)
        {
            std::vector<unsigned char> png;
            const auto rgba = render(svg, s);
            stbi_write_png_to_func(writeCb, &png, s, s, 4, rgba.data(), s * 4);
            pngs.push_back(png);
        }
        std::vector<unsigned char> out;
        auto u16 = [&](unsigned v)
        {
            out.push_back(v & 0xff);
            out.push_back(v >> 8);
        };
        auto u32 = [&](unsigned v)
        {
            for (int i = 0; i < 4; ++i)
                out.push_back((v >> (8 * i)) & 0xff);
        };
        u16(0);
        u16(1);
        u16(unsigned(n));
        unsigned offset = 6 + 16 * unsigned(n);
        for (int i = 0; i < n; ++i)
        {
            out.push_back(sizes[i] >= 256 ? 0 : sizes[i]);
            out.push_back(sizes[i] >= 256 ? 0 : sizes[i]);
            out.push_back(0);
            out.push_back(0);
            u16(1);
            u16(32);
            u32(unsigned(pngs[i].size()));
            u32(offset);
            offset += unsigned(pngs[i].size());
        }
        for (const auto &p : pngs)
            out.insert(out.end(), p.begin(), p.end());
        std::ofstream o(argv[3], std::ios::binary);
        o.write(reinterpret_cast<const char *>(out.data()), std::streamsize(out.size()));
        return o ? 0 : 1;
    }
    return 2;
}
