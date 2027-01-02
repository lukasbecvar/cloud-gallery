#pragma once

#include "hosts/Storage.h"
#include "net/Http.h"
#include <mutex>
#include <string>

namespace cg
{
	class BunnyProvider final : public StorageProvider
	{
		public:
			static inline const std::string kDefaultHost = "storage.bunnycdn.com";
			explicit BunnyProvider(std::string baseUrl = {}): m_baseUrl(std::move(baseUrl)) {}
			std::string id() const override { return kBunnyHostId; }
			std::string displayName() const override { return "Bunny Storage"; }
			int64_t maxFileSize() const override { return 130LL * 1000 * 1000 * 1000; }

			void setKey(const std::string &zone, const std::string &host, const std::string &password);
			bool configured() const override;
			std::string check() override;
			void ping() override;
			UploadedImage store(const StoreRequest &request, const Reader &reader, const ProgressFn &progress) override;
			bool download(const StoredCopy &copy, const std::string &path, std::string *error, const std::function<bool()> &cancelled = {}, const ProgressFn &progress = {}) override;
			Presence probe(const StoredCopy &copy) override;
			bool remove(const StoredCopy &copy, std::string *error) override;
			double monthlyPrice(int64_t bytes) const override;

		protected:
			Bytes fetch(const StoredCopy &copy, int64_t from, int64_t to, int64_t total, const std::function<bool()> &cancelled) override;

		private:
			struct Zone
			{
				std::string url, name, password;
			};
			Zone zone() const;
			Headers access(const Zone &z) const { return {{"AccessKey", z.password}}; }
			const std::string m_baseUrl; // tests only
			mutable std::mutex m_mutex;
			std::string m_zone, m_host, m_password;
			HttpSession m_http;
	};
}
