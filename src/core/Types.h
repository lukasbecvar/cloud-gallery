#pragma once

#include <nlohmann/json.hpp>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace cg
{
	using Json = nlohmann::json;
	using Bytes = std::vector<uint8_t>;

	inline constexpr const char *kVideoHostId = "catbox";
	inline constexpr const char *kLinkHostId = "link";
	inline constexpr const char *kB2HostId = "b2";
	inline constexpr const char *kBunnyHostId = "bunny";
	inline bool isStorageHost(const std::string &id) { return id == kB2HostId || id == kBunnyHostId; }

	// how to open a file in the user's own storage, size is the original one
	struct StoredCopy
	{
		std::string hostId, fileId, name, key;
		int64_t size = 0;
		bool valid() const { return !fileId.empty() && size > 0; }
	};

	struct UploadedImage
	{
		std::string imageUrl;
		std::string thumbUrl;
		std::string pageUrl;
		std::string deleteOrEditUrl;
		Json extra = Json::object();
	};

	struct GoneCopy
	{
		std::string hostId;
		std::string url;
		std::string reason;
	};

	struct RemoteGallery
	{
		std::string galleryUrl;
		std::string editUrl;
		Json extra = Json::object();
	};

	enum class ContentRating { Family, Adult };

	class HostError : public std::runtime_error
	{
		public:
			enum class Kind
			{
				Network,
				Http,
				FormatChanged,
				Rejected,
				TooLarge,
				Transient,
				Unsupported,
				LocalFile
			};

			HostError(std::string host, Kind kind, std::string message): std::runtime_error(host + ": " + message), m_host(std::move(host)), m_kind(kind), m_message(std::move(message)) {}
			static HostError formatChanged(const std::string &host, const std::string &detail) { return HostError(host, Kind::FormatChanged, "host changed its page/response format (" + detail + "); the provider needs an update"); }
			const std::string &host() const { return m_host; }
			Kind kind() const { return m_kind; }
			const std::string &message() const { return m_message; }

		private:
			std::string m_host;
			Kind m_kind;
			std::string m_message;
	};

	using ProgressFn = std::function<void(int64_t sent, int64_t total)>;
}
