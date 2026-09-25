#pragma once
#include <atomic>
#include <cstdio>
#include <mutex>
#include <sstream>
#include <string>

namespace strata {

enum class LogLevel : int { kDebug = 0, kInfo = 1, kWarn = 2, kError = 3 };

// Process-wide level. Atomic because the operator CLI can raise it on a running
// cell without a restart.
extern std::atomic<int> g_log_level;
void SetLogLevel(LogLevel l);
void LogWrite(LogLevel l, const std::string& msg);

class LogStream {
 public:
  explicit LogStream(LogLevel l) : level_(l) {}
  ~LogStream() { LogWrite(level_, os_.str()); }
  std::ostringstream& stream() { return os_; }

 private:
  LogLevel level_;
  std::ostringstream os_;
};

#define STRATA_LOG(lvl)                                                    \
  if (static_cast<int>(::strata::LogLevel::lvl) < ::strata::g_log_level.load( \
          std::memory_order_relaxed)) {                                    \
  } else                                                                   \
    ::strata::LogStream(::strata::LogLevel::lvl).stream()

#define LOG_DEBUG STRATA_LOG(kDebug)
#define LOG_INFO  STRATA_LOG(kInfo)
#define LOG_WARN  STRATA_LOG(kWarn)
#define LOG_ERROR STRATA_LOG(kError)

}  // namespace strata
