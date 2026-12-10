#include "media/Image.h"
#include "core/Util.h"
#include <stb_image.h>
#include <stb_image_write.h>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace cg
{
    namespace
    {
        uint16_t be16(const uint8_t *p)
        {
            return uint16_t(p[0] << 8 | p[1]);
        }

        uint32_t be32(const uint8_t *p)
        {
            return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
        }

        void writeCb(void *ctx, void *data, int size)
        {
            auto *out = static_cast<Bytes *>(ctx);
            const auto *p = static_cast<const uint8_t *>(data);
            out->insert(out->end(), p, p + size);
        }

        Bitmap applyOrientation(Bitmap src, int o)
        {
            if (o <= 1 || o > 8)
            {
                return src;
            }
            const bool swap = o >= 5;
            Bitmap dst;
            dst.w = swap ? src.h : src.w;
            dst.h = swap ? src.w : src.h;
            dst.rgba.resize(src.rgba.size());
            const auto *s = reinterpret_cast<const uint32_t *>(src.rgba.data());
            auto *d = reinterpret_cast<uint32_t *>(dst.rgba.data());
            for (int y = 0; y < src.h; ++y)
            {
                for (int x = 0; x < src.w; ++x)
                {
                    int dx = x, dy = y;
                    switch (o)
                    {
                        case 2: dx = src.w - 1 - x; break;
                        case 3:
                            dx = src.w - 1 - x;
                            dy = src.h - 1 - y;
                            break;
                        case 4: dy = src.h - 1 - y; break;
                        case 5:
                            dx = y;
                            dy = x;
                            break;
                        case 6:
                            dx = src.h - 1 - y;
                            dy = x;
                            break;
                        case 7:
                            dx = src.h - 1 - y;
                            dy = src.w - 1 - x;
                            break;
                        case 8:
                            dx = y;
                            dy = src.w - 1 - x;
                            break;
                    }
                    d[size_t(dy) * dst.w + dx] = s[size_t(y) * src.w + x];
                }
            }
            return dst;
        }

        std::string mimeFor(const std::string &suffix)
        {
            if (suffix == "jpg")
            {
                return "image/jpeg";
            }
            return "image/" + suffix;
        }
    }

    ImageFormat detectFormat(const Bytes &b)
    {
        if (b.size() >= 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF)
        {
            return ImageFormat::Jpeg;
        }
        if (b.size() >= 8 && std::memcmp(b.data(), "\x89PNG\r\n\x1a\n", 8) == 0)
        {
            return ImageFormat::Png;
        }
        if (b.size() >= 6 && (std::memcmp(b.data(), "GIF87a", 6) == 0 || std::memcmp(b.data(), "GIF89a", 6) == 0))
        {
            return ImageFormat::Gif;
        }
        if (b.size() >= 2 && b[0] == 'B' && b[1] == 'M')
        {
            return ImageFormat::Bmp;
        }
        if (b.size() >= 12 && std::memcmp(b.data(), "RIFF", 4) == 0 && std::memcmp(b.data() + 8, "WEBP", 4) == 0)
        {
            return ImageFormat::Webp;
        }
        int w, h, c;
        if (!b.empty() && stbi_info_from_memory(b.data(), int(b.size()), &w, &h, &c))
        {
            return ImageFormat::Other;
        }
        return ImageFormat::Unknown;
    }

    const char *formatSuffix(ImageFormat f)
    {
        switch (f)
        {
            case ImageFormat::Jpeg: return "jpg";
            case ImageFormat::Png: return "png";
            case ImageFormat::Gif: return "gif";
            case ImageFormat::Bmp: return "bmp";
            case ImageFormat::Webp: return "webp";
            case ImageFormat::Tga: return "tga";
            default: return "bin";
        }
    }

    int jpegOrientation(const Bytes &b)
    {
        if (detectFormat(b) != ImageFormat::Jpeg)
        {
            return 1;
        }
        size_t i = 2;
        while (i + 4 <= b.size() && b[i] == 0xFF)
        {
            const uint8_t marker = b[i + 1];
            if (marker == 0xDA || marker == 0xD9)
            {
                break;
            }
            const size_t len = be16(&b[i + 2]);
            if (marker == 0xE1 && len >= 16 && i + 2 + len <= b.size() && std::memcmp(&b[i + 4], "Exif\0\0", 6) == 0)
            {
                const uint8_t *t = &b[i + 10];
                const size_t tlen = len - 8;
                const bool le = t[0] == 'I';
                auto r16 = [&](size_t o) -> unsigned
                {
                    return o + 2 > tlen ? 0 : (le ? t[o] | t[o + 1] << 8 : be16(t + o));
                };
                auto r32 = [&](size_t o) -> uint32_t
                {
                    return o + 4 > tlen ? 0 : (le ? uint32_t(t[o]) | uint32_t(t[o + 1]) << 8 | uint32_t(t[o + 2]) << 16 | uint32_t(t[o + 3]) << 24 : be32(t + o));
                };
                const uint32_t ifd = r32(4);
                const unsigned n = r16(ifd);
                for (unsigned e = 0; e < n; ++e)
                {
                    const size_t off = ifd + 2 + e * 12;
                    if (r16(off) == 0x0112)
                    {
                        const unsigned v = r16(off + 8);
                        return v >= 1 && v <= 8 ? int(v) : 1;
                    }
                }
                return 1;
            }
            i += 2 + len;
        }
        return 1;
    }

    bool probeSize(const Bytes &b, int &w, int &h)
    {
        int c;
        if (b.empty() || !stbi_info_from_memory(b.data(), int(b.size()), &w, &h, &c))
        {
            return false;
        }
        if (jpegOrientation(b) >= 5)
        {
            std::swap(w, h);
        }
        return true;
    }

    Bitmap decodeImage(const Bytes &b, int maxSide)
    {
        Bitmap bmp;
        if (b.empty())
        {
            return bmp;
        }
        int w, h, c;
        stbi_uc *px = stbi_load_from_memory(b.data(), int(b.size()), &w, &h, &c, 4);
        if (!px)
        {
            return bmp;
        }
        bmp.w = w;
        bmp.h = h;
        bmp.rgba.assign(px, px + size_t(w) * h * 4);
        stbi_image_free(px);
        if (maxSide > 0 && std::max(w, h) > maxSide) // shrink before rotating: cheaper
        {
            bmp = fitInside(bmp, maxSide);
        }
        return applyOrientation(std::move(bmp), jpegOrientation(b));
    }

    Bitmap resizeImage(const Bitmap &src, int w, int h)
    {
        Bitmap dst;
        if (!src.valid() || w <= 0 || h <= 0)
        {
            return dst;
        }
        dst.w = w;
        dst.h = h;
        dst.rgba.resize(size_t(w) * h * 4);
        const double sx = double(src.w) / w, sy = double(src.h) / h;
        if (sx >= 1.0 && sy >= 1.0)
        {
            // area averaging (box filter over the exact source footprint), premultiplied by alpha
            for (int y = 0; y < h; ++y)
            {
                const double y0 = y * sy, y1 = y0 + sy;
                for (int x = 0; x < w; ++x)
                {
                    const double x0 = x * sx, x1 = x0 + sx;
                    double acc[4] = {0, 0, 0, 0}, wsum = 0;
                    for (int yy = int(y0); yy < std::min(src.h, int(std::ceil(y1))); ++yy)
                    {
                        const double wy = std::min(y1, yy + 1.0) - std::max(y0, double(yy));
                        for (int xx = int(x0); xx < std::min(src.w, int(std::ceil(x1))); ++xx)
                        {
                            const double wx = std::min(x1, xx + 1.0) - std::max(x0, double(xx));
                            const uint8_t *p = &src.rgba[(size_t(yy) * src.w + xx) * 4];
                            const double wgt = wx * wy, a = p[3] / 255.0;
                            acc[0] += p[0] * a * wgt;
                            acc[1] += p[1] * a * wgt;
                            acc[2] += p[2] * a * wgt;
                            acc[3] += a * wgt;
                            wsum += wgt;
                        }
                    }
                    uint8_t *o = &dst.rgba[(size_t(y) * w + x) * 4];
                    const double a = wsum > 0 ? acc[3] / wsum : 0;
                    for (int k = 0; k < 3; ++k)
                    {
                        o[k] = acc[3] > 0 ? uint8_t(std::clamp(acc[k] / acc[3] + 0.5, 0.0, 255.0)) : 0;
                    }
                    o[3] = uint8_t(std::clamp(a * 255.0 + 0.5, 0.0, 255.0));
                }
            }
        }
        else
        {
            // bilinear (upscaling is rare: tiny originals in the viewer)
            for (int y = 0; y < h; ++y)
            {
                const double fy = std::clamp((y + 0.5) * sy - 0.5, 0.0, double(src.h - 1));
                const int y0 = int(fy), y1 = std::min(y0 + 1, src.h - 1);
                const double ty = fy - y0;
                for (int x = 0; x < w; ++x)
                {
                    const double fx = std::clamp((x + 0.5) * sx - 0.5, 0.0, double(src.w - 1));
                    const int x0 = int(fx), x1 = std::min(x0 + 1, src.w - 1);
                    const double tx = fx - x0;
                    for (int k = 0; k < 4; ++k)
                    {
                        auto at = [&](int xx, int yy)
                        {
                            return double(src.rgba[(size_t(yy) * src.w + xx) * 4 + k]);
                        };
                        const double v = (at(x0, y0) * (1 - tx) + at(x1, y0) * tx) * (1 - ty) + (at(x0, y1) * (1 - tx) + at(x1, y1) * tx) * ty;
                        dst.rgba[(size_t(y) * w + x) * 4 + k] = uint8_t(std::clamp(v + 0.5, 0.0, 255.0));
                    }
                }
            }
        }
        return dst;
    }

    Bitmap fitInside(const Bitmap &src, int maxSide)
    {
        if (!src.valid() || std::max(src.w, src.h) <= maxSide)
        {
            return src;
        }
        const double s = double(maxSide) / std::max(src.w, src.h);
        return resizeImage(src, std::max(1, int(std::lround(src.w * s))), std::max(1, int(std::lround(src.h * s))));
    }

    bool hasTransparency(const Bitmap &bmp)
    {
        for (size_t i = 3; i < bmp.rgba.size(); i += 4)
        {
            if (bmp.rgba[i] != 255)
            {
                return true;
            }
        }
        return false;
    }

    Bytes encodeJpeg(const Bitmap &bmp, int quality)
    {
        Bytes out;
        if (!bmp.valid())
        {
            return out;
        }
        std::vector<uint8_t> rgb(size_t(bmp.w) * bmp.h * 3);
        for (size_t i = 0, n = size_t(bmp.w) * bmp.h; i < n; ++i)
        {
            const uint8_t *p = &bmp.rgba[i * 4];
            const unsigned a = p[3];
            for (int k = 0; k < 3; ++k)
            {
                rgb[i * 3 + k] = uint8_t((p[k] * a + 255 * (255 - a) + 127) / 255);
            }
        }
        stbi_write_jpg_to_func(writeCb, &out, bmp.w, bmp.h, 3, rgb.data(), std::clamp(quality, 1, 100));
        return out;
    }

    Bytes encodePng(const Bitmap &bmp)
    {
        Bytes out;
        if (bmp.valid())
        {
            stbi_write_png_to_func(writeCb, &out, bmp.w, bmp.h, 4, bmp.rgba.data(), bmp.w * 4);
        }
        return out;
    }

    Bytes stripJpegMetadata(const Bytes &in)
    {
        if (detectFormat(in) != ImageFormat::Jpeg)
        {
            return {};
        }
        Bytes out(in.begin(), in.begin() + 2);
        size_t i = 2;
        while (i + 4 <= in.size())
        {
            if (in[i] != 0xFF)
            {
                return {};
            }
            const uint8_t marker = in[i + 1];
            if (marker == 0xFF)
            {
                ++i;
                continue;
            }
            if (marker == 0xDA || marker == 0xD9)
            {
                out.insert(out.end(), in.begin() + long(i), in.end());
                return out;
            }
            if ((marker >= 0xD0 && marker <= 0xD7) || marker == 0x01)
            {
                out.insert(out.end(), in.begin() + long(i), in.begin() + long(i) + 2);
                i += 2;
                continue;
            }
            const size_t len = be16(&in[i + 2]);
            if (len < 2 || i + 2 + len > in.size())
            {
                return {};
            }
            if (!(marker == 0xE1 || marker == 0xED || marker == 0xFE))
            {
                out.insert(out.end(), in.begin() + long(i), in.begin() + long(i + 2 + len));
            }
            i += 2 + len;
        }
        return {};
    }

    Bytes stripPngMetadata(const Bytes &in)
    {
        if (detectFormat(in) != ImageFormat::Png)
        {
            return {};
        }
        Bytes out(in.begin(), in.begin() + 8);
        size_t i = 8;
        while (i + 12 <= in.size())
        {
            const uint32_t len = be32(&in[i]);
            const std::string type(reinterpret_cast<const char *>(&in[i + 4]), 4);
            const size_t total = 12 + size_t(len);
            if (i + total > in.size())
            {
                return {};
            }
            if (!(type == "eXIf" || type == "tEXt" || type == "zTXt" || type == "iTXt" || type == "tIME"))
            {
                out.insert(out.end(), in.begin() + long(i), in.begin() + long(i + total));
            }
            i += total;
            if (type == "IEND")
            {
                return out;
            }
        }
        return {};
    }

    PreparedImage prepareImage(const std::string &sourcePath, const std::string &displayName, const std::string &stagingDir, const std::string &imageId, const ImportOptions &opts)
    {
        PreparedImage r;
        r.originalFilename = displayName.empty() ? fileName(sourcePath) : displayName;
        const auto original = readFile(sourcePath);
        if (!original)
        {
            r.error = "Cannot open file";
            return r;
        }
        const ImageFormat fmt = detectFormat(*original);
        if (fmt == ImageFormat::Unknown || fmt == ImageFormat::Webp)
        {
            r.error = fmt == ImageFormat::Webp ? "WebP is not supported yet" : "Not a supported image";
            return r;
        }
        const int orientation = jpegOrientation(*original);
        const bool native = fmt == ImageFormat::Jpeg || fmt == ImageFormat::Png || fmt == ImageFormat::Gif;

        Bytes bytes;
        std::string suffix = formatSuffix(fmt);
        if (native && int64_t(original->size()) <= opts.maxBytes && !(fmt == ImageFormat::Jpeg && orientation > 1 && opts.stripMetadata))
        {
            bytes = *original;
            if (opts.stripMetadata)
            {
                Bytes stripped = fmt == ImageFormat::Jpeg ? stripJpegMetadata(*original) : fmt == ImageFormat::Png ? stripPngMetadata(*original) : *original;
                if (!stripped.empty())
                {
                    bytes = std::move(stripped);
                }
            }
        }
        if (bytes.empty())
        {
            Bitmap bmp = decodeImage(*original);
            if (!bmp.valid())
            {
                r.error = std::string("Cannot decode image: ") + (stbi_failure_reason() ? stbi_failure_reason() : "?");
                return r;
            }
            r.converted = true;
            const bool alpha = fmt != ImageFormat::Jpeg && hasTransparency(bmp);
            suffix = alpha ? "png" : "jpg";
            bytes = alpha ? encodePng(bmp) : encodeJpeg(bmp, 92);
            for (int attempt = 0; attempt < 8 && int64_t(bytes.size()) > opts.maxBytes; ++attempt)
            {
                const double s = std::sqrt(double(opts.maxBytes) / double(bytes.size())) * 0.92;
                bmp = resizeImage(bmp, std::max(1, int(bmp.w * s)), std::max(1, int(bmp.h * s)));
                bytes = alpha ? encodePng(bmp) : encodeJpeg(bmp, 90);
            }
            if (bytes.empty() || int64_t(bytes.size()) > opts.maxBytes)
            {
                r.error = "Could not shrink the image below the hosts' size limit";
                return r;
            }
        }
        makeDirs(stagingDir);
        r.stagedPath = joinPath(stagingDir, imageId + "." + suffix);
        if (!writeFileAtomic(r.stagedPath, bytes))
        {
            r.error = "Cannot write to " + stagingDir;
            return r;
        }
        syncFile(r.stagedPath); // on the import worker: keeps a big import from flooding the disk cache
        probeSize(bytes, r.width, r.height);
        r.sizeBytes = int64_t(bytes.size());
        r.sha256 = sha256Hex(bytes);
        r.mime = mimeFor(suffix);
        r.ok = true;
        return r;
    }

    PreparedImage compressToFit(const std::string &srcPath, int64_t maxBytes, const std::string &outPath)
    {
        PreparedImage r;
        r.originalFilename = fileName(srcPath);
        const auto src = readFile(srcPath);
        Bitmap bmp = src ? decodeImage(*src) : Bitmap();
        if (!bmp.valid())
        {
            r.error = "Cannot decode image";
            return r;
        }
        const bool keepPng = src && detectFormat(*src) == ImageFormat::Png && hasTransparency(bmp);
        Bytes best;
        auto searchQuality = [&](const Bitmap &im, int lo, int hi)
        {
            Bytes found;
            while (lo <= hi)
            {
                const int q = (lo + hi) / 2;
                Bytes b = encodeJpeg(im, q);
                if (!b.empty() && int64_t(b.size()) <= maxBytes)
                {
                    found = std::move(b);
                    lo = q + 1;
                }
                else
                {
                    hi = q - 1;
                }
            }
            return found;
        };
        if (keepPng)
        {
            for (int i = 0; i < 10 && best.empty(); ++i)
            {
                Bytes b = encodePng(bmp);
                if (int64_t(b.size()) <= maxBytes)
                {
                    best = std::move(b);
                    break;
                }
                const double s = std::sqrt(double(maxBytes) / double(b.size())) * 0.95;
                bmp = resizeImage(bmp, std::max(1, int(bmp.w * s)), std::max(1, int(bmp.h * s)));
            }
        }
        else
        {
            best = searchQuality(bmp, 60, 97); // full resolution, quality only
            for (int i = 0; i < 8 && best.empty(); ++i)
            {
                const Bytes probe = encodeJpeg(bmp, 80);
                const double s = std::sqrt(double(maxBytes) / double(probe.size())) * 0.97;
                bmp = resizeImage(bmp, std::max(1, int(bmp.w * s)), std::max(1, int(bmp.h * s)));
                best = searchQuality(bmp, 75, 92);
            }
        }
        if (best.empty())
        {
            r.error = "Could not compress the image below " + std::to_string(maxBytes) + " bytes";
            return r;
        }
        if (!writeFileAtomic(outPath, best))
        {
            r.error = "Cannot write " + outPath;
            return r;
        }
        syncFile(outPath);
        r.ok = true;
        r.converted = true;
        r.stagedPath = outPath;
        r.width = bmp.w;
        r.height = bmp.h;
        r.sizeBytes = int64_t(best.size());
        r.sha256 = sha256Hex(best);
        r.mime = keepPng ? "image/png" : "image/jpeg";
        return r;
    }
}
