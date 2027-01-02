#pragma once

#include "core/Types.h"
#include <string>

namespace cg
{
	// 256-bit key as hex, empty when the system has no randomness
	std::string newPhotoKey();
	bool encryptPhoto(const Bytes &in, const std::string &key, Bytes &png);
	bool decryptPhoto(const Bytes &picture, const std::string &key, Bytes &out);

	// a file as separately readable AES-GCM blocks, a key may seal one file only
	inline constexpr int64_t kSealBlock = 64 * 1024, kSealTag = 16;
	int64_t sealedSize(int64_t plainSize);
	bool sealBlocks(const Bytes &in, const std::string &key, int64_t firstBlock, int64_t plainSize, Bytes &out);
	bool openBlocks(const Bytes &in, const std::string &key, int64_t firstBlock, int64_t plainSize, Bytes &out);
}
