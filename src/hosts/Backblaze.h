#pragma once

#include "hosts/Storage.h"
#include "net/Http.h"
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

namespace cg
{
	class BackblazeProvider final : public StorageProvider
	{
		public:
			static constexpr int64_t kPieceSize = 96 * 1024 * 1024; // whole seal blocks
			static constexpr int kPieceAttempts = 5;
			explicit BackblazeProvider(std::string authorizeUrl = "https://api.backblazeb2.com", int64_t pieceSize = kPieceSize, int retryDelayMs = 1000);
			std::string id() const override { return kB2HostId; }
			std::string displayName() const override { return "Backblaze B2"; }
			int64_t maxFileSize() const override { return int64_t(1) << 40; }

			void setKey(const std::string &keyId, const std::string &key);
			bool configured() const override;
			std::string check() override;
			void ping() override { check(); }
			UploadedImage store(const StoreRequest &request, const Reader &reader, const ProgressFn &progress) override;
			Presence probe(const StoredCopy &copy) override;
			bool remove(const StoredCopy &copy, std::string *error) override;
			double monthlyPrice(int64_t bytes) const override;

		protected:
			Bytes fetch(const StoredCopy &copy, int64_t from, int64_t to, int64_t total, const std::function<bool()> &cancelled) override;

		private:
			struct Account
			{
				std::string id, token, apiUrl, downloadUrl, bucketId, bucketName, prefix;
				int64_t at = 0;
			};
			Account account(const std::string &staleToken = {});
			Account authorize(const std::string &keyId, const std::string &key);
			Json call(const std::string &name, Json body, bool withBucket = false);
			Json sendPiece(const std::string &path, const std::string &fileId, const Headers &headers, const std::atomic<bool> *cancel, const ProgressFn &progress);
			void dropLargeFile(const std::string &fileId);
			Json finishLargeFile(const std::string &fileId, const std::vector<std::string> &sha1s);
			void pause(int attempt, const std::atomic<bool> *cancel) const;

			const std::string m_authorizeUrl;
			const int64_t m_pieceSize;
			const int m_retryDelayMs;
			mutable std::mutex m_mutex;
			std::string m_keyId, m_key;
			Account m_account;
			HttpSession m_http;
	};
}
