#include "sync/VideoParts.h"
#include "core/Util.h"
#include <mbedtls/sha256.h>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <vector>

namespace cg
{
    namespace
    {
        constexpr size_t kBufferSize = 1024 * 1024;
        bool readRange(std::ifstream &in, std::vector<uint8_t> &buf, size_t wanted)
        {
            in.read(reinterpret_cast<char *>(buf.data()), std::streamsize(wanted));
            return in.good() || in.gcount() == std::streamsize(wanted);
        }
    }

    std::string sha256FileRange(const std::string &path, int64_t offset, int64_t size)
    {
        if (offset < 0 || size < 0)
        {
            return {};
        }
        std::ifstream in(u8path(path), std::ios::binary);
        if (!in)
        {
            return {};
        }
        in.seekg(offset, std::ios::beg);
        if (!in)
        {
            return {};
        }

        mbedtls_sha256_context ctx;
        mbedtls_sha256_init(&ctx);
        if (mbedtls_sha256_starts(&ctx, 0) != 0)
        {
            mbedtls_sha256_free(&ctx);
            return {};
        }

        std::vector<uint8_t> buf(kBufferSize);
        int64_t left = size;
        while (left > 0)
        {
            const size_t wanted = size_t(std::min<int64_t>(left, int64_t(buf.size())));
            if (!readRange(in, buf, wanted))
            {
                mbedtls_sha256_free(&ctx);
                return {};
            }
            if (mbedtls_sha256_update(&ctx, buf.data(), wanted) != 0)
            {
                mbedtls_sha256_free(&ctx);
                return {};
            }
            left -= int64_t(wanted);
        }

        uint8_t digest[32];
        if (mbedtls_sha256_finish(&ctx, digest) != 0)
        {
            mbedtls_sha256_free(&ctx);
            return {};
        }
        mbedtls_sha256_free(&ctx);

        static const char hex[] = "0123456789abcdef";
        std::string out(64, '0');
        for (size_t i = 0; i < sizeof digest; ++i)
        {
            out[i * 2] = hex[digest[i] >> 4];
            out[i * 2 + 1] = hex[digest[i] & 15];
        }
        return out;
    }

    std::vector<MediaPart> splitFileParts(const std::string &imageId, const std::string &path, int64_t partSize)
    {
        if (partSize <= 0)
        {
            return {};
        }
        const int64_t total = fileSize(path);
        if (total < 0)
        {
            return {};
        }
        if (total == 0)
        {
            return {};
        }

        std::vector<MediaPart> parts;
        int64_t offset = 0;
        int partIndex = 0;
        while (offset < total)
        {
            const int64_t size = std::min(partSize, total - offset);
            MediaPart p;
            p.id = newUuid();
            p.imageId = imageId;
            p.partIndex = partIndex++;
            p.offsetBytes = offset;
            p.sizeBytes = size;
            p.sha256 = sha256FileRange(path, offset, size);
            if (p.sha256.empty())
            {
                return {};
            }
            parts.push_back(std::move(p));
            offset += size;
        }
        return parts;
    }

    bool extractFilePart(const std::string &source, int64_t offset, int64_t size, const std::string &destination)
    {
        if (offset < 0 || size < 0)
        {
            return false;
        }
        std::ifstream in(u8path(source), std::ios::binary);
        if (!in)
        {
            return false;
        }
        in.seekg(offset, std::ios::beg);
        if (!in)
        {
            return false;
        }
        std::ofstream out(u8path(destination), std::ios::binary | std::ios::trunc);
        if (!out)
        {
            return false;
        }

        std::vector<uint8_t> buf(kBufferSize);
        int64_t left = size;
        while (left > 0)
        {
            const size_t wanted = size_t(std::min<int64_t>(left, int64_t(buf.size())));
            if (!readRange(in, buf, wanted))
            {
                return false;
            }
            out.write(reinterpret_cast<const char *>(buf.data()), std::streamsize(wanted));
            if (!out)
            {
                return false;
            }
            left -= int64_t(wanted);
        }
        out.close();
        return bool(out);
    }

    bool validPartLayout(const std::vector<MediaPart> &parts, int64_t totalSize)
    {
        int64_t offset = 0;
        for (size_t i = 0; i < parts.size(); ++i)
        {
            const MediaPart &p = parts[i];
            if (p.partIndex != int(i) || p.offsetBytes != offset || p.sizeBytes <= 0 || p.sha256.empty())
            {
                return false;
            }
            offset += p.sizeBytes;
        }
        return !parts.empty() && offset == totalSize;
    }

    std::string assembleParts(const std::vector<MediaPart> &parts, int64_t totalSize, const std::string &sha256, const std::string &outPath, const FetchPart &fetch, const std::function<bool()> &cancelled)
    {
        auto stop = [&] { return cancelled && cancelled(); };
        if (!validPartLayout(parts, totalSize))
        {
            return "the video parts do not cover the file in order (damaged library entry)";
        }
        const std::string tmp = outPath + ".tmp-" + newUuid().substr(0, 8);
        std::string failure;
        {
            std::ofstream out(u8path(tmp), std::ios::binary | std::ios::trunc);
            if (!out)
            {
                return "cannot create " + tmp;
            }
            std::vector<char> buf(kBufferSize);
            for (const MediaPart &part : parts)
            {
                if (stop())
                {
                    break;
                }
                const std::string piece = tmp + ".part" + std::to_string(part.partIndex);
                failure = fetch(part, piece);
                const std::string label = "video part " + std::to_string(part.partIndex + 1);
                if (failure.empty() && !stop())
                {
                    const int64_t size = fileSize(piece);
                    if (size != part.sizeBytes)
                    {
                        failure = label + " size mismatch: expected " + std::to_string(part.sizeBytes) + ", received " + std::to_string(size);
                    }
                    else if (sha256FileRange(piece, 0, size) != part.sha256)
                    {
                        failure = "SHA-256 mismatch in " + label;
                    }
                }
                if (failure.empty() && !stop())
                {
                    std::ifstream in(u8path(piece), std::ios::binary);
                    while (in)
                    {
                        in.read(buf.data(), std::streamsize(buf.size()));
                        if (in.gcount() > 0)
                        {
                            out.write(buf.data(), in.gcount());
                        }
                    }
                    if (in.bad() || !out)
                    {
                        failure = "cannot append " + label;
                    }
                }
                removeFile(piece);
                if (!failure.empty())
                {
                    break;
                }
            }
            out.close();
            if (failure.empty() && !out)
            {
                failure = "cannot finish writing the video";
            }
        }
        if (failure.empty() && !stop())
        {
            if (fileSize(tmp) != totalSize)
            {
                failure = "video size mismatch after joining the parts";
            }
            else if (sha256FileRange(tmp, 0, totalSize) != sha256)
            {
                failure = "SHA-256 mismatch of the joined video";
            }
        }
        if (failure.empty() && !stop())
        {
            std::error_code ec;
            std::filesystem::rename(u8path(tmp), u8path(outPath), ec);
            if (ec && !copyFile(tmp, outPath))
            {
                failure = "cannot move the verified video into place";
            }
        }
        removeFile(tmp);
        return stop() ? std::string() : failure;
    }
}
