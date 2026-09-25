#include "logging.h"

#include <ctime>
#include <sys/time.h>

namespace strata {

std::atomic<int> g_log_level{static_cast<int>(LogLevel::kInfo)};

void SetLogLevel(LogLevel l) {
  g_log_level.store(static_cast<int>(l), std::memory_order_relaxed);
}

namespace {
const char* Name(LogLevel l) {
  switch (l) {
    case LogLevel::kDebug: return "DEBUG";
    case LogLevel::kInfo:  return "INFO ";
    case LogLevel::kWarn:  return "WARN ";
    case LogLevel::kError: return "ERROR";
  }
  return "?????";
}
std::mutex g_mu;
}  // namespace

void LogWrite(LogLevel l, const std::string& msg) {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  struct tm tmv;
  time_t sec = tv.tv_sec;
  localtime_r(&sec, &tmv);
  char ts[32];
  strftime(ts, sizeof(ts), "%H:%M:%S", &tmv);

  // One lock, one fwrite: interleaved log lines from the scan threads are
  // worse than useless when diagnosing a failure mid-scan.
  std::lock_guard<std::mutex> g(g_mu);
  fprintf(stderr, "%s.%03d %s %s\n", ts, int(tv.tv_usec / 1000), Name(l), msg.c_str());
}

}  // namespace strata
