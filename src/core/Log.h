#pragma once

#include <string>

namespace cg::log
{
    enum class Level
    {
        Debug,
        Info,
        Warning,
        Error
    };

    void init(const std::string &dir);
    void setDebug(bool on);
    void write(Level level, const char *category, const std::string &message);

    inline void debug(const char *cat, const std::string &m)
    {
        write(Level::Debug, cat, m);
    }
    
    inline void info(const char *cat, const std::string &m)
    {
        write(Level::Info, cat, m);
    }
    
    inline void warn(const char *cat, const std::string &m)
    {
        write(Level::Warning, cat, m);
    }

    inline void error(const char *cat, const std::string &m)
    {
        write(Level::Error, cat, m);
    }

    // Failed-operation log (logs/failed-uploads.log), kept separate from progress noise.
    void fail(const char *category, const std::string &message);
    std::string failedLogPath();
}
