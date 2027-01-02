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
	Bytes readFileRange(const std::string &path, int64_t offset, int64_t size); // empty on failure
	bool extractFilePart(const std::string &source, int64_t offset, int64_t size, const std::string &destination);
	std::string sha256FileRange(const std::string &path, int64_t offset, int64_t size);
	bool appendPartMarker(const std::string &path); // unique upload: marker after the part bytes, range reads never reach it
	bool stripPartMarker(const std::string &path, int64_t size);
	bool validPartLayout(const std::vector<MediaPart> &parts, int64_t totalSize);
	using FetchPart = std::function<std::string(const MediaPart &part, const std::string &piecePath)>;
	std::string assembleParts(const std::vector<MediaPart> &parts, int64_t totalSize, const std::string &sha256, const std::string &outPath, const FetchPart &fetch, const std::function<bool()> &cancelled);
}
