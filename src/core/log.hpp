#pragma once
#include <string>

namespace wr {

enum class LogLevel { Debug, Info, Warn, Error };

void set_log_level(LogLevel level);
void log_msg(LogLevel level, const char* tag, const std::string& msg);

inline void log_debug(const char* tag, const std::string& msg) { log_msg(LogLevel::Debug, tag, msg); }
inline void log_info(const char* tag, const std::string& msg)  { log_msg(LogLevel::Info, tag, msg); }
inline void log_warn(const char* tag, const std::string& msg)  { log_msg(LogLevel::Warn, tag, msg); }
inline void log_error(const char* tag, const std::string& msg) { log_msg(LogLevel::Error, tag, msg); }

} // namespace wr
