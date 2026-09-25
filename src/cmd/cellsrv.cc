// cellsrv: the Strata storage cell daemon.
//
// One process owns one data directory and serves smart scans, ingest, smart
// file creation and backup planning over the framed protocol in src/net.
#include <signal.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "../cell/cell.h"
#include "../common/logging.h"
#include "../net/protocol.h"
#include "../net/service.h"
#include "../net/transport.h"

using namespace strata;

namespace {

volatile sig_atomic_t g_stop = 0;
void OnSignal(int) { g_stop = 1; }

void Usage() {
  fprintf(stderr,
          "usage: cellsrv --data-dir DIR [options]\n"
          "\n"
          "  --data-dir DIR        storage directory for this cell (required)\n"
          "  --id NAME             cell identifier reported to clients (default cell-0)\n"
          "  --port N              TCP port to listen on (default 7000)\n"
          "  --bind ADDR           bind address (default 0.0.0.0)\n"
          "  --dram-cache-mb N     DRAM cache size in MiB (default 64)\n"
          "  --flash-cache-mb N    flash cache file size in MiB, 0 disables (default 512)\n"
          "  --cu-rows N           rows per compression unit (default 8192)\n"
          "  --extent-mb N         soft extent size in MiB (default 8)\n"
          "  --log-level L         debug|info|warn|error (default info)\n");
}

}  // namespace

int main(int argc, char** argv) {
  Cell::Options opt;
  int port = 7000;
  std::string bind = "0.0.0.0";
  uint64_t dram_mb = 64, flash_mb = 512, extent_mb = 8;
  std::string level = "info";

  for (int i = 1; i < argc; i++) {
    const std::string a = argv[i];
    auto next = [&](const char* name) -> std::string {
      if (i + 1 >= argc) { fprintf(stderr, "%s needs a value\n", name); exit(2); }
      return argv[++i];
    };
    if (a == "--data-dir") opt.data_dir = next("--data-dir");
    else if (a == "--id") opt.cell_id = next("--id");
    else if (a == "--port") port = atoi(next("--port").c_str());
    else if (a == "--bind") bind = next("--bind");
    else if (a == "--dram-cache-mb") dram_mb = strtoull(next("--dram-cache-mb").c_str(), nullptr, 10);
    else if (a == "--flash-cache-mb") flash_mb = strtoull(next("--flash-cache-mb").c_str(), nullptr, 10);
    else if (a == "--cu-rows") opt.cu_rows = uint32_t(atoi(next("--cu-rows").c_str()));
    else if (a == "--extent-mb") extent_mb = strtoull(next("--extent-mb").c_str(), nullptr, 10);
    else if (a == "--log-level") level = next("--log-level");
    else if (a == "-h" || a == "--help") { Usage(); return 0; }
    else { fprintf(stderr, "unknown option %s\n", a.c_str()); Usage(); return 2; }
  }

  if (opt.data_dir.empty()) { Usage(); return 2; }
  if (level == "debug") SetLogLevel(LogLevel::kDebug);
  else if (level == "warn") SetLogLevel(LogLevel::kWarn);
  else if (level == "error") SetLogLevel(LogLevel::kError);
  else SetLogLevel(LogLevel::kInfo);

  opt.dram_cache_bytes = dram_mb << 20;
  opt.flash_cache_bytes = flash_mb << 20;
  opt.extent_bytes = extent_mb << 20;

  std::unique_ptr<Cell> cell;
  Status s = Cell::Open(opt, &cell);
  if (!s.ok()) {
    fprintf(stderr, "cannot open cell: %s\n", s.ToString().c_str());
    return 1;
  }

  auto handler = MakeCellHandler(cell.get());

  Server server(bind, port, handler);
  s = server.Start();
  if (!s.ok()) {
    fprintf(stderr, "cannot start server: %s\n", s.ToString().c_str());
    return 1;
  }

  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = OnSignal;
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);
  signal(SIGPIPE, SIG_IGN);

  LOG_INFO << "cell " << opt.cell_id << " ready on port " << server.port();
  while (!g_stop) ::usleep(100000);

  LOG_INFO << "shutting down";
  server.Stop();
  return 0;
}
