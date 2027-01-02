#pragma once

#include "hosts/Backblaze.h"
#include "hosts/Bunny.h"
#include "hosts/HostProvider.h"
#include "net/Http.h"
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace cg
{
	HostError errorFromHttp(const std::string &host, const HttpResponse &r);
	bool isTypeRejection(const std::string &error);
	class PixhostProvider final : public HostProvider
	{
		public:
			std::string id() const override { return "pixhost"; }
			std::string displayName() const override { return "Pixhost"; }
			std::string statusUrl() const override { return "https://api.pixhost.to/images"; }
			bool supportsGalleries() const override { return false; }
			int64_t maxFileSize() const override { return 10'000'000; }
			std::vector<std::string> acceptedExtensions() const override { return {"jpg", "jpeg", "png", "gif", "webp"}; }
			RemoteGallery createGallery(const std::string &) override;
			UploadedImage upload(const std::string &path, const RemoteGallery *, ProgressFn progress) override;
			static UploadedImage parseUploadResponse(const std::string &json);
			static std::string parseShowPage(const std::string &html);

		private:
			HttpSession m_http;
	};

	class ImgboxProvider final : public HostProvider
	{
		public:
			std::string id() const override { return "imgbox"; }
			std::string displayName() const override { return "Imgbox"; }
			std::string statusUrl() const override { return "https://imgbox.com"; }
			bool supportsGalleries() const override { return true; }
			int64_t maxFileSize() const override { return 10 * 1024 * 1024; }
			std::vector<std::string> acceptedExtensions() const override { return {"jpg", "jpeg", "png", "gif"}; }
			RemoteGallery createGallery(const std::string &title) override;
			UploadedImage upload(const std::string &path, const RemoteGallery *gallery, ProgressFn progress) override;
			static std::string parseCsrfToken(const std::string &homeHtml);
			static RemoteGallery parseTokenResponse(const std::string &json, bool isGallery);
			static UploadedImage parseUploadResponse(const std::string &json);
			static bool galleryFull(const std::string &json);
			static std::vector<std::pair<std::string, std::string>> parseGalleryPage(const std::string &html);
			static std::string parseImagePage(const std::string &html);

		private:
			std::string csrf();
			void dropCsrf();
			RemoteGallery requestToken(const std::string &title, bool isGallery);
			Headers ajaxHeaders();
			HttpSession m_http;
			std::mutex m_mutex;
			std::string m_csrf;
	};

	class ImageBamProvider final : public HostProvider
	{
		public:
			struct MediaEntry
			{
				std::string duid, pageUrl, thumbUrl, title;
			};
			ImageBamProvider();
			std::string id() const override { return "imagebam"; }
			std::string displayName() const override { return "ImageBam"; }
			std::string statusUrl() const override { return "https://imagebam.com"; }
			bool supportsGalleries() const override { return true; }
			int64_t maxFileSize() const override { return 1'000'000; }
			std::vector<std::string> acceptedExtensions() const override { return {"jpg", "jpeg", "png", "gif"}; }
			int maxParallelUploadsPerGallery() const override { return 1; }
			RemoteGallery createGallery(const std::string &title) override;
			UploadedImage upload(const std::string &path, const RemoteGallery *gallery, ProgressFn progress) override;
			static std::string parseCsrfToken(const std::string &html);
			static std::vector<MediaEntry> parseMediaList(const std::string &html);
			static std::string parseGalleryLink(const std::string &html);
			static std::string parseImagePage(const std::string &html);
			static bool isInterstitial(const std::string &html);

		private:
			std::string csrf();
			void dropCsrf();
			RemoteGallery requestSession(const std::string *galleryTitle);
			Headers ajaxHeaders();
			std::string contentType() const { return adult() ? "nsfw" : "sfw"; }
			HttpSession m_http;
			std::mutex m_mutex;
			std::string m_csrf;
	};

	class CatboxProvider final : public HostProvider
	{
		public:
			static constexpr int64_t kMaxFileSize = 190 * 1024 * 1024 + 1024;
			std::string id() const override { return kVideoHostId; }
			std::string displayName() const override { return "Catbox"; }
			std::string statusUrl() const override { return "https://catbox.moe/user/api.php"; }
			bool supportsGalleries() const override { return false; }
			int64_t maxFileSize() const override { return kMaxFileSize; }
			std::vector<std::string> acceptedExtensions() const override { return {"part"}; }
			bool storesPhotos() const override { return false; }
			int maxParallelUploadsPerHost() const override { return 1; }
			RemoteGallery createGallery(const std::string &) override;
			UploadedImage upload(const std::string &path, const RemoteGallery *, ProgressFn progress) override;
			static UploadedImage parseUploadResponse(const std::string &body);

		private:
			HttpSession m_http;
	};

	class ProviderRegistry
	{
		public:
			ProviderRegistry();
			const std::vector<std::unique_ptr<HostProvider>> &all() const { return m_providers; }
			std::vector<std::string> photoHostIds() const;
			HostProvider *get(const std::string &id) const;
			HostProvider *photoHost(const std::string &id) const;
			HostProvider *videoHost() const { return get(kVideoHostId); }
			BackblazeProvider *b2() const { return dynamic_cast<BackblazeProvider *>(get(kB2HostId)); }
			BunnyProvider *bunny() const { return dynamic_cast<BunnyProvider *>(get(kBunnyHostId)); }
			StorageProvider *storage(const std::string &id) const { return isStorageHost(id) ? dynamic_cast<StorageProvider *>(get(id)) : nullptr; }
			void replaceProvider(std::unique_ptr<HostProvider> provider);
			void setRating(ContentRating r);
			int64_t largestLimit(const std::vector<std::string> &hostIds) const;

		private:
			std::vector<std::unique_ptr<HostProvider>> m_providers;
	};
}
