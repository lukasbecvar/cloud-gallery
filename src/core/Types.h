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

    // the only host for video parts; photos are never stored there
    inline constexpr const char *kVideoHostId = "catbox";

    struct UploadedImage
    {
        std::string imageUrl;
        std::string thumbUrl;
        std::string pageUrl;
        std::string deleteOrEditUrl;
        Json extra = Json::object();
    };

    // Sync found a host copy that is no longer there (deleted, or the host serves its "removed" placeholder)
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
                FormatChanged, // host changed its HTML/JSON; provider needs an update
                Rejected, // host refused the file (type/limit)
                TooLarge, // file exceeds the host's size limit (pre-check or HTTP 413)
                Transient, // temporary host/server problem; the same request may work later
                Unsupported, // operation not supported by this host
                LocalFile // cannot read local file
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
