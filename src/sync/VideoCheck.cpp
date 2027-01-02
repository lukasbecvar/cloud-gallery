#include "sync/VideoCheck.h"
#include "core/Log.h"
#include "core/Util.h"
#include "hosts/Providers.h"
#include "media/Video.h"
#include "sync/ImageLoader.h"
#include "sync/VideoParts.h"
#include <algorithm>
#include <memory>

namespace cg
{
	namespace
	{
		constexpr int64_t kPosterBytes = 64 * 1024 * 1024;
		constexpr int kPosterSide = 512;

		class PosterSource final : public MediaSource
		{
			public:
				PosterSource(std::vector<RemotePart> parts, int64_t total, RemotePartsSource::Fetch fetch, const std::atomic<bool> &cancelled): m_source(std::move(parts), total, std::move(fetch), 0), m_cancelled(cancelled) {}
				int64_t size() const override { return m_source.size(); }
				int read(int64_t offset, uint8_t *buf, int size) override
				{
					return m_cancelled || m_source.bytesFetched() > kPosterBytes ? -1 : m_source.read(offset, buf, size);
				}
				void cancel() override { m_source.cancel(); }

			private:
				RemotePartsSource m_source;
				const std::atomic<bool> &m_cancelled;
		};
	}

	VideoCheckJob makeVideoCheck(const Database &db, const ImageLoader &loader, const ImageRow &img, bool catbox, const ProviderRegistry *storages)
	{
		VideoCheckJob job;
		job.image = img;
		job.catbox = catbox;
		const std::string cached = loader.fullPath(img.sha256);
		job.localPath = !img.stagedPath.empty() && fileExists(img.stagedPath) ? img.stagedPath : fileExists(cached) ? cached : std::string();
		const auto parts = db.mediaParts(img.id);
		if (parts.empty())
		{
			for (const ImageHostRow &h : db.imageHosts(img.id))
			{
				if (h.hostId == kLinkHostId && h.status == HostStatus::Ok && !h.imageUrl.empty())
				{
					job.parts.push_back({{}, h.imageUrl, 0, img.sizeBytes});
					job.streamable = img.sizeBytes > 0 && h.extra.value("ranges", false);
				}
			}
			return job;
		}
		for (const ImageHostRow &h : db.imageHosts(img.id))
		{
			const StorageProvider *storage = storages ? storages->storage(h.hostId) : nullptr;
			if (storage && storage->configured() && h.status != HostStatus::Pending && h.status != HostStatus::Uploading)
			{
				if (const StoredCopy copy = StorageProvider::copyOf(h.hostId, h.imageUrl, h.extra); copy.valid())
				{
					job.stored.push_back(copy);
				}
			}
		}
		const auto links = db.partHostsForImage(img.id);
		for (const MediaPart &p : parts)
		{
			const auto link = std::find_if(links.begin(), links.end(), [&](const PartHostRow &h)
			{
				return h.partId == p.id && h.hostId == kVideoHostId && !h.url.empty() && h.status != HostStatus::Pending && h.status != HostStatus::Uploading;
			});
			if (link != links.end())
			{
				job.parts.push_back({p.id, link->url, p.offsetBytes, p.sizeBytes});
			}
		}
		job.streamable = job.parts.size() == parts.size() && validPartLayout(parts, img.sizeBytes);
		return job;
	}

	VideoCheckResult runVideoCheck(const VideoCheckJob &job, ImageLoader &loader, const std::atomic<bool> &cancelled, ProbeUrl probe, RemotePartsSource::Fetch fetch, const ProviderRegistry *storages)
	{
		VideoCheckResult out;
		HttpSession http;
		if (!probe)
		{
			probe = [&http](const std::string &url, int64_t *size, bool *ranges) { return http.probe(url, size, ranges); };
		}
		for (const auto &p : job.parts)
		{
			if (cancelled || out.hostDown)
			{
				++out.unknown;
				continue;
			}
			int64_t size = -1;
			bool ranges = false;
			HttpResponse r = probe(p.url, &size, &ranges);
			if (r.networkFailed() && !cancelled)
			{
				r = probe(p.url, &size, &ranges);
			}
			if (r.status == 404 || r.status == 410)
			{
				out.gone.push_back({p.partId, p.url, "removed from the host (HTTP " + std::to_string(r.status) + ")"});
			}
			// an emptied file answers a range with 200, any other short 200 may be an error page
			else if (r.ok() && !p.partId.empty() && (size == 0 || (ranges && size > 0 && size < p.size)))
			{
				out.gone.push_back({p.partId, p.url, "the host has only " + std::to_string(size) + " of " + std::to_string(p.size) + " bytes"});
			}
			else if (r.ok() && (p.partId.empty() || size >= p.size))
			{
				out.present.push_back({p.partId, p.url, {}});
			}
			else
			{
				++out.unknown;
				out.hostDown = r.networkFailed() || r.status == 429 || r.status >= 500;
				log::warn("sync", "cannot check " + p.url + ": " + (r.networkFailed() ? r.error : "HTTP " + std::to_string(r.status)));
			}
		}

		for (const StoredCopy &copy : job.stored)
		{
			StorageProvider *storage = storages && !cancelled ? storages->storage(copy.hostId) : nullptr;
			const auto state = storage ? storage->probe(copy) : StorageProvider::Presence::Unknown;
			if (state == StorageProvider::Presence::Unknown)
			{
				++out.unknown;
				continue;
			}
			(state == StorageProvider::Presence::Present ? out.storedPresent : out.storedGone).push_back(copy);
		}

		const std::string &sha = job.image.sha256;
		if (cancelled || loader.hasPoster(sha))
		{
			return out;
		}
		Bitmap frame;
		bool ok = false;
		if (!job.localPath.empty())
		{
			ok = videoPoster(job.localPath, kPosterSide, frame, &out.posterError);
		}
		else if (job.streamable && out.present.size() == job.parts.size())
		{
			std::vector<RemotePart> remote;
			for (const auto &p : job.parts)
			{
				remote.push_back({p.offset, p.size, p.url});
			}
			ok = videoPoster(std::make_shared<PosterSource>(std::move(remote), job.image.sizeBytes, std::move(fetch), cancelled), kPosterSide, frame, &out.posterError);
		}
		else if (!out.storedPresent.empty())
		{
			const StoredCopy &copy = out.storedPresent.front();
			ok = videoPoster(std::make_shared<PosterSource>(std::vector<RemotePart>{{0, copy.size, {}}}, copy.size, storageFetch(storages->storage(copy.hostId), copy), cancelled), kPosterSide, frame, &out.posterError);
		}
		else
		{
			out.posterError = "the video cannot be read from its host";
		}
		if (ok && frame.valid() && !cancelled)
		{
			loader.savePoster(sha, frame);
			out.posterAdded = loader.hasPoster(sha);
			out.posterError.clear();
		}
		return out;
	}

	bool canRestoreParts(const VideoCheckJob &job, const VideoCheckResult &result)
	{
		return job.catbox && (!job.localPath.empty() || !result.storedPresent.empty());
	}

	bool canDownload(const VideoCheckJob &job, const VideoCheckResult &result)
	{
		const bool complete = job.streamable || (job.parts.size() == 1 && job.parts.front().partId.empty());
		return job.download && job.localPath.empty() && (!result.storedPresent.empty() || (complete && result.present.size() == job.parts.size()));
	}

	bool applyVideoCheck(Database &db, const VideoCheckJob &job, const VideoCheckResult &result)
	{
		bool changed = false;
		const bool restorable = canRestoreParts(job, result);
		for (ImageHostRow h : db.imageHosts(job.image.id))
		{
			const StoredCopy own = StorageProvider::copyOf(h.hostId, h.imageUrl, h.extra);
			if (!own.valid() || h.status == HostStatus::Pending || h.status == HostStatus::Uploading)
			{
				continue;
			}
			auto among = [&own](const std::vector<StoredCopy> &copies)
			{
				return std::any_of(copies.begin(), copies.end(), [&own](const StoredCopy &c) { return c.hostId == own.hostId && c.fileId == own.fileId; });
			};
			if (among(result.storedGone) && h.status == HostStatus::Ok)
			{
				h.status = HostStatus::Pending;
				h.imageUrl.clear();
				h.extra = Json::object();
			}
			else if (among(result.storedPresent) && h.status != HostStatus::Ok)
			{
				h.status = HostStatus::Ok;
			}
			else
			{
				continue;
			}
			h.error.clear();
			h.attempts = 0;
			h.nextAttemptAt = 0;
			db.saveImageHost(h);
			changed = true;
		}
		for (PartHostRow h : db.partHostsForImage(job.image.id))
		{
			if (h.hostId != kVideoHostId || h.status == HostStatus::Pending || h.status == HostStatus::Uploading)
			{
				continue;
			}
			auto same = [&h](const VideoCheckResult::Part &p) { return p.partId == h.partId && p.url == h.url; };
			const auto gone = std::find_if(result.gone.begin(), result.gone.end(), same);
			if (gone != result.gone.end())
			{
				// the link stays, a later check brings the part back when it was only an outage
				const std::string status = restorable ? HostStatus::Pending : HostStatus::Failed;
				if (h.status == status)
				{
					continue;
				}
				h.status = status;
				h.error = restorable ? std::string() : gone->problem + (job.catbox ? ", the video is not stored on this computer" : ", Catbox is switched off");
			}
			else if (h.status != HostStatus::Ok && std::any_of(result.present.begin(), result.present.end(), same))
			{
				h.status = HostStatus::Ok;
				h.error.clear();
			}
			else
			{
				continue;
			}
			h.attempts = 0;
			h.nextAttemptAt = 0;
			db.savePartHost(h);
			changed = true;
		}
		return changed;
	}
}
