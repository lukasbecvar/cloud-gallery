#pragma once

#include "media/Video.h"
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace cg
{
    class HttpSession;

    struct RemotePart
    {
        int64_t offset = 0, size = 0;
        std::string url;
    };

    // a video read straight from its parts on Catbox with HTTP Range requests: blocks are fetched when the player needs
    // them, the next ones are read ahead in the background, and a bounded number stays in memory for seeking back
    class RemotePartsSource final : public MediaSource
    {
        public:
            static constexpr int64_t kBlock = 2 * 1024 * 1024;
            static constexpr size_t kMaxBlocks = 48; // ~96 MiB of memory at most
            static constexpr int kReadAhead = 8; // ~16 MiB ahead of the player
            static constexpr int kFetchThreads = 2; // read-ahead blocks are fetched in parallel
            using Fetch = std::function<bool(const std::string &url, int64_t first, int64_t last, std::vector<uint8_t> &out, const std::function<bool()> &cancelled)>;
            RemotePartsSource(std::vector<RemotePart> parts, int64_t total, Fetch fetch = {}); // default fetch: HTTP Range
            ~RemotePartsSource() override;
            int64_t size() const override { return m_total; }
            int read(int64_t offset, uint8_t *buf, int size) override;
            void cancel() override;
            bool prebuffer(int blocks, int timeoutMs) override;
            int64_t bytesFetched() const { return m_fetched.load(); }

        private:
            std::shared_ptr<const std::vector<uint8_t>> block(int64_t index); // blocking
            bool fetchBlock(int64_t index, std::vector<uint8_t> &out);
            void prefetchLoop();
            void store(int64_t index, std::shared_ptr<const std::vector<uint8_t>> data);
            std::vector<RemotePart> m_parts;
            int64_t m_total;
            Fetch m_fetch;
            std::unique_ptr<HttpSession> m_http;
            std::mutex m_mutex;
            std::condition_variable m_cv;
            std::map<int64_t, std::shared_ptr<const std::vector<uint8_t>>> m_blocks;
            std::map<int64_t, uint64_t> m_used; // block -> last use, for eviction
            std::set<int64_t> m_loading;
            uint64_t m_clock = 0;
            int64_t m_wanted = -1; // the block the player read last; the read-ahead follows it
            std::atomic<bool> m_cancelled{false};
            std::atomic<int64_t> m_fetched{0};
            std::vector<std::thread> m_prefetch;
    };
}
