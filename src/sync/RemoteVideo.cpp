#include "sync/RemoteVideo.h"
#include "core/Log.h"
#include "net/Http.h"
#include <algorithm>
#include <chrono>
#include <cstring>

namespace cg
{
    RemotePartsSource::RemotePartsSource(std::vector<RemotePart> parts, int64_t total, Fetch fetch): m_parts(std::move(parts)), m_total(total), m_fetch(std::move(fetch))
    {
        std::sort(m_parts.begin(), m_parts.end(), [](const RemotePart &a, const RemotePart &b) { return a.offset < b.offset; });
        if (!m_fetch)
        {
            m_http = std::make_unique<HttpSession>();
            m_fetch = [this](const std::string &url, int64_t first, int64_t last, std::vector<uint8_t> &out, const std::function<bool()> &cancelled)
            {
                const HttpResponse r = m_http->getRange(url, first, last, cancelled);
                if (r.status != 206 || int64_t(r.body.size()) != last - first + 1)
                {
                    log::warn("stream", "range " + std::to_string(first) + "-" + std::to_string(last) + " failed: " + (r.networkFailed() ? r.error : "HTTP " + std::to_string(r.status)));
                    return false;
                }
                out.assign(r.body.begin(), r.body.end());
                return true;
            };
        }
        for (int i = 0; i < kFetchThreads; ++i)
        {
            m_prefetch.emplace_back([this] { prefetchLoop(); });
        }
    }

    RemotePartsSource::~RemotePartsSource()
    {
        cancel();
        for (std::thread &t : m_prefetch)
        {
            t.join();
        }
    }

    void RemotePartsSource::cancel()
    {
        m_cancelled = true;
        m_cv.notify_all();
    }

    bool RemotePartsSource::prebuffer(int blocks, int timeoutMs)
    {
        const int64_t last = (m_total + kBlock - 1) / kBlock - 1;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        std::unique_lock l(m_mutex);
        for (;;)
        {
            if (m_cancelled)
            {
                return false;
            }
            // the blocks right after the one the player reads now (it moves while the headers and first frames are read)
            const int64_t from = std::max<int64_t>(m_wanted, 0);
            bool ready = true;
            for (int64_t i = from; i <= std::min(last, from + blocks); ++i)
            {
                ready = ready && m_blocks.count(i) > 0;
            }
            if (ready)
            {
                return true;
            }
            if (m_cv.wait_until(l, deadline) == std::cv_status::timeout)
            {
                return false; // play anyway; the read-ahead keeps going
            }
        }
    }

    bool RemotePartsSource::fetchBlock(int64_t index, std::vector<uint8_t> &out)
    {
        // a block can span the end of one part and the start of the next: fetch each piece from its own part
        const int64_t begin = index * kBlock, end = std::min(m_total, begin + kBlock);
        out.clear();
        out.reserve(size_t(end - begin));
        const std::function<bool()> cancelled = [this] { return m_cancelled.load(); };
        for (const RemotePart &p : m_parts)
        {
            const int64_t from = std::max(begin, p.offset), to = std::min(end, p.offset + p.size);
            if (from >= to)
            {
                continue;
            }
            std::vector<uint8_t> piece;
            bool ok = false;
            for (int attempt = 0; attempt < 3 && !ok && !m_cancelled; ++attempt)
            {
                ok = m_fetch(p.url, from - p.offset, to - p.offset - 1, piece, cancelled);
            }
            if (!ok)
            {
                return false;
            }
            out.insert(out.end(), piece.begin(), piece.end());
            m_fetched += int64_t(piece.size());
        }
        return int64_t(out.size()) == end - begin;
    }

    void RemotePartsSource::store(int64_t index, std::shared_ptr<const std::vector<uint8_t>> data)
    {
        // called with m_mutex held
        m_blocks[index] = std::move(data);
        m_used[index] = ++m_clock;
        while (m_blocks.size() > kMaxBlocks)
        {
            auto oldest = std::min_element(m_used.begin(), m_used.end(), [](const auto &a, const auto &b) { return a.second < b.second; });
            m_blocks.erase(oldest->first);
            m_used.erase(oldest);
        }
    }

    std::shared_ptr<const std::vector<uint8_t>> RemotePartsSource::block(int64_t index)
    {
        std::unique_lock l(m_mutex);
        m_wanted = index;
        m_cv.notify_all(); // the read-ahead moves along
        for (;;)
        {
            if (m_cancelled)
            {
                return nullptr;
            }
            if (auto it = m_blocks.find(index); it != m_blocks.end())
            {
                m_used[index] = ++m_clock;
                return it->second;
            }
            if (!m_loading.count(index))
            {
                break;
            }
            m_cv.wait(l); // the read-ahead is fetching it already
        }
        m_loading.insert(index);
        l.unlock();
        auto data = std::make_shared<std::vector<uint8_t>>();
        const bool ok = fetchBlock(index, *data);
        l.lock();
        m_loading.erase(index);
        if (ok)
        {
            store(index, data);
        }
        m_cv.notify_all();
        return ok ? std::shared_ptr<const std::vector<uint8_t>>(data) : nullptr;
    }

    int RemotePartsSource::read(int64_t offset, uint8_t *buf, int size)
    {
        if (offset >= m_total)
        {
            return 0;
        }
        const int64_t index = offset / kBlock;
        const auto data = block(index);
        if (!data)
        {
            return -1;
        }
        const int64_t inBlock = offset - index * kBlock;
        const int n = int(std::min<int64_t>(size, int64_t(data->size()) - inBlock));
        if (n <= 0)
        {
            return 0;
        }
        std::memcpy(buf, data->data() + inBlock, size_t(n));
        return n;
    }

    void RemotePartsSource::prefetchLoop()
    {
        const int64_t blocks = (m_total + kBlock - 1) / kBlock;
        std::unique_lock l(m_mutex);
        while (!m_cancelled)
        {
            int64_t next = -1;
            for (int64_t i = m_wanted + 1; m_wanted >= 0 && i <= m_wanted + kReadAhead && i < blocks; ++i)
            {
                if (!m_blocks.count(i) && !m_loading.count(i))
                {
                    next = i;
                    break;
                }
            }
            if (next < 0)
            {
                m_cv.wait(l);
                continue;
            }
            m_loading.insert(next);
            l.unlock();
            auto data = std::make_shared<std::vector<uint8_t>>();
            const bool ok = fetchBlock(next, *data);
            l.lock();
            m_loading.erase(next);
            if (ok)
            {
                store(next, data);
            }
            m_cv.notify_all();
            if (!ok)
            {
                m_cv.wait_for(l, std::chrono::seconds(2)); // do not hammer a failing host
            }
        }
    }
}
