#include "db/Database.h"
#include "core/Log.h"
#include "core/Util.h"
#include "db/Stmt.h"
#include <sqlite3.h>
#include <algorithm>
#include <chrono>
#include <set>

namespace cg
{
    namespace
    {
        const char *kSchemaV1[] =
        {
            R"(CREATE TABLE galleries(id TEXT PRIMARY KEY, name TEXT NOT NULL, created_at INTEGER NOT NULL, updated_at INTEGER NOT NULL, cover_image_id TEXT))",
            R"(CREATE TABLE gallery_hosts(gallery_id TEXT NOT NULL REFERENCES galleries(id) ON DELETE CASCADE, host_id TEXT NOT NULL, gallery_url TEXT, edit_url TEXT, extra_json TEXT, PRIMARY KEY(gallery_id, host_id)))",
            R"(CREATE TABLE images(id TEXT PRIMARY KEY, gallery_id TEXT NOT NULL REFERENCES galleries(id) ON DELETE CASCADE, position INTEGER NOT NULL, original_filename TEXT NOT NULL, sha256 TEXT NOT NULL, mime TEXT, width INTEGER, height INTEGER, size_bytes INTEGER, created_at INTEGER NOT NULL, staged_path TEXT))",
            R"(CREATE INDEX images_gallery ON images(gallery_id, position))",
            R"(CREATE TABLE image_hosts(image_id TEXT NOT NULL REFERENCES images(id) ON DELETE CASCADE, host_id TEXT NOT NULL, image_url TEXT, thumb_url TEXT, page_url TEXT, delete_url TEXT, extra_json TEXT, status TEXT NOT NULL DEFAULT 'pending', error TEXT, attempts INTEGER NOT NULL DEFAULT 0, next_attempt_at INTEGER, PRIMARY KEY(image_id, host_id)))",
            R"(CREATE INDEX image_hosts_status ON image_hosts(status))",
        };

        const char *kImageCols = "id, gallery_id, position, original_filename, sha256, mime, width, height, size_bytes, created_at, staged_path";
        const char *kHostCols = "ih.image_id, ih.host_id, ih.image_url, ih.thumb_url, ih.page_url, ih.delete_url, ih.extra_json, " "ih.status, ih.error, ih.attempts, ih.next_attempt_at, ih.variant_sha, ih.variant_path, ih.too_large";
        const char *kPartCols = "id, image_id, part_index, offset_bytes, size_bytes, sha256";
        const char *kPartHostCols = "part_id, host_id, url, page_url, extra_json, status, error, attempts, next_attempt_at";

        ImageRow readImage(Stmt &s, int c = 0) // kImageCols starting at column c
        {
            ImageRow r;
            r.id = s.text(c);
            r.galleryId = s.text(c + 1);
            r.position = s.int32(c + 2);
            r.originalFilename = s.text(c + 3);
            r.sha256 = s.text(c + 4);
            r.mime = s.text(c + 5);
            r.width = s.int32(c + 6);
            r.height = s.int32(c + 7);
            r.sizeBytes = s.int64(c + 8);
            r.createdAt = s.int64(c + 9);
            r.stagedPath = s.text(c + 10);
            return r;
        }

        Json parseExtra(const std::string &s)
        {
            if (s.empty())
            {
                return Json::object();
            }
            Json j = Json::parse(s, nullptr, false);
            return j.is_discarded() || !j.is_object() ? Json::object() : j;
        }

        MediaPart readMediaPart(Stmt &s)
        {
            MediaPart p;
            p.id = s.text(0);
            p.imageId = s.text(1);
            p.partIndex = s.int32(2);
            p.offsetBytes = s.int64(3);
            p.sizeBytes = s.int64(4);
            p.sha256 = s.text(5);
            return p;
        }

        PartHostRow readPartHost(Stmt &s)
        {
            PartHostRow r;
            r.partId = s.text(0);
            r.hostId = s.text(1);
            r.url = s.text(2);
            r.pageUrl = s.text(3);
            r.extra = parseExtra(s.text(4));
            r.status = s.text(5);
            r.error = s.text(6);
            r.attempts = s.int32(7);
            r.nextAttemptAt = s.int64(8);
            return r;
        }

        ImageHostRow readHost(Stmt &s)
        {
            ImageHostRow r;
            r.imageId = s.text(0);
            r.hostId = s.text(1);
            r.imageUrl = s.text(2);
            r.thumbUrl = s.text(3);
            r.pageUrl = s.text(4);
            r.deleteUrl = s.text(5);
            r.extra = parseExtra(s.text(6));
            r.status = s.text(7);
            r.error = s.text(8);
            r.attempts = s.int32(9);
            r.nextAttemptAt = s.int64(10);
            r.variantSha = s.text(11);
            r.variantPath = s.text(12);
            r.tooLarge = s.int32(13);
            return r;
        }

        std::string dumpExtra(const Json &j)
        {
            return j.empty() ? std::string() : j.dump();
        }
    }

    Database::~Database()
    {
        stopCheckpointer();
        if (m_db)
        {
            sqlite3_close(m_db);
        }
    }

    void Database::startCheckpointer(const std::string &path)
    {
        stopCheckpointer(); // opened again: one checkpointer at a time
        m_cpStop = false;
        exec("PRAGMA wal_autocheckpoint = 0"); // the main connection never checkpoints by itself
        m_checkpointer = std::thread([this, path]
        {
            sqlite3 *db = nullptr;
            if (sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK)
            {
                log::warn("db", "checkpoint connection: " + std::string(db ? sqlite3_errmsg(db) : "cannot open"));
                sqlite3_close(db);
                return;
            }
            sqlite3_busy_timeout(db, 2000);
            std::unique_lock l(m_cpMutex);
            for (;;)
            {
                const bool stop = m_cpCv.wait_for(l, std::chrono::seconds(2), [this] { return m_cpStop; });
                l.unlock();
                // PASSIVE: copies what it can without waiting for or blocking the app's reads and writes
                sqlite3_wal_checkpoint_v2(db, nullptr, SQLITE_CHECKPOINT_PASSIVE, nullptr, nullptr);
                l.lock();
                if (stop)
                {
                    break;
                }
            }
            l.unlock();
            sqlite3_close(db);
        });
    }

    void Database::stopCheckpointer()
    {
        if (!m_checkpointer.joinable())
        {
            return;
        }
        {
            std::lock_guard l(m_cpMutex);
            m_cpStop = true;
        }
        m_cpCv.notify_all();
        m_checkpointer.join();
    }

    bool Database::exec(const char *sql) const
    {
        char *err = nullptr;
        if (sqlite3_exec(m_db, sql, nullptr, nullptr, &err) != SQLITE_OK)
        {
            log::warn("db", std::string("SQL error: ") + (err ? err : "?"));
            sqlite3_free(err);
            return false;
        }
        return true;
    }

    bool Database::open(const std::string &path, std::string *error)
    {
        if (sqlite3_open(path.c_str(), &m_db) != SQLITE_OK)
        {
            if (error)
            {
                *error = sqlite3_errmsg(m_db);
            }
            return false;
        }
        exec("PRAGMA foreign_keys = ON");
        exec("PRAGMA journal_mode = WAL");
        exec("PRAGMA synchronous = NORMAL");
        if (!migrate(error))
        {
            return false;
        }
        startCheckpointer(path);
        return true;
    }

    bool Database::migrate(std::string *error)
    {
        exec("CREATE TABLE IF NOT EXISTS schema_version(v INTEGER NOT NULL)");
        int version = 0;
        {
            Stmt s(m_db, "SELECT v FROM schema_version");
            if (s.step())
            {
                version = s.int32(0);
            }
            else
            {
                exec("INSERT INTO schema_version(v) VALUES(0)");
            }
        }
        m_upgradedFrom = version < kSchemaVersion ? version : -1;
        if (version > kSchemaVersion)
        {
            if (error)
            {
                *error = "database was created by a newer Cloud Gallery (schema " + std::to_string(version) + ")";
            }
            return false;
        }
        auto step = [&](int to, std::vector<const char *> stmts)
        {
            Transaction tx(m_db);
            bool ok = tx.open();
            for (const char *sql : stmts)
            {
                ok = ok && exec(sql);
            }
            ok = ok && exec(("UPDATE schema_version SET v = " + std::to_string(to)).c_str()) && tx.commit();
            if (!ok)
            {
                if (error)
                {
                    *error = std::string("migration to v") + std::to_string(to) + " failed: " + sqlite3_errmsg(m_db);
                }
                return false;
            }
            log::info("db", "schema migrated to v" + std::to_string(to));
            return true;
        };
        if (version < 1 && !step(1, std::vector<const char *>(std::begin(kSchemaV1), std::end(kSchemaV1))))
        {
            return false;
        }
        if (version < 2 && !step(2, {"ALTER TABLE galleries ADD COLUMN position INTEGER NOT NULL DEFAULT 0", "UPDATE galleries SET position = (SELECT COUNT(*) FROM galleries g2 WHERE g2.updated_at > galleries.updated_at)"}))
        {
            return false;
        }
        if (version < 3 && !step(3, {"ALTER TABLE image_hosts ADD COLUMN variant_sha TEXT", "ALTER TABLE image_hosts ADD COLUMN variant_path TEXT", "ALTER TABLE image_hosts ADD COLUMN too_large INTEGER NOT NULL DEFAULT 0"}))
        {
            return false;
        }
        if (version < 4 && !step(4,
        {
            R"(CREATE TABLE media_parts(id TEXT PRIMARY KEY, image_id TEXT NOT NULL REFERENCES images(id) ON DELETE CASCADE, part_index INTEGER NOT NULL, offset_bytes INTEGER NOT NULL, size_bytes INTEGER NOT NULL, sha256 TEXT NOT NULL))", "CREATE UNIQUE INDEX media_parts_image_index ON media_parts(image_id, part_index)",
            R"(CREATE TABLE part_hosts(part_id TEXT NOT NULL REFERENCES media_parts(id) ON DELETE CASCADE, host_id TEXT NOT NULL, url TEXT, page_url TEXT, extra_json TEXT, status TEXT NOT NULL DEFAULT 'pending', error TEXT, attempts INTEGER NOT NULL DEFAULT 0, next_attempt_at INTEGER, PRIMARY KEY(part_id, host_id)))",
            "CREATE INDEX part_hosts_status ON part_hosts(status)",
        }))
        {
            return false;
        }
        // v5: Catbox stores video parts only. Its photo copies and gallery entries go; photos left with fewer than 2 copies are queued again on the photo hosts after opening (App::init). Videos keep their copies in part_hosts only.
        if (version < 5 && !step(5,
        {
            "DELETE FROM image_hosts WHERE host_id = 'catbox'",
            "DELETE FROM gallery_hosts WHERE host_id = 'catbox'",
            "DELETE FROM image_hosts WHERE image_id IN (SELECT id FROM images WHERE COALESCE(mime, '') LIKE 'video/%')",
            "DELETE FROM part_hosts WHERE host_id <> 'catbox'",
            // size refusals of photos that are already on >= 2 other hosts are not failures
            "UPDATE image_hosts SET status = 'skipped', error = 'Too large for this host – skipped, the image is on ' || (SELECT COUNT(*) FROM image_hosts o WHERE o.image_id = image_hosts.image_id AND o.status = 'ok') || ' other hosts' WHERE status = 'failed' AND too_large > 0 AND (SELECT COUNT(*) FROM image_hosts o WHERE o.image_id = image_hosts.image_id AND o.status = 'ok') >= 2",
        }))
        {
            return false;
        }
        // v6: duplicate check by content when adding files
        if (version < 6 && !step(6, {"CREATE INDEX IF NOT EXISTS images_sha ON images(sha256)"}))
        {
            return false;
        }
        // v7: the scheduler reads due jobs per host (thousands of queued uploads)
        if (version < 7 && !step(7, {"CREATE INDEX IF NOT EXISTS image_hosts_host_status ON image_hosts(host_id, status)"}))
        {
            return false;
        }
        return true;
    }

    std::vector<GalleryRow> Database::galleries() const
    {
        Stmt s(m_db,
            "SELECT g.id, g.name, g.created_at, g.updated_at, g.cover_image_id, g.position,"
            " (SELECT COUNT(*) FROM images i WHERE i.gallery_id = g.id),"
            " (SELECT COUNT(*) FROM image_hosts ih JOIN images i ON i.id = ih.image_id"
            "   WHERE i.gallery_id = g.id AND ih.status IN ('pending','uploading')) +"
            " (SELECT COUNT(*) FROM part_hosts ph JOIN media_parts p ON p.id = ph.part_id JOIN images i ON i.id = p.image_id"
            "   WHERE i.gallery_id = g.id AND ph.status IN ('pending','uploading'))"
            " FROM galleries g ORDER BY g.position, g.created_at"
        );
        std::vector<GalleryRow> out;
        while (s.step())
        {
            GalleryRow r;
            r.id = s.text(0);
            r.name = s.text(1);
            r.createdAt = s.int64(2);
            r.updatedAt = s.int64(3);
            r.coverImageId = s.text(4);
            r.position = s.int32(5);
            r.imageCount = s.int32(6);
            r.pendingCount = s.int32(7);
            out.push_back(std::move(r));
        }
        // failed copies per gallery, split like statusCounts(): a problem only when an item can no longer reach its
        // minimum (photos 2 copies, video parts 1), otherwise a warning
        std::map<std::string, std::pair<int, int>> failed; // gallery -> (failed, warning)
        auto count = [&](const char *sql, int64_t minCopies)
        {
            Stmt f(m_db, sql);
            f.bind(minCopies, minCopies);
            while (f.step())
            {
                auto &c = failed[f.text(0)];
                c.first += f.int32(1);
                c.second += f.int32(2);
            }
        };
        count("SELECT gallery_id, SUM(CASE WHEN o + a < MIN(?, n) THEN f ELSE 0 END), SUM(CASE WHEN o + a >= MIN(?, n) THEN f ELSE 0 END) FROM "
              "(SELECT i.gallery_id AS gallery_id, SUM(ih.status = 'failed') AS f, SUM(ih.status = 'ok') AS o, SUM(ih.status IN ('pending','uploading')) AS a, COUNT(*) AS n "
              "FROM image_hosts ih JOIN images i ON i.id = ih.image_id GROUP BY ih.image_id HAVING SUM(ih.status = 'failed') > 0) GROUP BY gallery_id",
            kMinPhotoCopies);
        count("SELECT gallery_id, SUM(CASE WHEN o + a < MIN(?, n) THEN f ELSE 0 END), SUM(CASE WHEN o + a >= MIN(?, n) THEN f ELSE 0 END) FROM "
              "(SELECT i.gallery_id AS gallery_id, SUM(ph.status = 'failed') AS f, SUM(ph.status = 'ok') AS o, SUM(ph.status IN ('pending','uploading')) AS a, COUNT(*) AS n "
              "FROM part_hosts ph JOIN media_parts p ON p.id = ph.part_id JOIN images i ON i.id = p.image_id GROUP BY ph.part_id HAVING SUM(ph.status = 'failed') > 0) GROUP BY gallery_id",
            1);
        for (GalleryRow &r : out)
        {
            if (auto it = failed.find(r.id); it != failed.end())
            {
                r.failedCount = it->second.first;
                r.warningCount = it->second.second;
            }
        }
        return out;
    }

    std::optional<GalleryRow> Database::gallery(const std::string &id) const
    {
        for (auto &g : galleries())
        {
            if (g.id == id)
            {
                return g;
            }
        }
        return std::nullopt;
    }

    GalleryRow Database::createGallery(const std::string &name, const std::vector<std::string> &hostIds)
    {
        GalleryRow r;
        r.id = newUuid();
        r.name = name;
        r.createdAt = r.updatedAt = nowMs();
        Transaction tx(m_db);
        Stmt(m_db, "INSERT INTO galleries(id, name, created_at, updated_at, position) " "VALUES(?,?,?,?,(SELECT COALESCE(MAX(position), -1) + 1 FROM galleries))").bind(r.id, name, r.createdAt, r.updatedAt).run();
        for (const auto &h : hostIds)
        {
            Stmt(m_db, "INSERT INTO gallery_hosts(gallery_id, host_id) VALUES(?,?)").bind(r.id, h).run();
        }
        tx.commit();
        return r;
    }

    void Database::renameGallery(const std::string &id, const std::string &name)
    {
        Stmt(m_db, "UPDATE galleries SET name = ?, updated_at = ? WHERE id = ?").bind(name, nowMs(), id).run();
    }

    void Database::deleteGallery(const std::string &id)
    {
        Stmt(m_db, "DELETE FROM galleries WHERE id = ?").bind(id).run();
    }

    void Database::setCover(const std::string &galleryId, const std::string &imageId)
    {
        Stmt(m_db, "UPDATE galleries SET cover_image_id = ?, updated_at = ? WHERE id = ?").bind(imageId, nowMs(), galleryId).run();
    }

    void Database::setGalleryOrder(const std::vector<std::string> &ids)
    {
        Transaction tx(m_db);
        for (size_t i = 0; i < ids.size(); ++i)
        {
            Stmt(m_db, "UPDATE galleries SET position = ? WHERE id = ?").bind(int64_t(i), ids[i]).run();
        }
        tx.commit();
    }

    void Database::touchGallery(const std::string &galleryId)
    {
        Stmt(m_db, "UPDATE galleries SET updated_at = ? WHERE id = ?").bind(nowMs(), galleryId).run();
    }

    std::vector<std::string> Database::galleryHostIds(const std::string &galleryId) const
    {
        std::vector<std::string> out;
        for (const auto &h : galleryHosts(galleryId))
            out.push_back(h.hostId);
        return out;
    }

    std::vector<GalleryHostRow> Database::galleryHosts(const std::string &galleryId) const
    {
        Stmt s(m_db, "SELECT gallery_id, host_id, gallery_url, edit_url, extra_json FROM gallery_hosts WHERE gallery_id = ? ORDER BY rowid");
        s.bind(galleryId);
        std::vector<GalleryHostRow> out;
        while (s.step())
        {
            out.push_back({s.text(0), s.text(1), s.text(2), s.text(3), parseExtra(s.text(4))});
        }
        return out;
    }

    std::optional<GalleryHostRow> Database::galleryHost(const std::string &galleryId, const std::string &hostId) const
    {
        for (auto &h : galleryHosts(galleryId))
        {
            if (h.hostId == hostId)
            {
                return h;
            }
        }
        return std::nullopt;
    }

    void Database::saveGalleryHost(const GalleryHostRow &r)
    {
        Stmt(m_db,
            "INSERT INTO gallery_hosts(gallery_id, host_id, gallery_url, edit_url, extra_json) VALUES(?,?,?,?,?) "
            "ON CONFLICT(gallery_id, host_id) DO UPDATE SET gallery_url=excluded.gallery_url, "
            "edit_url=excluded.edit_url, extra_json=excluded.extra_json")
            .bind(r.galleryId, r.hostId, r.galleryUrl, r.editUrl, Stmt::nullIfEmpty(dumpExtra(r.extra))).run();
    }

    int Database::setGalleryHosts(const std::string &galleryId, const std::vector<std::string> &hostIds)
    {
        const std::vector<std::string> before = galleryHostIds(galleryId);
        int queued = 0;
        Transaction tx(m_db);
        for (const std::string &h : before)
        {
            if (std::find(hostIds.begin(), hostIds.end(), h) == hostIds.end())
            {
                Stmt(m_db, "DELETE FROM gallery_hosts WHERE gallery_id = ? AND host_id = ?").bind(galleryId, h).run();
                Stmt(m_db, "DELETE FROM image_hosts WHERE host_id = ? AND status IN ('pending','failed') AND image_id IN (SELECT id FROM images WHERE gallery_id = ?)").bind(h, galleryId).run();
            }
        }
        for (const std::string &h : hostIds)
        {
            if (std::find(before.begin(), before.end(), h) != before.end())
            {
                continue;
            }
            Stmt(m_db, "INSERT OR IGNORE INTO gallery_hosts(gallery_id, host_id) VALUES(?,?)").bind(galleryId, h).run();
            // photos only: videos go to Catbox, never to a photo host
            Stmt(m_db, "INSERT OR IGNORE INTO image_hosts(image_id, host_id, status) SELECT id, ?, 'pending' FROM images WHERE gallery_id = ? AND (mime IS NULL OR mime NOT LIKE 'video/%')").bind(h, galleryId).run();
            queued += sqlite3_changes(m_db);
        }
        tx.commit();
        touchGallery(galleryId);
        return queued;
    }

    std::vector<ImageRow> Database::images(const std::string &galleryId) const
    {
        Stmt s(m_db, std::string("SELECT ") + kImageCols + " FROM images WHERE gallery_id = ? ORDER BY position, created_at");
        s.bind(galleryId);
        std::vector<ImageRow> out;
        while (s.step())
        {
            out.push_back(readImage(s));
        }
        return out;
    }

    std::vector<ImageRow> Database::allImages() const
    {
        Stmt s(m_db, std::string("SELECT ") + kImageCols + " FROM images");
        std::vector<ImageRow> out;
        while (s.step())
        {
            out.push_back(readImage(s));
        }
        return out;
    }

    std::optional<ImageRow> Database::image(const std::string &id) const
    {
        Stmt s(m_db, std::string("SELECT ") + kImageCols + " FROM images WHERE id = ?");
        s.bind(id);
        if (s.step())
        {
            return readImage(s);
        }
        return std::nullopt;
    }

    std::vector<ImageRow> Database::imagesWithSha(const std::string &sha256) const
    {
        Stmt s(m_db, std::string("SELECT ") + kImageCols + " FROM images WHERE sha256 = ?");
        s.bind(sha256);
        std::vector<ImageRow> out;
        while (s.step())
        {
            out.push_back(readImage(s));
        }
        return out;
    }

    void Database::insertImage(ImageRow &r, const std::vector<std::string> &hostIds)
    {
        std::vector<ImageRow> rows{r};
        insertImages(rows, hostIds);
        r = rows.front();
    }

    void Database::insertImages(std::vector<ImageRow> &rows, const std::vector<std::string> &hostIds)
    {
        if (rows.empty())
        {
            return;
        }
        Transaction tx(m_db);
        std::map<std::string, int> nextPosition; // per gallery
        Stmt insImage(m_db, std::string("INSERT INTO images(") + kImageCols + ") VALUES(?,?,?,?,?,?,?,?,?,?,?)");
        Stmt insHost(m_db, "INSERT INTO image_hosts(image_id, host_id, status) VALUES(?,?,'pending')");
        for (ImageRow &r : rows)
        {
            auto pos = nextPosition.find(r.galleryId);
            if (pos == nextPosition.end())
            {
                Stmt p(m_db, "SELECT COALESCE(MAX(position), -1) + 1 FROM images WHERE gallery_id = ?");
                p.bind(r.galleryId);
                pos = nextPosition.emplace(r.galleryId, p.step() ? p.int32(0) : 0).first;
            }
            r.position = pos->second++;
            if (r.id.empty())
            {
                r.id = newUuid();
            }
            r.createdAt = nowMs();
            insImage.reset();
            insImage.bind(r.id, r.galleryId, int64_t(r.position), r.originalFilename, r.sha256, r.mime, int64_t(r.width), int64_t(r.height), r.sizeBytes, r.createdAt, Stmt::nullIfEmpty(r.stagedPath)).run();
            for (const auto &h : hostIds)
            {
                insHost.reset();
                insHost.bind(r.id, h).run();
            }
        }
        for (const auto &[galleryId, pos] : nextPosition)
        {
            const auto first = std::find_if(rows.begin(), rows.end(), [&](const ImageRow &r) { return r.galleryId == galleryId; });
            Stmt(m_db, "UPDATE galleries SET cover_image_id = COALESCE(cover_image_id, ?), updated_at = ? WHERE id = ?").bind(first->id, nowMs(), galleryId).run();
        }
        tx.commit();
    }

    void Database::insertVideo(ImageRow &r, std::vector<MediaPart> parts)
    {
        Transaction tx(m_db);
        if (r.id.empty())
        {
            r.id = newUuid();
        }
        if (r.createdAt == 0)
        {
            r.createdAt = nowMs();
        }
        {
            Stmt p(m_db, "SELECT COALESCE(MAX(position), -1) + 1 FROM images WHERE gallery_id = ?");
            p.bind(r.galleryId);
            r.position = p.step() ? p.int32(0) : 0;
        }
        Stmt insImage(m_db, std::string("INSERT INTO images(") + kImageCols + ") VALUES(?,?,?,?,?,?,?,?,?,?,?)");
        insImage.bind(r.id, r.galleryId, int64_t(r.position), r.originalFilename, r.sha256, r.mime, int64_t(r.width), int64_t(r.height), r.sizeBytes, r.createdAt, Stmt::nullIfEmpty(r.stagedPath)).run();
        Stmt insPart(m_db, std::string("INSERT INTO media_parts(") + kPartCols + ") VALUES(?,?,?,?,?,?)");
        Stmt insHost(m_db, "INSERT INTO part_hosts(part_id, host_id, status) VALUES(?,?,'pending')");
        for (MediaPart &part : parts)
        {
            if (part.id.empty())
            {
                part.id = newUuid();
            }
            part.imageId = r.id;
            insPart.reset();
            insPart.bind(part.id, part.imageId, part.partIndex, part.offsetBytes, part.sizeBytes, part.sha256).run();
            insHost.reset();
            insHost.bind(part.id, kVideoHostId).run();
        }
        Stmt(m_db, "UPDATE galleries SET cover_image_id = COALESCE(cover_image_id, ?), updated_at = ? WHERE id = ?").bind(r.id, nowMs(), r.galleryId).run();
        tx.commit();
    }

    void Database::removeImage(const std::string &id)
    {
        const auto img = image(id);
        if (!img)
        {
            return;
        }
        Transaction tx(m_db);
        Stmt(m_db, "DELETE FROM images WHERE id = ?").bind(id).run();
        Stmt(m_db, "UPDATE galleries SET cover_image_id = (SELECT id FROM images WHERE gallery_id = ? ORDER BY position LIMIT 1) " "WHERE id = ? AND (cover_image_id IS NULL OR cover_image_id = ?)").bind(img->galleryId, img->galleryId, id).run();
        tx.commit();
        touchGallery(img->galleryId);
    }

    int Database::moveImages(const std::vector<std::string> &ids, const std::string &galleryId)
    {
        if (!gallery(galleryId))
        {
            return 0;
        }
        Transaction tx(m_db);
        std::set<std::string> sources;
        int moved = 0;
        for (const std::string &id : ids)
        {
            const auto img = image(id);
            if (!img || img->galleryId == galleryId)
            {
                continue;
            }
            Stmt(m_db, "UPDATE images SET gallery_id = ?1, position = (SELECT COALESCE(MAX(position), -1) + 1 FROM images WHERE gallery_id = ?1) WHERE id = ?2").bind(galleryId, id).run();
            sources.insert(img->galleryId);
            ++moved;
        }
        // a moved cover is replaced by the first image left; the target takes one if it had none
        for (const std::string &g : sources)
        {
            Stmt(m_db, "UPDATE galleries SET cover_image_id = (SELECT id FROM images WHERE gallery_id = ?1 ORDER BY position LIMIT 1), updated_at = ?2 WHERE id = ?1 AND (cover_image_id IS NULL OR cover_image_id NOT IN (SELECT id FROM images WHERE gallery_id = ?1))").bind(g, nowMs()).run();
            touchGallery(g);
        }
        Stmt(m_db, "UPDATE galleries SET cover_image_id = COALESCE(cover_image_id, (SELECT id FROM images WHERE gallery_id = ?1 ORDER BY position LIMIT 1)), updated_at = ?2 WHERE id = ?1").bind(galleryId, nowMs()).run();
        tx.commit();
        return moved;
    }

    void Database::renameImage(const std::string &id, const std::string &filename)
    {
        const auto img = image(id);
        if (!img)
        {
            return;
        }
        Stmt(m_db, "UPDATE images SET original_filename = ? WHERE id = ?").bind(filename, id).run();
        touchGallery(img->galleryId);
    }

    void Database::setImageOrder(const std::string &galleryId, const std::vector<std::string> &ids)
    {
        Transaction tx(m_db);
        for (size_t i = 0; i < ids.size(); ++i)
        {
            Stmt(m_db, "UPDATE images SET position = ? WHERE id = ? AND gallery_id = ?").bind(int64_t(i), ids[i], galleryId).run();
        }
        tx.commit();
        touchGallery(galleryId);
    }

    void Database::clearStaged(const std::string &imageId)
    {
        Stmt(m_db, "UPDATE images SET staged_path = NULL WHERE id = ?").bind(imageId).run();
    }

    std::vector<ImageHostRow> Database::imageHosts(const std::string &imageId) const
    {
        Stmt s(m_db, std::string("SELECT ") + kHostCols + " FROM image_hosts ih WHERE ih.image_id = ? ORDER BY rowid");
        s.bind(imageId);
        std::vector<ImageHostRow> out;
        while (s.step())
        {
            out.push_back(readHost(s));
        }
        return out;
    }

    std::map<std::string, std::vector<ImageHostRow>> Database::imageHostsForGallery(const std::string &galleryId) const
    {
        Stmt s(m_db, std::string("SELECT ") + kHostCols + " FROM image_hosts ih JOIN images i ON i.id = ih.image_id WHERE i.gallery_id = ? ORDER BY ih.rowid");
        s.bind(galleryId);
        std::map<std::string, std::vector<ImageHostRow>> out;
        while (s.step())
        {
            ImageHostRow r = readHost(s);
            out[r.imageId].push_back(std::move(r));
        }
        return out;
    }

    std::vector<ImageHostRow> Database::allImageHosts() const
    {
        Stmt s(m_db, std::string("SELECT ") + kHostCols + " FROM image_hosts ih");
        std::vector<ImageHostRow> out;
        while (s.step())
        {
            out.push_back(readHost(s));
        }
        return out;
    }

    bool Database::ensureImageHost(const std::string &imageId, const std::string &hostId)
    {
        const int64_t before = sqlite3_total_changes(m_db);
        Stmt(m_db, "INSERT OR IGNORE INTO image_hosts(image_id, host_id, status) VALUES(?,?,'pending')").bind(imageId, hostId).run();
        return sqlite3_total_changes(m_db) > before;
    }

    void Database::saveImageHost(const ImageHostRow &r)
    {
        Stmt(m_db,
            "UPDATE image_hosts SET image_url=?, thumb_url=?, page_url=?, delete_url=?, extra_json=?, status=?, error=?, "
            "attempts=?, next_attempt_at=?, variant_sha=?, variant_path=?, too_large=? WHERE image_id=? AND host_id=?")
            .bind(r.imageUrl, r.thumbUrl, r.pageUrl, r.deleteUrl, Stmt::nullIfEmpty(dumpExtra(r.extra)), r.status, Stmt::nullIfEmpty(r.error), int64_t(r.attempts), r.nextAttemptAt ? Stmt::Value(r.nextAttemptAt) : Stmt::Value(), Stmt::nullIfEmpty(r.variantSha), Stmt::nullIfEmpty(r.variantPath), int64_t(r.tooLarge), r.imageId, r.hostId).run();
    }

    std::vector<MediaPart> Database::mediaParts(const std::string &imageId) const
    {
        Stmt s(m_db, std::string("SELECT ") + kPartCols + " FROM media_parts WHERE image_id = ? ORDER BY part_index");
        s.bind(imageId);
        std::vector<MediaPart> out;
        while (s.step())
        {
            out.push_back(readMediaPart(s));
        }
        return out;
    }

    std::optional<MediaPart> Database::mediaPart(const std::string &partId) const
    {
        Stmt s(m_db, std::string("SELECT ") + kPartCols + " FROM media_parts WHERE id = ?");
        s.bind(partId);
        if (s.step())
        {
            return readMediaPart(s);
        }
        return std::nullopt;
    }

    void Database::insertMediaParts(const std::vector<MediaPart> &parts)
    {
        if (parts.empty())
        {
            return;
        }
        Transaction tx(m_db);
        Stmt ins(m_db, std::string("INSERT INTO media_parts(") + kPartCols + ") VALUES(?,?,?,?,?,?)");
        for (const MediaPart &p : parts)
        {
            ins.reset();
            ins.bind(p.id.empty() ? newUuid() : p.id, p.imageId, p.partIndex, p.offsetBytes, p.sizeBytes, p.sha256).run();
        }
        tx.commit();
    }

    std::vector<PartHostRow> Database::partHosts(const std::string &partId) const
    {
        Stmt s(m_db, std::string("SELECT ") + kPartHostCols + " FROM part_hosts WHERE part_id = ? ORDER BY rowid");
        s.bind(partId);
        std::vector<PartHostRow> out;
        while (s.step())
        {
            out.push_back(readPartHost(s));
        }
        return out;
    }

    std::vector<PartHostRow> Database::partHostsForImage(const std::string &imageId) const
    {
        Stmt s(m_db, std::string("SELECT ph.part_id, ph.host_id, ph.url, ph.page_url, ph.extra_json, ph.status, ph.error, ph.attempts, ph.next_attempt_at ") + "FROM part_hosts ph JOIN media_parts p ON p.id = ph.part_id WHERE p.image_id = ? ORDER BY p.part_index, ph.rowid");
        s.bind(imageId);
        std::vector<PartHostRow> out;
        while (s.step())
        {
            out.push_back(readPartHost(s));
        }
        return out;
    }

    void Database::addPartHost(const std::string &partId, const std::string &hostId)
    {
        Stmt(m_db, "INSERT INTO part_hosts(part_id, host_id, status) VALUES(?,?,'pending')").bind(partId, hostId).run();
    }

    void Database::savePartHost(const PartHostRow &r)
    {
        Stmt(m_db,
            "UPDATE part_hosts SET url=?, page_url=?, extra_json=?, status=?, error=?, attempts=?, next_attempt_at=? WHERE part_id=? AND host_id=?")
            .bind(Stmt::nullIfEmpty(r.url), Stmt::nullIfEmpty(r.pageUrl), Stmt::nullIfEmpty(dumpExtra(r.extra)), r.status, Stmt::nullIfEmpty(r.error), int64_t(r.attempts), r.nextAttemptAt ? Stmt::Value(r.nextAttemptAt) : Stmt::Value(), r.partId, r.hostId).run();
    }

    std::vector<PartHostRow> Database::openPartJobs() const
    {
        Stmt s(m_db, std::string("SELECT ") + kPartHostCols + " FROM part_hosts WHERE status IN ('pending','uploading') ORDER BY rowid");
        std::vector<PartHostRow> out;
        while (s.step())
        {
            out.push_back(readPartHost(s));
        }
        return out;
    }

    std::vector<QueueJob> Database::queueJobs() const
    {
        Stmt s(m_db, std::string("SELECT ") + kHostCols + ", i.id, i.gallery_id, i.position, i.original_filename, i.sha256, i.mime, i.width, i.height, i.size_bytes, i.created_at, i.staged_path FROM image_hosts ih JOIN images i ON i.id = ih.image_id " "WHERE ih.status IN ('pending','uploading') ORDER BY i.created_at, i.position");
        std::vector<QueueJob> out;
        while (s.step())
        {
            QueueJob j;
            j.row = readHost(s);
            j.image = readImage(s, 14);
            j.galleryId = j.image.galleryId;
            out.push_back(std::move(j));
        }
        return out;
    }

    std::vector<QueueJob> Database::dueJobs(const std::string &hostId, int64_t now, int limit, int64_t afterRowid, const std::vector<std::string> &skipGalleries) const
    {
        std::string skip;
        for (size_t i = 0; i < skipGalleries.size(); ++i)
        {
            skip += i ? ",?" : "?";
        }
        Stmt s(m_db, std::string("SELECT ") + kHostCols + ", i.id, i.gallery_id, i.position, i.original_filename, i.sha256, i.mime, i.width, i.height, i.size_bytes, i.created_at, i.staged_path, ih.rowid FROM image_hosts ih JOIN images i ON i.id = ih.image_id " "WHERE ih.host_id = ? AND ih.status = 'pending' AND (ih.next_attempt_at IS NULL OR ih.next_attempt_at <= ?) AND ih.rowid > ? " + (skip.empty() ? std::string() : "AND i.gallery_id NOT IN (" + skip + ") ") + "ORDER BY ih.rowid LIMIT ?");
        s.bind(hostId, now, afterRowid);
        int next = 4;
        for (const std::string &g : skipGalleries)
        {
            s.bindAt(next++, g);
        }
        s.bindAt(next, int64_t(limit));
        std::vector<QueueJob> out;
        while (s.step())
        {
            QueueJob j;
            j.row = readHost(s);
            j.image = readImage(s, 14);
            j.galleryId = j.image.galleryId;
            j.rowid = s.int64(25);
            out.push_back(std::move(j));
        }
        return out;
    }

    int64_t Database::nextRetryAt(const std::string &hostId, int64_t now) const
    {
        Stmt s(m_db, "SELECT MIN(next_attempt_at) FROM image_hosts WHERE host_id = ? AND status = 'pending' AND next_attempt_at > ?");
        s.bind(hostId, now);
        return s.step() && !s.isNull(0) ? s.int64(0) : 0;
    }

    int Database::failJobsOfOtherHosts(const std::vector<std::string> &photoHosts, const std::string &error)
    {
        std::string in;
        for (size_t i = 0; i < photoHosts.size(); ++i)
        {
            in += i ? ",?" : "?";
        }
        Stmt s(m_db, "UPDATE image_hosts SET status = 'failed', error = ? WHERE status IN ('pending','uploading')" + (in.empty() ? std::string() : " AND host_id NOT IN (" + in + ")"));
        s.bind(error);
        for (size_t i = 0; i < photoHosts.size(); ++i)
        {
            s.bindAt(int(i) + 2, photoHosts[i]);
        }
        s.run();
        return sqlite3_changes(m_db);
    }

    StatusCounts Database::statusCounts(int minPhotoCopies) const
    {
        // per item: a failed copy is a problem only when the item can no longer reach its minimum
        // (stored + still in the queue < needed); otherwise it is just a warning
        StatusCounts c;
        auto count = [&](const char *sql, int minCopies)
        {
            Stmt s(m_db, sql);
            while (s.step())
            {
                const int ok = s.int32(0), active = s.int32(1), failed = s.int32(2), rows = s.int32(3);
                c.pending += active;
                if (failed == 0)
                {
                    continue;
                }
                if (ok + active < std::min(minCopies, rows))
                {
                    c.failed += failed;
                }
                else
                {
                    c.warning += failed;
                }
            }
        };
        count("SELECT SUM(status = 'ok'), SUM(status IN ('pending','uploading')), SUM(status = 'failed'), COUNT(*) " "FROM image_hosts GROUP BY image_id HAVING SUM(status IN ('pending','uploading','failed')) > 0", minPhotoCopies);
        count("SELECT SUM(status = 'ok'), SUM(status IN ('pending','uploading')), SUM(status = 'failed'), COUNT(*) " "FROM part_hosts GROUP BY part_id HAVING SUM(status IN ('pending','uploading','failed')) > 0", 1);
        return c;
    }

    void Database::resetInterrupted()
    {
        exec("UPDATE image_hosts SET status = 'pending' WHERE status = 'uploading'");
        exec("UPDATE part_hosts SET status = 'pending' WHERE status = 'uploading'");
    }

    int Database::clearFailed()
    {
        Transaction tx(m_db);
        int changed = 0;
        Stmt(m_db, "UPDATE image_hosts SET status='skipped', error='Cleared – not retried', next_attempt_at=NULL WHERE status='failed'").run();
        changed += sqlite3_changes(m_db);
        Stmt(m_db, "UPDATE part_hosts SET status='skipped', error='Cleared – not retried', next_attempt_at=NULL WHERE status='failed'").run();
        changed += sqlite3_changes(m_db);
        tx.commit();
        return changed;
    }

    int Database::retryFailed(const std::string &galleryId)
    {
        int changedCount = 0;
        if (galleryId.empty())
        {
            Stmt(m_db, "UPDATE image_hosts SET status='pending', attempts=0, next_attempt_at=NULL, error=NULL WHERE status='failed'").run();
        }
        else
        {
            Stmt(m_db, "UPDATE image_hosts SET status='pending', attempts=0, next_attempt_at=NULL, error=NULL " "WHERE status='failed' AND image_id IN (SELECT id FROM images WHERE gallery_id = ?)").bind(galleryId).run();
        }
        changedCount += sqlite3_changes(m_db);

        if (galleryId.empty())
        {
            Stmt(m_db, "UPDATE part_hosts SET status='pending', attempts=0, next_attempt_at=NULL, error=NULL WHERE status='failed'").run();
        }
        else
        {
            Stmt(m_db, "UPDATE part_hosts SET status='pending', attempts=0, next_attempt_at=NULL, error=NULL WHERE status='failed' AND part_id IN (SELECT p.id FROM media_parts p JOIN images i ON i.id = p.image_id WHERE i.gallery_id = ?)").bind(galleryId).run();
        }
        changedCount += sqlite3_changes(m_db);
        return changedCount;
    }
}
