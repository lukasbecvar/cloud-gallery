#include "app/Settings.h"
#include "core/Types.h"
#include "core/Util.h"
#include <algorithm>
#include <set>

namespace cg
{
	namespace
	{
		const char *kAccess[] = {"bunnyZone", "bunnyHost", "bunnyKey", "b2KeyId", "b2Key"};
		const char *kDeviceOnly[] = {"uploadsPaused", "lastDir", "windowW", "windowH", "windowMaximized"};

		std::vector<std::string> defaultPhotoHosts(const std::vector<std::string> &known)
		{
			std::vector<std::string> out = known;
			std::erase(out, std::string("imagebam"));
			return int(out.size()) >= Settings::kMinHosts ? out : known;
		}

		std::vector<std::string> defaultVideoHosts(const std::vector<std::string> &known)
		{
			std::vector<std::string> out = known;
			std::erase_if(out, isStorageHost);
			return out;
		}
	}

	void Settings::load(const std::string &path, const std::vector<std::string> &known, const std::vector<std::string> &knownVideo)
	{
		m_path = path;
		m_known = known;
		m_knownVideo = knownVideo;
		hostOrder = known;
		enabledHosts = defaultPhotoHosts(known);
		videoHostOrder = knownVideo;
		enabledVideoHosts = defaultVideoHosts(knownVideo);
		if (auto bytes = readFile(path))
		{
			read(Json::parse(bytes->begin(), bytes->end(), nullptr, false));
		}
		if (normalize() > 0)
		{
			save();
		}
	}

	void Settings::read(const Json &j)
	{
		if (!j.is_object())
		{
			return;
		}
		auto get = [&](const char *k, auto &v)
		{
			if (j.contains(k))
			{
				try
				{
					v = j[k].get<std::decay_t<decltype(v)>>();
				} catch (...) {}
			}
		};
		get("hostOrder", hostOrder);
		get("enabledHosts", enabledHosts);
		get("enabledVideoHosts", enabledVideoHosts);
		get("cacheLimitMb", cacheLimitMb);
		get("darkTheme", darkTheme);
		get("stripMetadata", stripMetadata);
		get("adultContent", adultContent);
		get("encryptPhotos", encryptPhotos);
		get("storagePhotos", storagePhotos);
		get("bunnyZone", bunnyZone);
		get("bunnyHost", bunnyHost);
		get("bunnyKey", bunnyKey);
		get("b2KeyId", b2KeyId);
		get("b2Key", b2Key);
		get("imageDock", imageDock);
		get("uploadsPaused", uploadsPaused);
		get("videoCache", videoCache);
		get("uploadSpeedKBs", uploadSpeedKBs);
		get("uploadsPerHost", uploadsPerHost);
		get("uploadPauseSec", uploadPauseSec);
		get("uniquePhotoUploads", uniquePhotoUploads);
		get("uniqueVideoUploads", uniqueVideoUploads);
		get("thumbSize", thumbSize);
		get("textScale", textScale);
		get("gallerySort", gallerySort);
		get("imageSort", imageSort);
		get("allImageSort", allImageSort);
		get("viewMode", viewMode);
		get("lastDir", lastDir);
		get("windowW", windowW);
		get("windowH", windowH);
		get("windowMaximized", windowMaximized);
	}

	size_t Settings::normalize()
	{
		auto unknown = [&](const std::string &h) { return std::find(m_known.begin(), m_known.end(), h) == m_known.end(); };
		for (std::vector<std::string> *list : {&hostOrder, &enabledHosts, &enabledVideoHosts, &storagePhotos})
		{
			std::set<std::string> seen;
			std::erase_if(*list, [&seen](const std::string &h) { return !seen.insert(h).second; });
		}
		const size_t dropped = size_t(std::erase_if(hostOrder, unknown)) + size_t(std::erase_if(enabledHosts, unknown));
		for (const auto &h : m_known)
		{
			if (std::find(hostOrder.begin(), hostOrder.end(), h) == hostOrder.end())
			{
				hostOrder.push_back(h);
			}
		}
		if (int(enabledHosts.size()) < kMinHosts)
		{
			enabledHosts = defaultPhotoHosts(m_known);
		}
		auto unknownVideo = [&](const std::string &h) { return std::find(m_knownVideo.begin(), m_knownVideo.end(), h) == m_knownVideo.end(); };
		std::erase_if(enabledVideoHosts, unknownVideo);
		if (int(enabledVideoHosts.size()) < kMinVideoHosts)
		{
			enabledVideoHosts = defaultVideoHosts(m_knownVideo);
		}
		cacheLimitMb = std::clamp(cacheLimitMb, kCacheMinMb, kCacheMaxMb);
		thumbSize = std::clamp(thumbSize, 120, 360);
		textScale = std::clamp(textScale, 90, 130);
		uploadSpeedKBs = std::max(0, uploadSpeedKBs);
		uploadsPerHost = std::clamp(uploadsPerHost, 1, 2);
		uploadPauseSec = std::clamp(uploadPauseSec, 0, 30);
		return dropped;
	}

	Json Settings::toJson() const
	{
		return {{"hostOrder", hostOrder}, {"enabledHosts", enabledHosts}, {"enabledVideoHosts", enabledVideoHosts}, {"cacheLimitMb", cacheLimitMb}, {"darkTheme", darkTheme}, {"stripMetadata", stripMetadata}, {"adultContent", adultContent}, {"encryptPhotos", encryptPhotos}, {"storagePhotos", storagePhotos}, {"bunnyZone", bunnyZone}, {"bunnyHost", bunnyHost}, {"bunnyKey", bunnyKey}, {"b2KeyId", b2KeyId}, {"b2Key", b2Key},
			{"imageDock", imageDock}, {"uploadsPaused", uploadsPaused}, {"videoCache", videoCache}, {"uploadSpeedKBs", uploadSpeedKBs}, {"uploadsPerHost", uploadsPerHost},
			{"uploadPauseSec", uploadPauseSec}, {"uniquePhotoUploads", uniquePhotoUploads}, {"uniqueVideoUploads", uniqueVideoUploads},
			{"thumbSize", thumbSize}, {"textScale", textScale}, {"gallerySort", gallerySort}, {"imageSort", imageSort}, {"allImageSort", allImageSort}, {"viewMode", viewMode},
			{"lastDir", lastDir}, {"windowW", windowW}, {"windowH", windowH}, {"windowMaximized", windowMaximized}};
	}

	Json Settings::portable(bool secrets) const
	{
		Json j = toJson();
		for (const char *k : kDeviceOnly)
		{
			j.erase(k);
		}
		for (const char *k : kAccess)
		{
			if (!secrets || j[k] == "" || (std::string(k) == "bunnyHost" && !storageReady(kBunnyHostId)))
			{
				j.erase(k);
			}
		}
		return j;
	}

	bool Settings::applyPortable(const Json &j)
	{
		if (!j.is_object() || j.empty())
		{
			return false;
		}
		Json usable = j;
		for (const char *k : kDeviceOnly)
		{
			usable.erase(k);
		}
		read(usable);
		normalize();
		return save();
	}

	bool Settings::save() const
	{
		const std::string s = toJson().dump(2);
		return !m_path.empty() && writeFileAtomic(m_path, s.data(), s.size(), true);
	}

	std::vector<std::string> Settings::enabledInOrder() const
	{
		std::vector<std::string> out;
		for (const auto &h : hostOrder)
		{
			if (std::find(enabledHosts.begin(), enabledHosts.end(), h) != enabledHosts.end())
			{
				out.push_back(h);
			}
		}
		return out;
	}

	bool Settings::storageReady(const std::string &id) const
	{
		return id == kB2HostId ? !b2KeyId.empty() && !b2Key.empty() : id == kBunnyHostId && !bunnyZone.empty() && !bunnyHost.empty() && !bunnyKey.empty();
	}

	bool Settings::storageWanted(const std::string &id, bool videos) const
	{
		const auto &on = videos ? enabledVideoHosts : storagePhotos;
		return std::find(on.begin(), on.end(), id) != on.end();
	}

	std::vector<std::string> Settings::activePhotoStorages() const
	{
		std::vector<std::string> out;
		for (const std::string id : {kB2HostId, kBunnyHostId})
		{
			if (storageWanted(id, false) && storageReady(id))
			{
				out.push_back(id);
			}
		}
		return out;
	}

	std::vector<std::string> Settings::activeVideoHosts() const
	{
		std::vector<std::string> out;
		for (const auto &h : videoHostOrder)
		{
			const bool on = std::find(enabledVideoHosts.begin(), enabledVideoHosts.end(), h) != enabledVideoHosts.end();
			if (on && (!isStorageHost(h) || storageReady(h)))
			{
				out.push_back(h);
			}
		}
		return out.empty() ? std::vector<std::string>{kVideoHostId} : out;
	}

	bool Settings::videoHostOn(const std::string &id) const
	{
		const auto active = activeVideoHosts();
		return std::find(active.begin(), active.end(), id) != active.end();
	}

	bool Settings::setHostEnabled(const std::string &id, bool enabled)
	{
		const bool has = std::find(enabledHosts.begin(), enabledHosts.end(), id) != enabledHosts.end();
		if (enabled && !has)
		{
			enabledHosts.push_back(id);
		}
		if (!enabled && has)
		{
			if (int(enabledHosts.size()) <= kMinHosts)
			{
				return false;
			}
			std::erase(enabledHosts, id);
		}
		save();
		return true;
	}

	bool Settings::setVideoHostEnabled(const std::string &id, bool enabled)
	{
		const bool has = std::find(enabledVideoHosts.begin(), enabledVideoHosts.end(), id) != enabledVideoHosts.end();
		if (enabled && !has)
		{
			enabledVideoHosts.push_back(id);
		}
		if (!enabled && has)
		{
			if (int(activeVideoHosts().size()) <= kMinVideoHosts && videoHostOn(id))
			{
				return false;
			}
			std::erase(enabledVideoHosts, id);
		}
		save();
		return true;
	}

	void Settings::moveHost(const std::string &id, int delta)
	{
		auto it = std::find(hostOrder.begin(), hostOrder.end(), id);
		if (it == hostOrder.end())
		{
			return;
		}
		const long i = it - hostOrder.begin(), j = i + delta;
		if (j < 0 || j >= long(hostOrder.size()))
		{
			return;
		}
		std::swap(hostOrder[size_t(i)], hostOrder[size_t(j)]);
		save();
	}
}
