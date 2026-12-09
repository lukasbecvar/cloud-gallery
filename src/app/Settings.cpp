#include "app/Settings.h"
#include "core/Types.h"
#include "core/Util.h"
#include <algorithm>

namespace cg
{
    void Settings::load(const std::string &path, const std::vector<std::string> &known, const std::vector<std::string> &defaultPhotoHosts)
    {
        m_path = path;
        hostOrder = known;
        enabledHosts = defaultPhotoHosts;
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
                        }
                        catch (...)
                        {}
                    }
                };
                get("hostOrder", hostOrder);
                get("enabledHosts", enabledHosts);
                get("cacheLimitMb", cacheLimitMb);
                get("darkTheme", darkTheme);
                get("stripMetadata", stripMetadata);
                get("adultContent", adultContent);
                get("imageDock", imageDock);
                get("thumbSize", thumbSize);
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

        std::erase_if(hostOrder, [&](const std::string &h) { return std::find(known.begin(), known.end(), h) == known.end(); });
        for (const auto &h : known)
        {
            if (std::find(hostOrder.begin(), hostOrder.end(), h) == hostOrder.end())
            {
                hostOrder.push_back(h);
            }
        }
        std::erase_if(enabledHosts, [&](const std::string &h) { return std::find(known.begin(), known.end(), h) == known.end(); });
        if (int(enabledHosts.size()) < kMinHosts)
        {
            enabledHosts = defaultPhotoHosts;
            std::erase_if(enabledHosts, [&](const std::string &h) { return std::find(known.begin(), known.end(), h) == known.end(); });
            if (int(enabledHosts.size()) < kMinHosts)
            {
                enabledHosts = known;
            }
        }
        cacheLimitMb = std::clamp(cacheLimitMb, kCacheMinMb, kCacheMaxMb);
        thumbSize = std::clamp(thumbSize, 120, 360);
    }

    bool Settings::save() const
    {
        const Json j = {{"hostOrder", hostOrder}, {"enabledHosts", enabledHosts}, {"cacheLimitMb", cacheLimitMb}, {"darkTheme", darkTheme}, {"stripMetadata", stripMetadata}, {"adultContent", adultContent}, {"imageDock", imageDock}, {"thumbSize", thumbSize}, {"gallerySort", gallerySort}, {"imageSort", imageSort}, {"allImageSort", allImageSort}, {"viewMode", viewMode}, {"lastDir", lastDir}, {"windowW", windowW}, {"windowH", windowH}, {"windowMaximized", windowMaximized}};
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
