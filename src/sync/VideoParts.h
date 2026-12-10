#pragma once

#include "db/Database.h"
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace cg
{
    constexpr int64_t kVideoPartSize = 190 * 1024 * 1024;
    std::vector<MediaPart> splitFileParts(const std::string &imageId, const std::string &path, int64_t partSize = kVideoPartSize);
    bool extractFilePart(const std::string &source, int64_t offset, int64_t size, const std::string &destination);
    std::string sha256FileRange(const std::string &path, int64_t offset, int64_t size);
    bool validPartLayout(const std::vector<MediaPart> &parts, int64_t totalSize); // ordered, contiguous from 0, exactly totalSize bytes

    // downloads one part into piecePath; returns an error text, or empty on success
    using FetchPart = std::function<std::string(const MediaPart &part, const std::string &piecePath)>;
    // Rebuilds a file from its parts in order. Every part is checked (size, SHA-256) before it is appended and the whole
    // result (size, SHA-256) before it replaces outPath. Returns an error text, or empty on success; nothing is left
    // behind on failure or when cancelled() turns true.
    std::string assembleParts(const std::vector<MediaPart> &parts, int64_t totalSize, const std::string &sha256, const std::string &outPath, const FetchPart &fetch, const std::function<bool()> &cancelled);
}
