#include "sync/VideoParts.h"
#include "core/Util.h"
#include <mbedtls/sha256.h>
#include <algorithm>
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
        std::ifstream in(path, std::ios::binary);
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
        std::ifstream in(source, std::ios::binary);
        if (!in)
        {
            return false;
        }
        in.seekg(offset, std::ios::beg);
        if (!in)
        {
            return false;
        }
        std::ofstream out(destination, std::ios::binary | std::ios::trunc);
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
}
