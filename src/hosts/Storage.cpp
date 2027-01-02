#include "hosts/Storage.h"
#include "core/Util.h"
#include "media/Cipher.h"
#include <algorithm>
#include <fstream>

namespace cg
{
	namespace
	{
		constexpr int64_t kDownloadStep = 32 * 1024 * 1024;
	}

	RemoteGallery StorageProvider::createGallery(const std::string &)
	{
		throw HostError(id(), HostError::Kind::Unsupported, "operation not supported");
	}

	UploadedImage StorageProvider::upload(const std::string &, const RemoteGallery *, ProgressFn)
	{
		throw HostError(id(), HostError::Kind::Unsupported, "operation not supported");
	}

	StoredCopy StorageProvider::copyOf(const std::string &hostId, const std::string &imageUrl, const Json &extra)
	{
		StoredCopy c;
		if (isStorageHost(hostId) && startsWith(imageUrl, hostId + ":") && extra.is_object())
		{
			auto text = [&](const char *k) { return extra.contains(k) && extra[k].is_string() ? extra[k].get<std::string>() : std::string(); };
			c.hostId = hostId;
			c.fileId = imageUrl.substr(hostId.size() + 1);
			c.name = text("name");
			c.key = text("key");
			c.size = extra.contains("size") && extra["size"].is_number_integer() ? extra["size"].get<int64_t>() : 0;
		}
		return c;
	}

	std::vector<StoredCopy> StorageProvider::copies(const std::vector<ImageHostRow> &hosts)
	{
		std::vector<StoredCopy> out;
		for (const std::string id : {kBunnyHostId, kB2HostId})
		{
			for (const ImageHostRow &h : hosts)
			{
				if (h.hostId == id && h.status == HostStatus::Ok)
				{
					if (StoredCopy c = copyOf(h.hostId, h.imageUrl, h.extra); c.valid())
					{
						out.push_back(std::move(c));
					}
				}
			}
		}
		return out;
	}

	std::string StorageProvider::newKey(const StoreRequest &q) const
	{
		if (q.size <= 0)
		{
			throw HostError(id(), HostError::Kind::LocalFile, "the file is empty");
		}
		const std::string key = q.encrypt ? newPhotoKey() : std::string();
		if (q.encrypt && key.empty())
		{
			throw HostError(id(), HostError::Kind::LocalFile, "cannot create an encryption key");
		}
		return key;
	}

	UploadedImage StorageProvider::stored(const std::string &fileId, const std::string &name, const StoreRequest &q, const std::string &key) const
	{
		UploadedImage up;
		up.imageUrl = id() + ":" + fileId;
		up.extra = {{"name", name}, {"size", q.size}};
		if (!key.empty())
		{
			up.extra["key"] = key;
		}
		return up;
	}

	bool StorageProvider::read(const StoredCopy &copy, int64_t first, int64_t last, Bytes &out, std::string *error, const std::function<bool()> &cancelled)
	{
		auto fail = [&](const std::string &message)
		{
			if (error)
			{
				*error = message;
			}
			return false;
		};
		if (!copy.valid() || first < 0 || last < first || last >= copy.size)
		{
			return fail("invalid range");
		}
		const bool sealed = !copy.key.empty();
		const int64_t block = first / kSealBlock;
		const int64_t total = sealed ? sealedSize(copy.size) : copy.size;
		const int64_t from = sealed ? block * (kSealBlock + kSealTag) : first;
		const int64_t to = sealed ? std::min(total, (last / kSealBlock + 1) * (kSealBlock + kSealTag)) - 1 : last;
		try
		{
			Bytes data = fetch(copy, from, to, total, cancelled);
			if (int64_t(data.size()) != to - from + 1)
			{
				return fail(displayName() + " sent a different number of bytes");
			}
			if (!sealed)
			{
				out = std::move(data);
				return true;
			}
			Bytes plain;
			if (!openBlocks(data, copy.key, block, copy.size, plain))
			{
				return fail("the copy on " + displayName() + " cannot be decrypted");
			}
			const int64_t skip = first - block * kSealBlock;
			out.assign(plain.begin() + skip, plain.begin() + skip + (last - first + 1));
			return true;
		}
		catch (const HostError &e)
		{
			return fail(e.message());
		}
	}

	bool StorageProvider::download(const StoredCopy &copy, const std::string &path, std::string *error, const std::function<bool()> &cancelled, const ProgressFn &progress)
	{
		std::ofstream out(u8path(path), std::ios::binary | std::ios::trunc);
		for (int64_t at = 0; at < copy.size; at += kDownloadStep)
		{
			const int64_t last = std::min(copy.size, at + kDownloadStep) - 1;
			Bytes data;
			bool ok = false;
			for (int attempt = 0; attempt < 3 && !ok && !(cancelled && cancelled()); ++attempt)
			{
				ok = read(copy, at, last, data, error, cancelled);
			}
			if (!ok)
			{
				return false;
			}
			out.write(reinterpret_cast<const char *>(data.data()), std::streamsize(data.size()));
			if (!out)
			{
				if (error)
				{
					*error = "cannot write the downloaded file, is the disk full?";
				}
				return false;
			}
			if (progress)
			{
				progress(last + 1, copy.size);
			}
		}
		out.close();
		return copy.valid() && bool(out);
	}
}
