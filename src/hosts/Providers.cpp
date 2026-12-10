#include "hosts/Providers.h"
#include "core/Log.h"
#include "core/Util.h"
#include "net/Html.h"
#include <algorithm>
#include <regex>

namespace cg
{
    namespace
    {
        std::string mimeFor(const std::string &path)
        {
            const std::string s = fileSuffix(path);
            if (s == "jpg" || s == "jpeg")
            {
                return "image/jpeg";
            }
            if (s == "png")
            {
                return "image/png";
            }
            if (s == "gif")
            {
                return "image/gif";
            }
            if (s == "webp")
            {
                return "image/webp";
            }
            return "application/octet-stream";
        }

        Json parseJson(const std::string &s)
        {
            Json j = Json::parse(s, nullptr, false);
            return j.is_discarded() ? Json::object() : j;
        }

        std::string str(const Json &j, const char *key)
        {
            if (!j.is_object() || !j.contains(key))
            {
                return {};
            }
            const Json &v = j[key];
            if (v.is_string())
            {
                return v.get<std::string>();
            }
            if (v.is_number_integer())
            {
                return std::to_string(v.get<int64_t>());
            }
            return {};
        }
    }

    HostError errorFromHttp(const std::string &host, const HttpResponse &r)
    {
        if (r.networkFailed())
        {
            return HostError(host, HostError::Kind::Network, "network error: " + r.error);
        }
        if (r.status == 413)
        {
            return HostError(host, HostError::Kind::TooLarge, "file too large for this host (HTTP 413)");
        }
        if (r.status == 429)
        {
            return HostError(host, HostError::Kind::Transient, "rate limited (HTTP 429); retry later");
        }
        return HostError(host, HostError::Kind::Http, "HTTP " + std::to_string(r.status) + " from " + urlPath(r.url));
    }

    bool isTypeRejection(const std::string &error)
    {
        for (const char *needle : {"not accepted", "type not allowed", "unsupported file type", "file type not supported", "unsupported type", "invalid file type", "format not supported"})
        {
            if (containsI(error, needle))
            {
                return true;
            }
        }
        return false;
    }

    void HostProvider::checkLocalFile(const std::string &path) const
    {
        const int64_t size = fileSize(path);
        if (size < 0)
        {
            throw HostError(id(), HostError::Kind::LocalFile, "cannot read " + path);
        }
        if (size > maxFileSize())
        {
            throw HostError(id(), HostError::Kind::TooLarge, fileName(path) + " is " + std::to_string(size) + " bytes, limit is " + std::to_string(maxFileSize()));
        }
        const auto exts = acceptedExtensions();
        if (std::find(exts.begin(), exts.end(), fileSuffix(path)) == exts.end())
        {
            throw HostError(id(), HostError::Kind::Rejected, fileName(path) + ": type ." + fileSuffix(path) + " not accepted");
        }
    }

    UploadedImage PixhostProvider::parseUploadResponse(const std::string &json)
    {
        const Json o = parseJson(json);
        UploadedImage img;
        img.pageUrl = str(o, "show_url");
        img.thumbUrl = str(o, "th_url");
        img.deleteOrEditUrl = str(o, "manage_url");
        if (img.pageUrl.empty() || img.thumbUrl.empty())
        {
            throw HostError::formatChanged("pixhost", "upload response without show_url/th_url");
        }
        return img;
    }

    std::string PixhostProvider::parseShowPage(const std::string &html)
    {
        static const std::regex host(R"(^img\d*\.pixhost\.(to|cc|st)$)");
        HtmlDocument doc(html);
        for (const char *attr : {"src", "href"})
        {
            const auto n = doc.root().findFirst([attr](const HtmlDocument::Node &n)
            {
                const std::string u = n.attr(attr);
                return std::regex_match(urlHost(u), host) && startsWith(urlPath(u), "/images/");
            });
            if (!n.isNull())
            {
                return n.attr(attr);
            }
        }
        return {};
    }

    RemoteGallery PixhostProvider::createGallery(const std::string &)
    {
        throw HostError(id(), HostError::Kind::Unsupported, "galleries are local-only on Pixhost");
    }

    UploadedImage PixhostProvider::upload(const std::string &path, const RemoteGallery *, ProgressFn progress)
    {
        checkLocalFile(path);
        // never send optimize_for_web: it changes the bytes and breaks sha256 verification
        const std::vector<MultipartField> fields = {
            {"img", {}, path, fileName(path), mimeFor(path)},
            {"content_type", adult() ? "1" : "0"},
            {"max_th_size", "350"},
            {"include_manage_url", "1"},
        };
        const HttpResponse r = m_http.postMultipart("https://api.pixhost.to/images", fields, {{"Accept", "application/json"}}, progress);
        if (!r.ok())
        {
            throw errorFromHttp(id(), r);
        }
        UploadedImage img = parseUploadResponse(r.body);
        const HttpResponse page = m_http.get(img.pageUrl);
        if (!page.ok())
        {
            throw errorFromHttp(id(), page);
        }
        img.imageUrl = parseShowPage(page.body);
        if (img.imageUrl.empty())
        {
            throw HostError::formatChanged(id(), "no direct link on show page");
        }
        return img;
    }

    namespace
    {
        const std::string kImgbox = "https://imgbox.com";
    }

    std::string ImgboxProvider::parseCsrfToken(const std::string &html)
    {
        return HtmlDocument(html).metaContent("csrf-token");
    }

    RemoteGallery ImgboxProvider::parseTokenResponse(const std::string &json, bool isGallery)
    {
        const Json o = parseJson(json);
        const std::string tokenId = str(o, "token_id"), tokenSecret = str(o, "token_secret");
        if (tokenId.empty() || tokenSecret.empty())
        {
            throw HostError::formatChanged("imgbox", "token/generate without token_id/token_secret");
        }
        RemoteGallery g;
        g.extra["token_id"] = tokenId;
        g.extra["token_secret"] = tokenSecret;
        g.editUrl = kImgbox + "/upload/edit/" + tokenId + "/" + tokenSecret;
        if (isGallery)
        {
            const std::string gid = str(o, "gallery_id"), gsecret = str(o, "gallery_secret");
            if (gid.empty() || gsecret.empty())
            {
                throw HostError::formatChanged("imgbox", "token/generate without gallery_id");
            }
            g.galleryUrl = kImgbox + "/g/" + gid;
            g.extra["gallery_id"] = gid;
            g.extra["gallery_secret"] = gsecret;
        }
        return g;
    }

    UploadedImage ImgboxProvider::parseUploadResponse(const std::string &json)
    {
        const Json o = parseJson(json);
        Json f = Json::object();
        if (o.contains("files") && o["files"].is_array() && !o["files"].empty())
        {
            f = o["files"][0];
        }
        UploadedImage img;
        img.imageUrl = str(f, "original_url");
        img.thumbUrl = str(f, "thumbnail_url");
        img.pageUrl = str(f, "url");
        if (img.imageUrl.empty() || img.pageUrl.empty())
        {
            throw HostError::formatChanged("imgbox", "upload/process without files[0].original_url");
        }
        img.extra["id"] = str(f, "id");
        img.extra["square_url"] = str(f, "square_url");
        return img;
    }

    std::vector<std::pair<std::string, std::string>> ImgboxProvider::parseGalleryPage(const std::string &html)
    {
        HtmlDocument doc(html);
        std::vector<std::pair<std::string, std::string>> out;
        for (const auto &a : doc.root().findAll([](const HtmlDocument::Node &n) { return n.tag() == "a" && startsWith(n.attr("href"), "/"); }))
        {
            const auto img = a.findFirst([](const HtmlDocument::Node &n) { return n.tag() == "img" && startsWith(urlHost(n.attr("src")), "thumbs"); });
            if (!img.isNull())
            {
                out.emplace_back(kImgbox + a.attr("href"), img.attr("src"));
            }
        }
        return out;
    }

    std::string ImgboxProvider::parseImagePage(const std::string &html)
    {
        return HtmlDocument(html).metaContent("og:image");
    }

    std::string ImgboxProvider::csrf()
    {
        {
            std::lock_guard l(m_mutex);
            if (!m_csrf.empty())
            {
                return m_csrf;
            }
        }
        const HttpResponse r = m_http.get(kImgbox + "/");
        if (!r.ok())
        {
            throw errorFromHttp(id(), r);
        }
        std::string token = parseCsrfToken(r.body);
        if (token.empty())
        {
            throw HostError::formatChanged(id(), "csrf-token meta missing on home page");
        }
        std::lock_guard l(m_mutex);
        m_csrf = token;
        log::debug("imgbox", "session established");
        return token;
    }

    void ImgboxProvider::dropCsrf()
    {
        std::lock_guard l(m_mutex);
        m_csrf.clear();
    }

    Headers ImgboxProvider::ajaxHeaders()
    {
        return {{"X-CSRF-Token", csrf()}, {"X-Requested-With", "XMLHttpRequest"}, {"Accept", "application/json"}};
    }

    RemoteGallery ImgboxProvider::requestToken(const std::string &title, bool isGallery)
    {
        const Form form = {{"gallery", isGallery ? "true" : "false"}, {"gallery_title", title}, {"comments_enabled", "0"}};
        const HttpResponse r = m_http.postForm(kImgbox + "/ajax/token/generate", form, ajaxHeaders());
        if (!r.ok())
        {
            if (r.status == 422 || r.status == 403)
            {
                dropCsrf(); // session expired; next call re-fetches
            }
            throw errorFromHttp(id(), r);
        }
        RemoteGallery g = parseTokenResponse(r.body, isGallery);
        g.extra["content_type"] = adult() ? "2" : "1";
        return g;
    }

    RemoteGallery ImgboxProvider::createGallery(const std::string &title)
    {
        return requestToken(title, true);
    }

    UploadedImage ImgboxProvider::upload(const std::string &path, const RemoteGallery *gallery, ProgressFn progress)
    {
        checkLocalFile(path);
        const RemoteGallery token = gallery ? *gallery : requestToken({}, false);
        auto field = [&](const char *k, const std::string &def = "null")
        {
            const std::string v = str(token.extra, k);
            return v.empty() ? def : v;
        };
        const std::vector<MultipartField> fields = {
            {"token_id", field("token_id")},
            {"token_secret", field("token_secret")},
            {"gallery_id", field("gallery_id")},
            {"gallery_secret", field("gallery_secret")},
            {"content_type", field("content_type", adult() ? "2" : "1")},
            {"thumbnail_size", "350r"},
            {"comments_enabled", "0"},
            {"files[]", {}, path, fileName(path), mimeFor(path)},
        };
        const HttpResponse r = m_http.postMultipart(kImgbox + "/upload/process", fields, ajaxHeaders(), progress);
        if (!r.ok())
        {
            throw errorFromHttp(id(), r);
        }
        UploadedImage img = parseUploadResponse(r.body);
        img.deleteOrEditUrl = token.editUrl;
        if (!token.galleryUrl.empty())
        {
            img.extra["gallery_url"] = token.galleryUrl;
        }
        return img;
    }

    namespace
    {
        const std::string kBam = "https://imagebam.com";
        bool isBamCdn(const std::string &host)
        {
            static const std::regex re(R"(^images\d*\.imagebam\.com$)");
            return std::regex_match(host, re);
        }
    }

    ImageBamProvider::ImageBamProvider()
    {
        // skip the "Continue to your image" interstitial on /view pages
        m_http.setCookie("imagebam.com", "sfw_inter", "1");
        m_http.setCookie("imagebam.com", "nsfw_inter", "1");
    }

    std::string ImageBamProvider::parseCsrfToken(const std::string &html)
    {
        return HtmlDocument(html).metaContent("csrf-token");
    }

    std::vector<ImageBamProvider::MediaEntry> ImageBamProvider::parseMediaList(const std::string &html)
    {
        HtmlDocument doc(html);
        std::vector<MediaEntry> out;
        for (const auto &a : doc.root().findAll([](const HtmlDocument::Node &n) { return n.tag() == "a" && n.hasClass("thumbnail") && n.hasAttr("data-duid"); }))
        {
            MediaEntry e;
            e.duid = a.attr("data-duid");
            e.pageUrl = a.attr("href");
            e.thumbUrl = a.findFirst([](const HtmlDocument::Node &n) { return n.tag() == "img"; }).attr("src");
            e.title = a.findFirst([](const HtmlDocument::Node &n) { return n.hasClass("title"); }).text();
            if (!e.duid.empty() && !e.pageUrl.empty())
            {
                out.push_back(e);
            }
        }
        return out;
    }

    std::string ImageBamProvider::parseGalleryLink(const std::string &html)
    {
        HtmlDocument doc(html);
        return doc.root().findFirst([](const HtmlDocument::Node &n) { return n.tag() == "a" && n.attr("id") == "gallery-name"; }).attr("href");
    }

    std::string ImageBamProvider::parseImagePage(const std::string &html)
    {
        HtmlDocument doc(html);
        for (const char *attr : {"href", "src", "data-src"})
        {
            const auto n = doc.root().findFirst([attr](const HtmlDocument::Node &n)
            {
                const std::string u = n.attr(attr);
                return isBamCdn(urlHost(u)) && urlPath(u).find("_o.") != std::string::npos;
            });
            if (!n.isNull())
            {
                return n.attr(attr);
            }
        }
        return {};
    }

    bool ImageBamProvider::isInterstitial(const std::string &html)
    {
        return html.find("Continue to your image") != std::string::npos;
    }

    std::string ImageBamProvider::csrf()
    {
        {
            std::lock_guard l(m_mutex);
            if (!m_csrf.empty())
            {
                return m_csrf;
            }
        }
        const HttpResponse r = m_http.get(kBam + "/");
        if (!r.ok())
        {
            throw errorFromHttp(id(), r);
        }
        std::string token = parseCsrfToken(r.body);
        if (token.empty())
        {
            throw HostError::formatChanged(id(), "csrf-token meta missing on home page");
        }
        std::lock_guard l(m_mutex);
        m_csrf = token;
        log::debug("imagebam", "session established");
        return token;
    }

    void ImageBamProvider::dropCsrf()
    {
        std::lock_guard l(m_mutex);
        m_csrf.clear();
    }

    namespace
    {
        // diagnostics for ImageBam failures: a short, single-line excerpt of a response (no tokens are in it)
        std::string bamExcerpt(const std::string &body)
        {
            std::string s = trim(body.substr(0, 300));
            for (char &c : s)
                if (c == '\r' || c == '\n' || c == '\t')
                {
                    c = ' ';
                }
            return s.empty() ? "(empty body)" : s;
        }

        // which session an upload used, without the secret itself: kind, short prefix and age
        std::string bamSessionInfo(const RemoteGallery &session, bool gallery)
        {
            const std::string id = str(session.extra, "session");
            std::string info = std::string(gallery ? "gallery session " : "standalone session ") + id.substr(0, std::min<size_t>(6, id.size())) + "…";
            const Json &created = session.extra.contains("created_at") ? session.extra["created_at"] : Json();
            if (created.is_number_integer())
            {
                info += ", age " + std::to_string((nowMs() - created.get<int64_t>()) / 60000) + " min";
            }
            else
            {
                info += ", age unknown";
            }
            return info;
        }
    }

    Headers ImageBamProvider::ajaxHeaders()
    {
        return {{"X-CSRF-TOKEN", csrf()}, {"X-Requested-With", "XMLHttpRequest"}, {"Accept", "application/json"}, {"Referer", kBam + "/"}};
    }

    RemoteGallery ImageBamProvider::requestSession(const std::string *galleryTitle)
    {
        // mirrors the site's getData(): jQuery serializes false/null as "false"/""
        Form form = {{"thumbnail_size", "2"}, {"content_type", contentType()}, {"comments_enabled", "false"}};
        if (galleryTitle)
        {
            form.push_back({"gallery", "true"});
            form.push_back({"gallery_token", ""});
            form.push_back({"gallery_title", *galleryTitle});
        }
        const HttpResponse r = m_http.postForm(kBam + "/upload/session", form, ajaxHeaders());
        if (!r.ok())
        {
            log::warn("imagebam", "upload/session failed: HTTP " + std::to_string(r.status) + (galleryTitle ? " (gallery)" : " (standalone)") + ", body: " + bamExcerpt(r.body));
            if (r.status == 419) // laravel: CSRF token mismatch
            {
                dropCsrf();
            }
            throw errorFromHttp(id(), r);
        }
        const Json o = parseJson(r.body);
        const std::string token = str(o, "data"), session = str(o, "session");
        if (o.contains("error") || token.empty() || session.empty())
        {
            log::warn("imagebam", "upload/session without data/session: HTTP " + std::to_string(r.status) + ", body: " + bamExcerpt(r.body));
            throw HostError::formatChanged(id(), "upload/session without data/session");
        }
        RemoteGallery g;
        g.extra["upload_token"] = token;
        g.extra["session"] = session;
        g.extra["content_type"] = contentType();
        g.extra["created_at"] = nowMs(); // diagnostics: how old a session is when ImageBam stops accepting it
        log::info("imagebam", std::string("new ") + (galleryTitle ? "gallery" : "standalone") + " upload session " + session.substr(0, std::min<size_t>(6, session.size())) + "…");
        return g;
    }

    RemoteGallery ImageBamProvider::createGallery(const std::string &title)
    {
        return requestSession(&title);
    }

    UploadedImage ImageBamProvider::upload(const std::string &path, const RemoteGallery *gallery, ProgressFn progress)
    {
        checkLocalFile(path);
        const RemoteGallery session = gallery ? *gallery : requestSession(nullptr);
        const std::string token = str(session.extra, "upload_token"), sessionId = str(session.extra, "session");
        if (token.empty() || sessionId.empty())
        {
            throw HostError(id(), HostError::Kind::LocalFile, "gallery record lacks upload_token/session");
        }
        const std::string name = fileName(path);
        const std::vector<MultipartField> fields = {
            {"_token", csrf()},
            {"data", token},
            {"files[0]", {}, path, name, mimeFor(path)},
        };
        const HttpResponse r = m_http.postMultipart(kBam + "/upload", fields, ajaxHeaders(), progress);
        if (!r.ok())
        {
            log::warn("imagebam", "upload of " + name + " failed: HTTP " + std::to_string(r.status) + ", " + bamSessionInfo(session, gallery != nullptr) + ", body: " + bamExcerpt(r.body));
            if (r.status == 419)
            {
                dropCsrf();
            }
            throw errorFromHttp(id(), r);
        }
        const Json o = parseJson(r.body);
        if (!o.contains("success"))
        {
            log::warn("imagebam", "upload of " + name + " not accepted: HTTP " + std::to_string(r.status) + ", " + bamSessionInfo(session, gallery != nullptr) + ", body: " + bamExcerpt(r.body));
            std::string msg = str(o, "message");
            if (msg.empty())
            {
                msg = str(o, "error");
            }
            if (msg.empty())
            {
                throw HostError::formatChanged(id(), "upload without 'success'");
            }
            throw HostError(id(), HostError::Kind::Rejected, msg);
        }
        // what did the host make of the file newest entry on the complete page
        const HttpResponse cr = m_http.get(kBam + "/upload/complete?session=" + sessionId);
        if (!cr.ok())
        {
            log::warn("imagebam", "upload/complete after " + name + " failed: HTTP " + std::to_string(cr.status) + ", " + bamSessionInfo(session, gallery != nullptr));
            throw errorFromHttp(id(), cr);
        }
        const auto entries = parseMediaList(cr.body);
        if (entries.empty())
        {
            throw HostError::formatChanged(id(), "no media list on upload/complete");
        }
        const MediaEntry &e = entries.front();
        if (e.title != name)
        {
            throw HostError::formatChanged(id(), "newest entry is '" + e.title + "', expected '" + name + "'");
        }
        const std::string galleryLink = parseGalleryLink(cr.body);
        const HttpResponse vr = m_http.get(e.pageUrl);
        if (!vr.ok())
        {
            log::warn("imagebam", "view page of " + name + " failed: HTTP " + std::to_string(vr.status) + " (" + urlPath(vr.url) + ")");
            throw errorFromHttp(id(), vr);
        }
        UploadedImage img;
        img.pageUrl = e.pageUrl;
        img.thumbUrl = e.thumbUrl;
        img.imageUrl = parseImagePage(vr.body);
        img.extra["duid"] = e.duid;
        if (!galleryLink.empty())
        {
            img.extra["gallery_url"] = galleryLink;
        }
        if (img.imageUrl.empty())
        {
            throw HostError::formatChanged(id(), isInterstitial(vr.body) ? "interstitial not bypassed" : "no direct link on /view page");
        }
        return img;
    }

    namespace
    {
        const std::string kCatboxApi = "https://catbox.moe/user/api.php";

        std::string catboxMessage(std::string s)
        {
            s = trim(s);
            for (char &c : s)
                if (c == '\r' || c == '\n' || c == '\t')
                {
                    c = ' ';
                }
            if (s.size() > 300)
            {
                s = s.substr(0, 300) + "...";
            }
            return s;
        }

        bool catboxTooLarge(const std::string &s)
        {
            return containsI(s, "too large") || containsI(s, "too big") || containsI(s, "size limit") || containsI(s, "exceeds");
        }

        // catbox returns these for temporary server/rate-limit/IP problems retrying later is the only thing the app can do (a known Catbox bug returns an empty body)
        bool catboxTransient(const std::string &s)
        {
            return containsI(s, "invalid uploader") || containsI(s, "rate limit") || containsI(s, "too many") || containsI(s, "try again") || containsI(s, "paused") || containsI(s, "temporarily") || containsI(s, "unavailable") || containsI(s, "server error");
        }

        bool catboxBadRequest(const std::string &s)
        {
            return containsI(s, "no files given") || containsI(s, "no request type");
        }
    }

    RemoteGallery CatboxProvider::createGallery(const std::string &)
    {
        throw HostError(id(), HostError::Kind::Unsupported, "galleries are local-only on Catbox");
    }

    UploadedImage CatboxProvider::upload(const std::string &path, const RemoteGallery *, ProgressFn progress)
    {
        checkLocalFile(path);
        // only video parts (checked above); no userhash: anonymous upload, the file bytes are stored unchanged
        const std::vector<MultipartField> fields = {
            {"reqtype", "fileupload"},
            {"fileToUpload", {}, path, fileName(path), mimeFor(path)},
        };
        const HttpResponse r = m_http.postMultipart(kCatboxApi, fields, {}, progress);
        if (!r.ok())
        {
            const std::string text = catboxMessage(r.body);
            if (catboxTooLarge(text))
            {
                throw HostError(id(), HostError::Kind::TooLarge, text);
            }
            if (catboxTransient(text))
            {
                throw HostError(id(), HostError::Kind::Transient, text);
            }
            if (catboxBadRequest(text))
            {
                throw HostError(id(), HostError::Kind::FormatChanged, text);
            }
            const HostError http = errorFromHttp(id(), r);
            throw HostError(id(), http.kind(), text.empty() ? http.message() : http.message() + ": " + text);
        }
        return parseUploadResponse(r.body);
    }

    UploadedImage CatboxProvider::parseUploadResponse(const std::string &body)
    {
        const std::string text = trim(body);
        if (startsWith(text, "https://files.catbox.moe/") && text.find_first_of(" \t\r\n") == std::string::npos)
        {
            UploadedImage img;
            img.imageUrl = text;
            return img;
        }
        if (text.empty())
        {
            // known catbox problem: the upload may be stored but the link is lost
            throw HostError("catbox", HostError::Kind::Transient, "Catbox returned no link (temporary Catbox server problem); it will be retried");
        }
        if (catboxTooLarge(text))
        {
            throw HostError("catbox", HostError::Kind::TooLarge, catboxMessage(text));
        }
        if (catboxTransient(text))
        {
            throw HostError("catbox", HostError::Kind::Transient, catboxMessage(text));
        }
        if (catboxBadRequest(text))
        {
            throw HostError("catbox", HostError::Kind::FormatChanged, catboxMessage(text));
        }
        throw HostError("catbox", HostError::Kind::Rejected, catboxMessage(text));
    }

    ProviderRegistry::ProviderRegistry()
    {
        m_providers.push_back(std::make_unique<PixhostProvider>());
        m_providers.push_back(std::make_unique<ImgboxProvider>());
        m_providers.push_back(std::make_unique<ImageBamProvider>());
        m_providers.push_back(std::make_unique<CatboxProvider>());
    }

    std::vector<std::string> ProviderRegistry::photoHostIds() const
    {
        std::vector<std::string> out;
        for (const auto &p : m_providers)
        {
            if (p->storesPhotos())
            {
                out.push_back(p->id());
            }
        }
        return out;
    }

    HostProvider *ProviderRegistry::get(const std::string &id) const
    {
        for (const auto &p : m_providers)
        {
            if (p->id() == id)
            {
                return p.get();
            }
        }
        return nullptr;
    }

    HostProvider *ProviderRegistry::photoHost(const std::string &id) const
    {
        HostProvider *p = get(id);
        return p && p->storesPhotos() ? p : nullptr;
    }

    void ProviderRegistry::replaceProvider(std::unique_ptr<HostProvider> provider)
    {
        const std::string id = provider->id();
        for (auto &p : m_providers)
        {
            if (p->id() == id)
            {
                p = std::move(provider);
                return;
            }
        }
        m_providers.push_back(std::move(provider));
    }

    void ProviderRegistry::setRating(ContentRating r)
    {
        for (const auto &p : m_providers)
        {
            p->setRating(r);
        }
    }

    int64_t ProviderRegistry::largestLimit(const std::vector<std::string> &hostIds) const
    {
        int64_t limit = 0;
        for (const auto &id : hostIds)
        {
            if (auto *p = photoHost(id))
            {
                limit = std::max(limit, p->maxFileSize());
            }
        }
        return limit > 0 ? limit : 10'000'000;
    }
}
