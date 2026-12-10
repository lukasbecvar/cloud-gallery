#include "core/Util.h"
#include <cstring>
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif
#include <SDL3/SDL.h>
#include <mbedtls/sha256.h>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <random>

namespace fs = std::filesystem;

namespace cg
{
    std::string toLower(std::string s)
    {
        for (char &c : s)
        {
            c = char(std::tolower(static_cast<unsigned char>(c)));
        }
        return s;
    }

    bool startsWith(std::string_view s, std::string_view p)
    {
        return s.substr(0, p.size()) == p;
    }

    bool endsWith(std::string_view s, std::string_view p)
    {
        return s.size() >= p.size() && s.substr(s.size() - p.size()) == p;
    }

    bool containsI(std::string_view hay, std::string_view needle)
    {
        if (needle.empty())
        {
            return true;
        }
        auto it = std::search(hay.begin(), hay.end(), needle.begin(), needle.end(), [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); });
        return it != hay.end();
    }

    std::string trim(std::string_view s)
    {
        size_t a = 0, b = s.size();
        while (a < b && std::isspace(static_cast<unsigned char>(s[a])))
        {
            ++a;
        }
        while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1])))
        {
            --b;
        }
        return std::string(s.substr(a, b - a));
    }

    std::vector<std::string> split(std::string_view s, char sep, bool skipEmpty)
    {
        std::vector<std::string> out;
        size_t start = 0;
        for (size_t i = 0; i <= s.size(); ++i)
        {
            if (i == s.size() || s[i] == sep)
            {
                if (!(skipEmpty && i == start))
                {
                    out.emplace_back(s.substr(start, i - start));
                }
                start = i + 1;
            }
        }
        return out;
    }

    std::string join(const std::vector<std::string> &parts, std::string_view sep)
    {
        std::string out;
        for (size_t i = 0; i < parts.size(); ++i)
        {
            if (i)
            {
                out += sep;
            }
            out += parts[i];
        }
        return out;
    }

    std::string replaceAll(std::string s, std::string_view from, std::string_view to)
    {
        if (from.empty())
        {
            return s;
        }
        size_t pos = 0;
        while ((pos = s.find(from, pos)) != std::string::npos)
        {
            s.replace(pos, from.size(), to);
            pos += to.size();
        }
        return s;
    }

    std::string htmlUnescape(std::string_view s)
    {
        std::string out;
        out.reserve(s.size());
        for (size_t i = 0; i < s.size(); ++i)
        {
            if (s[i] != '&')
            {
                out += s[i];
                continue;
            }
            size_t semi = s.find(';', i);
            if (semi == std::string_view::npos || semi - i > 10)
            {
                out += s[i];
                continue;
            }
            std::string_view ent = s.substr(i + 1, semi - i - 1);
            if (ent == "amp")
            {
                out += '&';
            }
            else if (ent == "lt")
            {
                out += '<';
            }
            else if (ent == "gt")
            {
                out += '>';
            }
            else if (ent == "quot")
            {
                out += '"';
            }
            else if (ent == "apos" || ent == "#39")
            {
                out += '\'';
            }
            else if (!ent.empty() && ent[0] == '#')
            {
                uint32_t cp = ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X') ? uint32_t(std::strtoul(std::string(ent.substr(2)).c_str(), nullptr, 16)) : uint32_t(std::strtoul(std::string(ent.substr(1)).c_str(), nullptr, 10));
                out += utf8Encode(cp);
            }
            else
            {
                out.append(s.substr(i, semi - i + 1));
            }
            i = semi;
        }
        return out;
    }

    std::string formatSize(int64_t bytes)
    {
        char buf[32];
        const double b = double(bytes);
        if (b < 1000)
        {
            std::snprintf(buf, sizeof buf, "%lld B", static_cast<long long>(bytes));
        }
        else if (b < 1e6)
        {
            std::snprintf(buf, sizeof buf, "%.1f KB", b / 1e3);
        }
        else if (b < 1e9)
        {
            std::snprintf(buf, sizeof buf, "%.1f MB", b / 1e6);
        }
        else
        {
            std::snprintf(buf, sizeof buf, "%.2f GB", b / 1e9);
        }
        return buf;
    }

    std::string formatDateTime(int64_t ms)
    {
        const std::time_t t = std::time_t(ms / 1000);
        std::tm tm{};
#ifdef _WIN32
        localtime_s(&tm, &t);
#else
        localtime_r(&t, &tm);
#endif
        char buf[64];
        std::strftime(buf, sizeof buf, "%d %b %Y %H:%M", &tm);
        return buf;
    }

    std::string urlHost(std::string_view url)
    {
        size_t p = url.find("://");
        if (p == std::string_view::npos)
        {
            return {};
        }
        url.remove_prefix(p + 3);
        size_t end = url.find_first_of("/?#:");
        return toLower(std::string(url.substr(0, end)));
    }

    std::string urlPath(std::string_view url)
    {
        size_t p = url.find("://");
        if (p != std::string_view::npos)
        {
            url.remove_prefix(p + 3);
        }
        size_t slash = url.find('/');
        if (slash == std::string_view::npos)
        {
            return "/";
        }
        url.remove_prefix(slash);
        size_t end = url.find_first_of("?#");
        return std::string(url.substr(0, end));
    }

    std::string percentDecode(std::string_view s)
    {
        std::string out;
        for (size_t i = 0; i < s.size(); ++i)
        {
            if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1])) && std::isxdigit(static_cast<unsigned char>(s[i + 2])))
            {
                out += char(std::stoi(std::string(s.substr(i + 1, 2)), nullptr, 16));
                i += 2;
            }
            else
            {
                out += s[i];
            }
        }
        return out;
    }

    int naturalCompare(std::string_view a, std::string_view b)
    {
        size_t i = 0, j = 0;
        while (i < a.size() && j < b.size())
        {
            const unsigned char ca = a[i], cb = b[j];
            if (std::isdigit(ca) && std::isdigit(cb))
            {
                size_t i2 = i, j2 = j;
                while (i2 < a.size() && std::isdigit(static_cast<unsigned char>(a[i2])))
                {
                    ++i2;
                }
                while (j2 < b.size() && std::isdigit(static_cast<unsigned char>(b[j2])))
                {
                    ++j2;
                }
                std::string_view na = a.substr(i, i2 - i), nb = b.substr(j, j2 - j);
                while (na.size() > 1 && na[0] == '0')
                {
                    na.remove_prefix(1);
                }
                while (nb.size() > 1 && nb[0] == '0')
                {
                    nb.remove_prefix(1);
                }
                if (na.size() != nb.size())
                {
                    return na.size() < nb.size() ? -1 : 1;
                }
                if (int c = na.compare(nb))
                {
                    return c;
                }
                i = i2;
                j = j2;
                continue;
            }
            const int la = std::tolower(ca), lb = std::tolower(cb);
            if (la != lb)
            {
                return la < lb ? -1 : 1;
            }
            ++i;
            ++j;
        }
        return (a.size() - i) < (b.size() - j) ? -1 : ((a.size() - i) > (b.size() - j) ? 1 : 0);
    }

    std::vector<uint32_t> utf8Decode(std::string_view s)
    {
        std::vector<uint32_t> out;
        out.reserve(s.size());
        for (size_t i = 0; i < s.size();)
        {
            const unsigned char c = s[i];
            uint32_t cp;
            int n;
            if (c < 0x80)
            {
                cp = c;
                n = 1;
            }
            else if ((c >> 5) == 6)
            {
                cp = c & 0x1f;
                n = 2;
            }
            else if ((c >> 4) == 14)
            {
                cp = c & 0x0f;
                n = 3;
            }
            else if ((c >> 3) == 30)
            {
                cp = c & 0x07;
                n = 4;
            }
            else
            {
                ++i;
                out.push_back(0xFFFD);
                continue;
            }
            if (i + n > s.size())
            {
                out.push_back(0xFFFD);
                break;
            }
            for (int k = 1; k < n; ++k)
            {
                cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3f);
            }
            out.push_back(cp);
            i += n;
        }
        return out;
    }

    std::string utf8Encode(uint32_t cp)
    {
        std::string out;
        if (cp < 0x80)
        {
            out += char(cp);
        }
        else if (cp < 0x800)
        {
            out += char(0xC0 | (cp >> 6));
            out += char(0x80 | (cp & 0x3F));
        }
        else if (cp < 0x10000)
        {
            out += char(0xE0 | (cp >> 12));
            out += char(0x80 | ((cp >> 6) & 0x3F));
            out += char(0x80 | (cp & 0x3F));
        }
        else
        {
            out += char(0xF0 | (cp >> 18));
            out += char(0x80 | ((cp >> 12) & 0x3F));
            out += char(0x80 | ((cp >> 6) & 0x3F));
            out += char(0x80 | (cp & 0x3F));
        }
        return out;
    }

    size_t utf8PrevBoundary(std::string_view s, size_t pos)
    {
        if (pos == 0)
        {
            return 0;
        }
        --pos;
        while (pos > 0 && (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80)
        {
            --pos;
        }
        return pos;
    }

    size_t utf8NextBoundary(std::string_view s, size_t pos)
    {
        if (pos >= s.size())
        {
            return s.size();
        }
        ++pos;
        while (pos < s.size() && (static_cast<unsigned char>(s[pos]) & 0xC0) == 0x80)
        {
            ++pos;
        }
        return pos;
    }

    std::string newUuid()
    {
        static thread_local std::mt19937_64 rng(std::random_device{}() ^ uint64_t(nowMs()));
        uint8_t b[16];
        for (int i = 0; i < 16; i += 8)
        {
            const uint64_t r = rng();
            for (int k = 0; k < 8; ++k)
            {
                b[i + k] = uint8_t(r >> (8 * k));
            }
        }
        b[6] = (b[6] & 0x0F) | 0x40; // version 4
        b[8] = (b[8] & 0x3F) | 0x80; // variant
        char out[37];
        std::snprintf(out, sizeof out, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
        return out;
    }

    std::string sha256Hex(const uint8_t *data, size_t size)
    {
        unsigned char digest[32];
        mbedtls_sha256(data, size, digest, 0);
        static const char *hex = "0123456789abcdef";
        std::string out(64, '0');
        for (int i = 0; i < 32; ++i)
        {
            out[2 * i] = hex[digest[i] >> 4];
            out[2 * i + 1] = hex[digest[i] & 15];
        }
        return out;
    }

    int64_t nowMs()
    {
        using namespace std::chrono;
        return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    }

    std::optional<Bytes> readFile(const std::string &path)
    {
        SDL_IOStream *io = SDL_IOFromFile(path.c_str(), "rb");
        if (!io)
        {
            return std::nullopt;
        }
        Bytes out;
        const Sint64 size = SDL_GetIOSize(io);
        if (size > 0)
        {
            out.reserve(size_t(size));
        }
        uint8_t buf[65536];
        for (;;)
        {
            const size_t n = SDL_ReadIO(io, buf, sizeof buf);
            if (n == 0)
            {
                break;
            }
            out.insert(out.end(), buf, buf + n);
        }
        const bool ok = SDL_GetIOStatus(io) == SDL_IO_STATUS_EOF || SDL_GetIOStatus(io) == SDL_IO_STATUS_READY;
        SDL_CloseIO(io);
        if (!ok)
        {
            return std::nullopt;
        }
        return out;
    }

    bool writeFileAtomic(const std::string &path, const void *data, size_t size, bool ownerOnly)
    {
        if (startsWith(path, "content:"))
        {
            SDL_IOStream *io = SDL_IOFromFile(path.c_str(), "wb");
            if (!io)
            {
                return false;
            }
            const bool ok = SDL_WriteIO(io, data, size) == size;
            return SDL_CloseIO(io) && ok;
        }
        const std::string tmp = path + ".tmp-" + newUuid().substr(0, 8);
        {
            SDL_IOStream *io = SDL_IOFromFile(tmp.c_str(), "wb");
            if (!io)
            {
                return false;
            }
            const bool ok = size == 0 || SDL_WriteIO(io, data, size) == size;
            if (!SDL_CloseIO(io) || !ok)
            {
                removeFile(tmp);
                return false;
            }
        }
        std::error_code ec;
        if (ownerOnly)
        {
            fs::permissions(u8path(tmp), fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace, ec);
        }
        fs::rename(u8path(tmp), u8path(path), ec);
        if (ec)
        {
            removeFile(tmp);
            return false;
        }
        return true;
    }

    bool fileExists(const std::string &path)
    {
        if (startsWith(path, "content:"))
        {
            SDL_IOStream *io = SDL_IOFromFile(path.c_str(), "rb");
            if (io)
            {
                SDL_CloseIO(io);
            }
            return io != nullptr;
        }
        std::error_code ec;
        return fs::is_regular_file(u8path(path), ec);
    }

    int64_t fileSize(const std::string &path)
    {
        std::error_code ec;
        const auto s = fs::file_size(u8path(path), ec);
        return ec ? -1 : int64_t(s);
    }

    bool removeFile(const std::string &path)
    {
        std::error_code ec;
        return fs::remove(u8path(path), ec);
    }

    bool copyFile(const std::string &from, const std::string &to)
    {
        std::error_code ec;
        fs::copy_file(u8path(from), u8path(to), fs::copy_options::overwrite_existing, ec);
        return !ec;
    }

    void syncFile(const std::string &path)
    {
#ifndef _WIN32
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd >= 0)
        {
            ::fdatasync(fd);
            ::close(fd);
        }
#else
        (void)path;
#endif
    }

    bool makeDirs(const std::string &path)
    {
        std::error_code ec;
        fs::create_directories(u8path(path), ec);
        return fs::is_directory(u8path(path), ec);
    }

    std::string fileName(std::string_view path)
    {
        const size_t p = path.find_last_of("/\\");
        return std::string(p == std::string_view::npos ? path : path.substr(p + 1));
    }

    std::string fileSuffix(std::string_view path)
    {
        const std::string name = fileName(path);
        const size_t dot = name.rfind('.');
        return dot == std::string::npos ? std::string() : toLower(name.substr(dot + 1));
    }

    std::string fileBaseName(std::string_view path)
    {
        const std::string name = fileName(path);
        const size_t dot = name.rfind('.');
        return dot == std::string::npos ? name : name.substr(0, dot);
    }

    std::string joinPath(std::string_view a, std::string_view b)
    {
        if (a.empty())
        {
            return std::string(b);
        }
        std::string out(a);
        if (out.back() != '/' && out.back() != '\\')
        {
            out += '/';
        }
        out += b;
        return out;
    }

    std::string parentDir(std::string_view path)
    {
        const size_t p = path.find_last_of("/\\");
        return p == std::string_view::npos ? std::string() : std::string(path.substr(0, p));
    }

    std::filesystem::path u8path(std::string_view utf8)
    {
        return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t *>(utf8.data()), utf8.size()));
    }

    std::string pathToUtf8(const std::filesystem::path &p)
    {
        const std::u8string s = p.u8string();
        return std::string(reinterpret_cast<const char *>(s.data()), s.size());
    }

    std::FILE *openFile(const std::string &utf8Path, const char *mode)
    {
#ifdef _WIN32
        const std::wstring wideMode(mode, mode + std::strlen(mode));
        return _wfopen(u8path(utf8Path).c_str(), wideMode.c_str());
#else
        return std::fopen(utf8Path.c_str(), mode);
#endif
    }
}
