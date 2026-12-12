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

	// only host for video parts, never photos
	inline constexpr const char *kVideoHostId = "catbox";
	// media added from a link and kept only there: one finished copy, never uploaded anywhere
	inline constexpr const char *kLinkHostId = "link";

	struct UploadedImage
	{
		std::string imageUrl;
		std::string thumbUrl;
		std::string pageUrl;
		std::string deleteOrEditUrl;
		Json extra = Json::object();
	};

	// host copy sync found missing (deleted or "removed" placeholder)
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
				Network, // DNS/TCP/TLS/timeout
				Http, // unexpected HTTP status
				FormatChanged, // host changed its HTML/JSON, provider needs an update
				Rejected, // host refused the file (type or limit)
				TooLarge, // over the host size limit (pre-check or HTTP 413)
				Transient, // temporary host problem, may work later
				Unsupported, // not supported by this host
				LocalFile // cannot read the local file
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
