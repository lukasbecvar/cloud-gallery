#include "core/Tasks.h"
#include "core/Log.h"
#include <SDL3/SDL.h>
#if defined(__linux__) && !defined(__ANDROID__)
#include <sys/syscall.h>
#include <unistd.h>
#endif
#include <exception>

namespace cg
{
    namespace
    {
        std::mutex g_mainMutex;
        std::vector<std::function<void()>> g_main;
        std::function<void()> g_wake;
    }

    void MainQueue::post(std::function<void()> fn)
    {
        std::function<void()> wake;
        {
            std::lock_guard l(g_mainMutex);
            g_main.push_back(std::move(fn));
            wake = g_wake;
        }
        if (wake)
        {
            wake();
        }
    }

    void MainQueue::drain()
    {
        std::vector<std::function<void()>> batch;
        {
            std::lock_guard l(g_mainMutex);
            batch.swap(g_main);
        }
        for (auto &fn : batch)
        {
            fn();
        }
    }

    void MainQueue::setWakeUp(std::function<void()> wake)
    {
        std::lock_guard l(g_mainMutex);
        g_wake = std::move(wake);
    }

    ThreadPool::ThreadPool(int threads, bool lifo, bool lowPriority): m_lifo(lifo), m_lowPriority(lowPriority)
    {
        for (int i = 0; i < threads; ++i)
        {
            m_threads.emplace_back([this] { run(); });
        }
    }

    ThreadPool::~ThreadPool()
    {
        {
            std::lock_guard l(m_mutex);
            m_stop = true;
            m_tasks.clear();
        }
        m_cv.notify_all();
        for (auto &t : m_threads)
        {
            t.join();
        }
    }

    void ThreadPool::submit(std::function<void()> task)
    {
        {
            std::lock_guard l(m_mutex);
            if (m_lifo)
            {
                m_tasks.push_front(std::move(task));
            }
            else
            {
                m_tasks.push_back(std::move(task));
            }
        }
        m_cv.notify_one();
    }

    size_t ThreadPool::pending() const
    {
        std::lock_guard l(m_mutex);
        return m_tasks.size();
    }

    void ThreadPool::clearPending()
    {
        std::lock_guard l(m_mutex);
        m_tasks.clear();
    }

    void ThreadPool::run()
    {
        if (m_lowPriority)
        {
            SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_LOW);
#if defined(__linux__) && !defined(__ANDROID__)
            // lowest best-effort disk priority too: staging gigabytes of an import must not starve the UI thread
            // (SQLite, thumbnails) or other programs; it still gets the disk whenever nobody else needs it
            constexpr int kWhoProcess = 1, kClassBestEffort = 2, kClassShift = 13, kLowestLevel = 7; // linux/ioprio.h
            syscall(SYS_ioprio_set, kWhoProcess, int(syscall(SYS_gettid)), (kClassBestEffort << kClassShift) | kLowestLevel);
#endif
        }
        for (;;)
        {
            std::function<void()> task;
            {
                std::unique_lock l(m_mutex);
                m_cv.wait(l, [this] { return m_stop || !m_tasks.empty(); });
                if (m_stop)
                {
                    return;
                }
                task = std::move(m_tasks.front());
                m_tasks.pop_front();
            }
            try
            {
                task();
            }
            catch (const std::exception &e)
            {
                log::error("pool", std::string("task threw: ") + e.what());
            }
            catch (...)
            {
                log::error("pool", "task threw an unknown exception");
            }
        }
    }
}
