#pragma once

#include "db/Database.h"
#include <cstdint>
#include <string>
#include <vector>

namespace cg
{
    constexpr int64_t kVideoPartSize = 190 * 1024 * 1024;
    std::vector<MediaPart> splitFileParts(const std::string &imageId, const std::string &path, int64_t partSize = kVideoPartSize);
    bool extractFilePart(const std::string &source, int64_t offset, int64_t size, const std::string &destination);
    std::string sha256FileRange(const std::string &path, int64_t offset, int64_t size);
}
