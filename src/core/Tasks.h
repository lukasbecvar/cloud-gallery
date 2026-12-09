#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace cg
{
    class MainQueue
    {
        public:
            static void post(std::function<void()> fn);
            static void drain();
            static void setWakeUp(std::function<void()> wake);
    };

    class ThreadPool
    {
        public:
            explicit ThreadPool(int threads, bool lifo = false, bool lowPriority = false);
            ~ThreadPool();
            ThreadPool(const ThreadPool &) = delete;
            ThreadPool &operator=(const ThreadPool &) = delete;
            void submit(std::function<void()> task);
            size_t pending() const;
            void clearPending();

        private:
            void run();
            bool m_lifo;
            bool m_lowPriority;
            bool m_stop = false;
            mutable std::mutex m_mutex;
            std::condition_variable m_cv;
            std::deque<std::function<void()>> m_tasks;
            std::vector<std::thread> m_threads;
    };
}
