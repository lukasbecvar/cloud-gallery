#pragma once

#include "core/Types.h"
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace cg
{
    std::string toLower(std::string s);
    bool startsWith(std::string_view s, std::string_view prefix);
    bool endsWith(std::string_view s, std::string_view suffix);
    bool containsI(std::string_view hay, std::string_view needle);
    std::string trim(std::string_view s);
    std::vector<std::string> split(std::string_view s, char sep, bool skipEmpty = true);
    std::string join(const std::vector<std::string> &parts, std::string_view sep);
    std::string replaceAll(std::string s, std::string_view from, std::string_view to);
    std::string htmlUnescape(std::string_view s);
    std::string formatSize(int64_t bytes);
    std::string formatDateTime(int64_t msSinceEpoch);
    std::string urlHost(std::string_view url);
    std::string urlPath(std::string_view url);
    std::string percentDecode(std::string_view s);
    int naturalCompare(std::string_view a, std::string_view b);
    std::vector<uint32_t> utf8Decode(std::string_view s);
    std::string utf8Encode(uint32_t cp);
    size_t utf8PrevBoundary(std::string_view s, size_t pos);
    size_t utf8NextBoundary(std::string_view s, size_t pos);
    std::string newUuid();
    std::string sha256Hex(const uint8_t *data, size_t size);
    bool fileExists(const std::string &path);
    int64_t fileSize(const std::string &path);
    bool removeFile(const std::string &path);
    bool copyFile(const std::string &from, const std::string &to);
    // Writes a file's data to the disk now (fdatasync; nothing on Windows). Background writers of big data call it,
    // so the system does not pile up gigabytes of unwritten data that every later fsync (SQLite) must wait for.
    void syncFile(const std::string &path);
    bool makeDirs(const std::string &path);
    std::string fileName(std::string_view path);
    std::string fileSuffix(std::string_view path);
    std::string fileBaseName(std::string_view path);
    std::string joinPath(std::string_view a, std::string_view b);
    std::string parentDir(std::string_view path);
    int64_t nowMs();
    // paths are UTF-8 strings everywhere in the app; std::filesystem would read a narrow string as the ANSI code page on Windows
    std::filesystem::path u8path(std::string_view utf8);
    std::string pathToUtf8(const std::filesystem::path &p);
    std::FILE *openFile(const std::string &utf8Path, const char *mode);
    std::optional<Bytes> readFile(const std::string &path);
    bool writeFileAtomic(const std::string &path, const void *data, size_t size, bool ownerOnly = false);

    inline std::string sha256Hex(const Bytes &b)
    {
        return sha256Hex(b.data(), b.size());
    }
    
    inline std::string sha256Hex(const std::string &s)
    {
        return sha256Hex(reinterpret_cast<const uint8_t *>(s.data()), s.size());
    }
    
    inline bool writeFileAtomic(const std::string &path, const Bytes &b, bool ownerOnly = false)
    {
        return writeFileAtomic(path, b.data(), b.size(), ownerOnly);
    }
}
