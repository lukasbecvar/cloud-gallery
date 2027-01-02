#pragma once

#include "core/Tasks.h"
#include "media/Image.h"
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace cg
{
	class HttpSession;
	class ProviderRegistry;
	struct ImageSource
	{
		std::string sha256;
		std::string stagedPath;
		bool isVideo = false;
		int width = 0, height = 0;
		std::string encKey;
		struct Url
		{
			std::string hostId, url, sha256;
			bool fullSize = false;
			StoredCopy stored;
		};
		std::vector<Url> urls;
	};

	class ImageLoader
	{
		public:
			static inline const std::string kOriginalGone = "the exact original is not on any host any more";
			using Done = std::function<void(Bitmap bmp, std::string error)>;
			ImageLoader(std::string cacheDir, int64_t limitBytes);
			~ImageLoader();
			void setSource(const std::string &imageId, ImageSource src);
			void removeSource(const std::string &imageId);
			void setLimit(int64_t bytes);
			void setStorages(const ProviderRegistry *registry) { m_registry = registry; }
			void setPosterDir(const std::string &dir);
			void removePosters(const std::string &sha256);
			bool hasPoster(const std::string &sha256) const;
			void savePoster(const std::string &sha256, const Bitmap &frame);
			int64_t usage() const;
			int64_t usageOf(const std::set<std::string> &sha256s) const;

			// only: checksums to remove, empty = every file
			int clearCache(const std::set<std::string> &only = {}, const std::set<std::string> &keep = {});

			void adoptFile(const std::string &sha256, const std::string &path, std::function<void()> done = {});
			void requestTrim();
			void noteAdded(int64_t bytes);
			void load(const std::string &imageId, int maxSide, bool thumb, Done done);
			void cancelPending();
			bool downloading(const std::string &imageId) const;
			int downloadingCount() const;
			std::function<void(const std::string &imageId, const std::string &hostId, const std::string &sha256)> onModifiedCopy;
			Bytes originalBytes(const std::string &imageId, std::string *error);
			bool ensureCached(const std::string &imageId, std::string *error = nullptr);
			bool cacheBest(const std::string &imageId, std::string *error = nullptr);
			std::string bestCopy(const std::string &imageId, std::string *error = nullptr);

			std::vector<GoneCopy> verifyCopies(const std::string &imageId, int *unknown = nullptr);
			// nullopt = the host did not serve it
			std::optional<bool> checkEncrypted(const std::string &url, const std::string &key, const std::string &sha256);

		private:
			Bytes obtainBytes(const std::string &imageId, std::string *error, bool *originalGone = nullptr, bool fullSizeOnly = false, std::string *gotSha = nullptr);
			Bytes download(const std::string &url, std::string *error);
			bool coolingDown(const std::string &host);

		public:
			void resetCooldowns();

		private:
			void coolDown(const std::string &host);
			void trim();

		public:
			std::string fullPath(const std::string &sha) const;

		private:
			std::string thumbPath(const std::string &sha, int side) const;
			std::string posterPath(const std::string &sha, int side) const;
			std::string m_posterDir;
			const ProviderRegistry *m_registry = nullptr;
			std::shared_ptr<std::mutex> lockFor(const std::string &sha);
			std::string m_dir;
			std::atomic<int64_t> m_limit;
			std::atomic<bool> m_trimQueued{false};
			std::atomic<int64_t> m_usageEstimate{-1};
			std::unique_ptr<HttpSession> m_http;
			mutable std::mutex m_mutex;
			std::map<std::string, ImageSource> m_sources;
			std::map<std::string, int64_t> m_cooldown;
			std::multiset<std::string> m_downloading;
			std::map<std::string, std::weak_ptr<std::mutex>> m_shaLocks;
			std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
			ThreadPool m_pool{4, true, true};
	};
}
