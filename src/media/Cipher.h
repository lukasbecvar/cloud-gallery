#pragma once

#include "core/Types.h"
#include <string>

namespace cg
{
	// 256-bit key as hex, empty when the system has no randomness
	std::string newPhotoKey();
	bool encryptPhoto(const Bytes &in, const std::string &key, Bytes &png);
	bool decryptPhoto(const Bytes &picture, const std::string &key, Bytes &out);
}
