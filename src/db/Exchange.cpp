#include "core/Util.h"
#include "db/Database.h"
#include "db/Stmt.h"
#include <sqlite3.h>
#include <algorithm>

namespace cg
{
    namespace
    {
        const char *kFormat = "cloud-gallery-export";
        const char *kLegacyFormat = "bambox-export";

        std::string jstr(const Json &o, const char *k)
        {
            if (!o.is_object() || !o.contains(k))
            {
                return {};
            }
            const Json &v = o[k];
            return v.is_string() ? v.get<std::string>() : std::string();
        }

        int64_t jint(const Json &o, const char *k)
        {
            return o.is_object() && o.contains(k) && o[k].is_number() ? o[k].get<int64_t>() : 0;
        }

        bool isVideoHost(const std::string &hostId) { return hostId == kVideoHostId; }

        bool hasPhotoLink(const Json &image)
        {
            if (!image.contains("hosts") || !image["hosts"].is_array())
            {
                return false;
            }
            return std::any_of(image["hosts"].begin(), image["hosts"].end(), [](const Json &l)
            {
                const std::string hostId = jstr(l, "host_id");
                return !hostId.empty() && !isVideoHost(hostId);
            });
        }
    }

    Json Database::exportData(bool includeSecrets, int *imageCount) const
    {
        Json galleriesJson = Json::array();
        int images = 0;
        for (const GalleryRow &g : galleries())
        {
            Json hosts = Json::array();
            for (const auto &gh : galleryHosts(g.id))
            {
                if (isVideoHost(gh.hostId))
                {
                    continue;
                }
                Json h = {{"host_id", gh.hostId}, {"gallery_url", gh.galleryUrl}};
                if (includeSecrets)
                {
                    h["edit_url"] = gh.editUrl;
                    h["extra"] = gh.extra;
                }
                hosts.push_back(h);
            }
            const auto byImage = imageHostsForGallery(g.id);
            Json imgs = Json::array();
            for (const ImageRow &img : this->images(g.id))
            {
                const bool video = img.mime.rfind("video/", 0) == 0;
                Json item = {{"id", img.id}, {"position", img.position}, {"original_filename", img.originalFilename}, {"sha256", img.sha256}, {"mime", img.mime}, {"width", img.width}, {"height", img.height}, {"size_bytes", img.sizeBytes}, {"created_at", img.createdAt}};
                if (video)
                {
                    // one Catbox link per raw byte-range part
                    Json parts = Json::array();
                    const auto media = mediaParts(img.id);
                    const auto partLinks = partHostsForImage(img.id);
                    for (const MediaPart &part : media)
                    {
                        Json links = Json::array();
                        for (const auto &h : partLinks)
                        {
                            if (h.partId != part.id || !isVideoHost(h.hostId) || h.status != HostStatus::Ok || h.url.empty())
                            {
                                continue;
                            }
                            Json l = {{"host_id", h.hostId}, {"url", h.url}, {"page_url", h.pageUrl}, {"extra", h.extra}};
                            links.push_back(l);
                        }
                        Json p = {{"id", part.id}, {"part_index", part.partIndex}, {"offset_bytes", part.offsetBytes}, {"size_bytes", part.sizeBytes}, {"sha256", part.sha256}, {"hosts", links}};
                        parts.push_back(std::move(p));
                    }
                    if (parts.empty())
                    {
                        continue;
                    }
                    item["hosts"] = Json::array();
                    item["parts"] = std::move(parts);
                }
                else
                {
                    Json links = Json::array();
                    auto it = byImage.find(img.id);
                    if (it != byImage.end())
                    {
                        for (const auto &ih : it->second)
                        {
                            if (ih.status != HostStatus::Ok || isVideoHost(ih.hostId))
                            {
                                continue; // Catbox never holds photos
                            }
                            Json l = {{"host_id", ih.hostId}, {"image_url", ih.imageUrl}, {"thumb_url", ih.thumbUrl}, {"page_url", ih.pageUrl}, {"extra", ih.extra}};
                            if (!ih.variantSha.empty())
                            {
                                l["variant_sha"] = ih.variantSha;
                            }
                            if (includeSecrets && !ih.deleteUrl.empty())
                            {
                                l["delete_url"] = ih.deleteUrl;
                            }
                            links.push_back(l);
                        }
                    }
                    if (links.empty())
                    {
                        continue;
                    }
                    item["hosts"] = std::move(links);
                }
                imgs.push_back(std::move(item));
                ++images;
            }
            galleriesJson.push_back({{"id", g.id}, {"name", g.name}, {"created_at", g.createdAt}, {"updated_at", g.updatedAt}, {"position", g.position}, {"cover_image_id", g.coverImageId}, {"hosts", hosts}, {"images", imgs}});
        }
        if (imageCount)
        {
            *imageCount = images;
        }
        return {{"format", kFormat}, {"version", kExportVersion}, {"schema", kSchemaVersion}, {"exported_at", nowMs()}, {"includes_secrets", includeSecrets}, {"galleries", galleriesJson}};
    }

    bool Database::importData(const Json &data, ImportStats *stats, std::string *error)
    {
        const std::string format = jstr(data, "format");
        if (format != kFormat && format != kLegacyFormat)
        {
            if (error)
            {
                *error = "Not a Cloud Gallery export file";
            }
            return false;
        }
        if (jint(data, "version") > kExportVersion)
        {
            if (error)
            {
                *error = "This file was made by a newer Cloud Gallery – please update the app";
            }
            return false;
        }
        ImportStats st;
        Transaction tx(m_db);
        const Json gal = data.contains("galleries") && data["galleries"].is_array() ? data["galleries"] : Json::array();
        for (const Json &g : gal)
        {
            const std::string gid = jstr(g, "id");
            if (gid.empty())
            {
                continue;
            }
            const auto local = gallery(gid);
            if (!local)
            {
                Stmt(m_db,
                    "INSERT INTO galleries(id, name, created_at, updated_at, cover_image_id, position) VALUES(?,?,?,?,?,(SELECT COALESCE(MAX(position), -1) + 1 FROM galleries))")
                    .bind(gid, jstr(g, "name"), jint(g, "created_at"), jint(g, "updated_at"), Stmt::nullIfEmpty(jstr(g, "cover_image_id"))).run();
                ++st.galleriesAdded;
            }
            else if (jint(g, "updated_at") > local->updatedAt)
            {
                Stmt(m_db, "UPDATE galleries SET name=?, updated_at=?, cover_image_id=COALESCE(?, cover_image_id) WHERE id=?").bind(jstr(g, "name"), jint(g, "updated_at"), Stmt::nullIfEmpty(jstr(g, "cover_image_id")), gid).run();
                ++st.galleriesUpdated;
            }
            if (g.contains("hosts"))
            {
                for (const Json &h : g["hosts"])
                {
                    const std::string hostId = jstr(h, "host_id");
                    if (hostId.empty() || isVideoHost(hostId))
                    {
                        continue; // Catbox has no galleries and never holds photos
                    }
                    GalleryHostRow row = galleryHost(gid, hostId).value_or(GalleryHostRow{gid, hostId, {}, {}, Json::object()});
                    if (row.galleryUrl.empty())
                    {
                        row.galleryUrl = jstr(h, "gallery_url");
                    }
                    if (row.editUrl.empty())
                    {
                        row.editUrl = jstr(h, "edit_url");
                    }
                    if (row.extra.empty() && h.contains("extra") && h["extra"].is_object())
                    {
                        row.extra = h["extra"];
                    }
                    saveGalleryHost(row);
                }
            }
            const bool galleryIsNew = !local;
            if (!g.contains("images"))
            {
                continue;
            }
            for (const Json &im : g["images"])
            {
                const std::string iid = jstr(im, "id");
                if (iid.empty())
                {
                    continue;
                }
                const bool video = jstr(im, "mime").rfind("video/", 0) == 0;
                const bool known = image(iid).has_value();
                if (!known && !video && !hasPhotoLink(im))
                {
                    continue; // nothing to load it from (e.g. a photo that was only on Catbox)
                }
                if (!known)
                {
                    Stmt s(m_db, std::string("INSERT INTO images(id, gallery_id, position, original_filename, sha256, mime, width, height, size_bytes, created_at) VALUES(?,?,") + (galleryIsNew ? "?" : "(SELECT COALESCE(MAX(position), -1) + 1 FROM images WHERE gallery_id = ?)") + ",?,?,?,?,?,?,?)");
                    s.bind(iid, gid, galleryIsNew ? Stmt::Value(jint(im, "position")) : Stmt::Value(gid), jstr(im, "original_filename"), jstr(im, "sha256"), jstr(im, "mime"), jint(im, "width"), jint(im, "height"), jint(im, "size_bytes"), jint(im, "created_at"));
                    if (!s.run())
                    {
                        if (error)
                        {
                            *error = sqlite3_errmsg(m_db);
                        }
                        return false;
                    }
                    ++st.imagesAdded;
                }

                if (video)
                {
                    // split-video export: restore every ordered raw byte range and its independently stored links
                    if (im.contains("parts") && im["parts"].is_array())
                    {
                        for (const Json &p : im["parts"])
                        {
                            std::string partId = jstr(p, "id");
                            if (partId.empty())
                            {
                                partId = newUuid();
                            }
                            if (!mediaPart(partId))
                            {
                                Stmt ins(m_db, "INSERT INTO media_parts(id, image_id, part_index, offset_bytes, size_bytes, sha256) VALUES(?,?,?,?,?,?)");
                                if (!ins.bind(partId, iid, jint(p, "part_index"), jint(p, "offset_bytes"), jint(p, "size_bytes"), jstr(p, "sha256")).run())
                                {
                                                if (error)
                                    {
                                        *error = sqlite3_errmsg(m_db);
                                    }
                                    return false;
                                }
                            }
                            if (!p.contains("hosts") || !p["hosts"].is_array())
                            {
                                continue;
                            }
                            for (const Json &l : p["hosts"])
                            {
                                const std::string hostId = jstr(l, "host_id");
                                if (!isVideoHost(hostId))
                                {
                                    continue; // video parts live on Catbox only
                                }
                                std::string url = jstr(l, "url");
                                if (url.empty())
                                {
                                    url = jstr(l, "image_url");
                                }
                                const auto localPartHosts = partHosts(partId);
                                auto it = std::find_if(localPartHosts.begin(), localPartHosts.end(), [&](const PartHostRow &h) { return h.hostId == hostId; });
                                if (it != localPartHosts.end() && it->status == HostStatus::Ok && !it->url.empty())
                                {
                                    continue; // we already have a working part link
                                }
                                if (it == localPartHosts.end())
                                {
                                    addPartHost(partId, hostId);
                                }
                                PartHostRow r;
                                r.partId = partId;
                                r.hostId = hostId;
                                r.url = url;
                                r.pageUrl = jstr(l, "page_url").empty() ? url : jstr(l, "page_url");
                                r.status = HostStatus::Ok;
                                if (l.contains("extra") && l["extra"].is_object())
                                {
                                    r.extra = l["extra"];
                                }
                                savePartHost(r);
                                ++st.linksAdded;
                            }
                        }
                    }
                    continue;
                }

                const auto localHosts = imageHosts(iid);
                if (!im.contains("hosts"))
                {
                    continue;
                }
                for (const Json &l : im["hosts"])
                {
                    const std::string hostId = jstr(l, "host_id");
                    if (hostId.empty() || isVideoHost(hostId))
                    {
                        continue; // photo links on Catbox (older exports) are dropped
                    }
                    auto it = std::find_if(localHosts.begin(), localHosts.end(), [&](const ImageHostRow &h) { return h.hostId == hostId; });
                    if (it != localHosts.end() && it->status == HostStatus::Ok)
                    {
                        continue; // we already have a working link
                    }
                    if (it == localHosts.end())
                    {
                        Stmt(m_db, "INSERT INTO image_hosts(image_id, host_id, status) VALUES(?,?,'ok')").bind(iid, hostId).run();
                    }
                    ImageHostRow r;
                    r.imageId = iid;
                    r.hostId = hostId;
                    r.status = HostStatus::Ok;
                    r.imageUrl = jstr(l, "image_url");
                    r.thumbUrl = jstr(l, "thumb_url");
                    r.pageUrl = jstr(l, "page_url");
                    r.deleteUrl = jstr(l, "delete_url");
                    if (l.contains("extra") && l["extra"].is_object())
                    {
                        r.extra = l["extra"];
                    }
                    r.variantSha = jstr(l, "variant_sha");
                    saveImageHost(r);
                    ++st.linksAdded;
                }
            }
        }
        if (!tx.commit())
        {
            if (error)
            {
                *error = sqlite3_errmsg(m_db);
            }
            return false;
        }
        if (stats)
        {
            *stats = st;
        }
        return true;
    }
}
