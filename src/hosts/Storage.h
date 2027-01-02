#pragma once

#include "db/Database.h"
#include "hosts/HostProvider.h"
#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace cg
{
	// storage of the user's own account: whole files of photos and videos, private and optionally encrypted
	class StorageProvider : public HostProvider
	{
		public:
			using Reader = std::function<Bytes(int64_t offset, int64_t size)>; // throws HostError
			enum class Presence { Present, Gone, Unknown };
			static constexpr int64_t kReadStep = 4 * 1024 * 1024; // whole seal blocks

			struct StoreRequest
			{
				int64_t size = 0;
				std::string sha256;
				std::string suffix, contentType;
				bool encrypt = false;
				std::string tempDir;
				std::string unfinished; // upload an earlier attempt left open
				std::function<void(const std::string &fileId)> onLargeFile;
				const std::atomic<bool> *cancel = nullptr;
			};

			bool supportsGalleries() const override { return false; }
			bool storesPhotos() const override { return false; }
			std::vector<std::string> acceptedExtensions() const override { return {}; }
			RemoteGallery createGallery(const std::string &) override;
			UploadedImage upload(const std::string &path, const RemoteGallery *, ProgressFn progress) override;

			virtual bool configured() const = 0;
			// name of the storage, throws HostError when it cannot be used
			virtual std::string check() = 0;
			// one cheap request that needs valid access, throws HostError
			virtual void ping() = 0;
			virtual UploadedImage store(const StoreRequest &request, const Reader &reader, const ProgressFn &progress) = 0;
			// bytes first..last of the original file
			bool read(const StoredCopy &copy, int64_t first, int64_t last, Bytes &out, std::string *error = nullptr, const std::function<bool()> &cancelled = {});
			virtual bool download(const StoredCopy &copy, const std::string &path, std::string *error, const std::function<bool()> &cancelled = {}, const ProgressFn &progress = {});
			virtual Presence probe(const StoredCopy &copy) = 0;
			virtual bool remove(const StoredCopy &copy, std::string *error) = 0;
			virtual double monthlyPrice(int64_t bytes) const = 0; // USD

			static StoredCopy copyOf(const std::string &hostId, const std::string &imageUrl, const Json &extra);
			// finished copies, Bunny first: its downloads are free
			static std::vector<StoredCopy> copies(const std::vector<ImageHostRow> &hosts);

		protected:
			// stored bytes from..to, throws HostError
			virtual Bytes fetch(const StoredCopy &copy, int64_t from, int64_t to, int64_t total, const std::function<bool()> &cancelled) = 0;
			UploadedImage stored(const std::string &fileId, const std::string &name, const StoreRequest &request, const std::string &key) const;
			std::string newKey(const StoreRequest &request) const;
	};
}
