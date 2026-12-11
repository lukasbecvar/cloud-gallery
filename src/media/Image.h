#pragma once

#include "core/Types.h"
#include <cstdint>
#include <string>
#include <vector>

namespace cg
{
	struct Bitmap
	{
		int w = 0, h = 0;
		std::vector<uint8_t> rgba;
		bool valid() const { return w > 0 && h > 0 && rgba.size() == size_t(w) * h * 4; }
	};

	enum class ImageFormat
	{
		Unknown,
		Jpeg,
		Png,
		Gif,
		Bmp,
		Webp,
		Tga,
		Other
	};

	ImageFormat detectFormat(const Bytes &b);
	const char *formatSuffix(ImageFormat f);
	int jpegOrientation(const Bytes &jpeg);
	bool probeSize(const Bytes &b, int &w, int &h);
	Bitmap decodeImage(const Bytes &b, int maxSide = 0);
	Bitmap resizeImage(const Bitmap &src, int w, int h);
	Bitmap fitInside(const Bitmap &src, int maxSide);
	Bytes encodeJpeg(const Bitmap &bmp, int quality);
	Bytes encodePng(const Bitmap &bmp);
	bool hasTransparency(const Bitmap &bmp);
	Bytes stripJpegMetadata(const Bytes &jpeg);
	Bytes stripPngMetadata(const Bytes &png);

	/**
	  unique upload copy: same picture, other bytes, so every upload has its own checksum
	   jpeg: comment segment right after SOI
	   png: private ancillary chunk right before IEND
	   other formats: false, nothing changes
	 */
	bool addUniqueMarker(const Bytes &in, Bytes &out);
	bool stripUniqueMarker(Bytes &b); // exact inverse of addUniqueMarker, false if there is none
	Bytes newUniqueMarker(); // "CGUQ" + 16 random bytes

	struct ImportOptions
	{
		int64_t maxBytes = 10'000'000; // largest limit of the target hosts
		bool stripMetadata = true;
	};

	struct PreparedImage
	{
		bool ok = false;
		std::string error;
		std::string stagedPath;
		std::string originalFilename;
		std::string sha256; // of the staged bytes, hosts must serve these back
		std::string mime;
		int width = 0, height = 0;
		int64_t sizeBytes = 0;
		bool converted = false;
	};

	PreparedImage prepareImage(const std::string &sourcePath, const std::string &displayName, const std::string &stagingDir, const std::string &imageId, const ImportOptions &opts);
	PreparedImage compressToFit(const std::string &srcPath, int64_t maxBytes, const std::string &outPath);
}
