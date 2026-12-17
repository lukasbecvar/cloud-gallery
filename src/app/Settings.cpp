#include "app/Settings.h"
#include "core/Types.h"
#include "core/Util.h"
#include <algorithm>

namespace cg
{
	void Settings::load(const std::string &path, const std::vector<std::string> &known, const std::vector<std::string> &knownVideo)
	{
		// default: 2 hosts, ImageBam (~1 MiB limit, unreliable) only if needed
		auto defaultEnabled = [&]()
		{
			std::vector<std::string> out = known;
			std::erase(out, std::string("imagebam"));
			return int(out.size()) >= kMinHosts ? out : known;
		};
		m_path = path;
		hostOrder = known;
		enabledHosts = defaultEnabled();
		videoHostOrder = knownVideo;
		enabledVideoHosts = knownVideo;
		if (auto bytes = readFile(path))
		{
			const Json j = Json::parse(bytes->begin(), bytes->end(), nullptr, false);
			if (j.is_object())
			{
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
		}

		// unknown and video-only hosts are never photo targets
		auto unknown = [&](const std::string &h) { return std::find(known.begin(), known.end(), h) == known.end(); };
		const size_t dropped = size_t(std::erase_if(hostOrder, unknown)) + size_t(std::erase_if(enabledHosts, unknown));
		for (const auto &h : known)
		{
			if (std::find(hostOrder.begin(), hostOrder.end(), h) == hostOrder.end())
			{
				hostOrder.push_back(h);
			}
		}
		if (int(enabledHosts.size()) < kMinHosts)
		{
			enabledHosts = defaultEnabled();
		}
		auto unknownVideo = [&](const std::string &h) { return std::find(knownVideo.begin(), knownVideo.end(), h) == knownVideo.end(); };
		std::erase_if(enabledVideoHosts, unknownVideo);
		if (int(enabledVideoHosts.size()) < kMinVideoHosts)
		{
			enabledVideoHosts = knownVideo;
		}
		cacheLimitMb = std::clamp(cacheLimitMb, kCacheMinMb, kCacheMaxMb);
		thumbSize = std::clamp(thumbSize, 120, 360);
		textScale = std::clamp(textScale, 90, 130);
		uploadSpeedKBs = std::max(0, uploadSpeedKBs);
		uploadsPerHost = std::clamp(uploadsPerHost, 1, 2);
		uploadPauseSec = std::clamp(uploadPauseSec, 0, 30);
		if (dropped > 0)
		{
			save();
		}
	}

	bool Settings::save() const
	{
		const Json j = {{"hostOrder", hostOrder}, {"enabledHosts", enabledHosts}, {"enabledVideoHosts", enabledVideoHosts}, {"cacheLimitMb", cacheLimitMb}, {"darkTheme", darkTheme}, {"stripMetadata", stripMetadata}, {"adultContent", adultContent},
			{"imageDock", imageDock}, {"uploadsPaused", uploadsPaused}, {"videoCache", videoCache}, {"uploadSpeedKBs", uploadSpeedKBs}, {"uploadsPerHost", uploadsPerHost},
			{"uploadPauseSec", uploadPauseSec}, {"uniquePhotoUploads", uniquePhotoUploads}, {"uniqueVideoUploads", uniqueVideoUploads},
			{"thumbSize", thumbSize}, {"textScale", textScale}, {"gallerySort", gallerySort}, {"imageSort", imageSort}, {"allImageSort", allImageSort}, {"viewMode", viewMode},
			{"lastDir", lastDir}, {"windowW", windowW}, {"windowH", windowH}, {"windowMaximized", windowMaximized}};
		const std::string s = j.dump(2);
		return !m_path.empty() && writeFileAtomic(m_path, s.data(), s.size());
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
			if (int(enabledVideoHosts.size()) <= kMinVideoHosts)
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
