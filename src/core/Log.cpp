#include "core/Log.h"
#include "core/Util.h"
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <mutex>

namespace cg::log
{
    namespace
    {
        std::mutex g_mutex;
        std::FILE *g_file = nullptr;
        bool g_debug = false;
    }

    void init(const std::string &dir)
    {
        std::lock_guard l(g_mutex);
        const std::string logDir = joinPath(dir, "logs");
        makeDirs(logDir);
        const std::string path = joinPath(logDir, "cloud-gallery.log");
        std::error_code ec;
        if (std::filesystem::file_size(path, ec) > 2 * 1024 * 1024 && !ec)
        {
            std::filesystem::rename(path, path + ".1", ec);
        }
        g_file = std::fopen(path.c_str(), "a");
    }

    void setDebug(bool on)
    {
        g_debug = on;
    }

    void write(Level level, const char *category, const std::string &message)
    {
        if (level == Level::Debug && !g_debug)
        {
            return;
        }
        static const char *names[] = {"debug", "info", "warning", "error"};
        const int64_t ms = nowMs();
        const std::time_t t = std::time_t(ms / 1000);
        std::tm tm{};
#ifdef _WIN32
        localtime_s(&tm, &t);
#else
        localtime_r(&t, &tm);
#endif
        char ts[32];
        std::strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%S", &tm);
        std::lock_guard l(g_mutex);
        std::fprintf(stderr, "%s.%03d [%s] %s: %s\n", ts, int(ms % 1000), names[int(level)], category, message.c_str());
        if (g_file)
        {
            std::fprintf(g_file, "%s.%03d [%s] %s: %s\n", ts, int(ms % 1000), names[int(level)], category, message.c_str());
            std::fflush(g_file);
        }
    }
}
