#include "core/log.hpp"
#include <cstdio>
#include <ctime>
#include <mutex>

namespace wr {

namespace {
LogLevel g_level = LogLevel::Info;
std::mutex g_log_mu;

const char* level_str(LogLevel l) {
    switch (l) {
        case LogLevel::Debug: return "DBG";
        case LogLevel::Info:  return "INF";
        case LogLevel::Warn:  return "WRN";
        case LogLevel::Error: return "ERR";
    }
    return "???";
}
} // namespace

void set_log_level(LogLevel level) {
    g_level = level;
}

void log_msg(LogLevel level, const char* tag, const std::string& msg) {
    if (static_cast<int>(level) < static_cast<int>(g_level)) return;
    std::lock_guard<std::mutex> lk(g_log_mu);
    std::time_t now = std::time(nullptr);
    std::tm tm_buf{};
    localtime_r(&now, &tm_buf);
    char ts[32];
    std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm_buf);
    std::fprintf(stderr, "[%s] [%s] [%s] %s\n", ts, level_str(level), tag, msg.c_str());
    std::fflush(stderr);
}

} // namespace wr
