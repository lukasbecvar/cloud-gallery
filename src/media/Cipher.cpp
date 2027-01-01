#include "media/Cipher.h"
#include "media/Image.h"
#include <mbedtls/gcm.h>
#include <mbedtls/platform_util.h>
#include <psa/crypto.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace cg
{
	namespace
	{
		constexpr size_t kKey = 32, kNonce = 12, kTag = 16, kLength = 8;
		constexpr size_t kHeader = kNonce + kTag;
		constexpr int kMinSide = 64;
		constexpr uint8_t kVersion[] = {'C', 'G', 'E', '1'};

		bool randomBytes(uint8_t *out, size_t n)
		{
			return psa_crypto_init() == PSA_SUCCESS && psa_generate_random(out, n) == PSA_SUCCESS;
		}

		int hexDigit(char c)
		{
			return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
		}

		struct Gcm
		{
			mbedtls_gcm_context ctx;
			bool ok = false;
			explicit Gcm(const std::string &key)
			{
				mbedtls_gcm_init(&ctx);
				if (key.size() != kKey * 2)
				{
					return;
				}
				std::array<uint8_t, kKey> raw{};
				for (size_t i = 0; i < kKey; ++i)
				{
					const int hi = hexDigit(key[i * 2]), lo = hexDigit(key[i * 2 + 1]);
					if (hi < 0 || lo < 0)
					{
						return;
					}
					raw[i] = uint8_t(hi << 4 | lo);
				}
				ok = mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, raw.data(), unsigned(kKey * 8)) == 0;
				mbedtls_platform_zeroize(raw.data(), raw.size());
			}
			~Gcm() { mbedtls_gcm_free(&ctx); }
			Gcm(const Gcm &) = delete;
			Gcm &operator=(const Gcm &) = delete;
		};
	}

	std::string newPhotoKey()
	{
		std::array<uint8_t, kKey> raw{};
		if (!randomBytes(raw.data(), raw.size()))
		{
			return {};
		}
		std::string out;
		for (const uint8_t b : raw)
		{
			out += "0123456789abcdef"[b >> 4];
			out += "0123456789abcdef"[b & 15];
		}
		return out;
	}

	bool encryptPhoto(const Bytes &in, const std::string &key, Bytes &png)
	{
		Gcm gcm(key);
		if (!gcm.ok || in.empty())
		{
			return false;
		}
		// the length is encrypted too and the padding fills the last row, the picture is noise only
		const size_t pixels = (kHeader + kLength + in.size() + 2) / 3;
		const int w = std::max(kMinSide, int(std::ceil(std::sqrt(double(pixels)))));
		const int h = std::max(kMinSide, int((pixels + size_t(w) - 1) / size_t(w)));
		Bytes rgb(size_t(w) * size_t(h) * 3);
		uint8_t *body = rgb.data() + kHeader;
		for (size_t i = 0; i < kLength; ++i)
		{
			body[i] = uint8_t(uint64_t(in.size()) >> (8 * (kLength - 1 - i)));
		}
		std::memcpy(body + kLength, in.data(), in.size());
		if (!randomBytes(rgb.data(), kNonce)
			|| mbedtls_gcm_crypt_and_tag(&gcm.ctx, MBEDTLS_GCM_ENCRYPT, rgb.size() - kHeader, rgb.data(), kNonce, kVersion, sizeof kVersion, body, body, kTag, rgb.data() + kNonce) != 0)
		{
			return false;
		}
		png = storePng(rgb, w, h);
		return !png.empty();
	}

	bool decryptPhoto(const Bytes &picture, const std::string &key, Bytes &out)
	{
		Gcm gcm(key);
		if (!gcm.ok)
		{
			return false;
		}
		const Bitmap bmp = decodeImage(picture);
		if (!bmp.valid())
		{
			return false;
		}
		const size_t pixels = size_t(bmp.w) * size_t(bmp.h);
		if (pixels * 3 < kHeader + kLength)
		{
			return false;
		}
		Bytes rgb(pixels * 3);
		for (size_t i = 0; i < pixels; ++i)
		{
			std::memcpy(&rgb[i * 3], &bmp.rgba[i * 4], 3);
		}
		uint8_t *body = rgb.data() + kHeader;
		const size_t bodySize = rgb.size() - kHeader;
		if (mbedtls_gcm_auth_decrypt(&gcm.ctx, bodySize, rgb.data(), kNonce, kVersion, sizeof kVersion, rgb.data() + kNonce, kTag, body, body) != 0)
		{
			return false;
		}
		uint64_t n = 0;
		for (size_t i = 0; i < kLength; ++i)
		{
			n = n << 8 | body[i];
		}
		if (n > bodySize - kLength)
		{
			return false;
		}
		out.assign(body + kLength, body + kLength + n);
		return true;
	}
}
