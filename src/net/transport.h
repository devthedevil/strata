#pragma once
#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <set>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "../common/status.h"
#include "protocol.h"

namespace strata {

// A framed message: a type plus its payload.
struct Frame {
  MsgType type = MsgType::kPing;
  std::vector<uint8_t> payload;
};

// Blocking framed reads and writes over one socket. Both sides use the same
// pair, so a bug in framing shows up symmetrically rather than only under load.
Status WriteFrame(int fd, MsgType type, const std::vector<uint8_t>& payload);
Status ReadFrame(int fd, Frame* out);

// --------------------------------------------------------------------- client

class CellClient {
 public:
  CellClient() = default;
  ~CellClient();
  CellClient(const CellClient&) = delete;
  CellClient& operator=(const CellClient&) = delete;

  // host:port. The timeout applies separately to connect, send and receive, so
  // a cell that accepts the connection and then stops talking still trips it.
  static Status Connect(const std::string& endpoint, int timeout_ms, CellClient* out);

  bool connected() const { return fd_ >= 0; }
  const std::string& endpoint() const { return endpoint_; }
  void Close();

  Status Call(MsgType type, const std::vector<uint8_t>& req, std::vector<uint8_t>* reply);

 private:
  int fd_ = -1;
  std::string endpoint_;
};

// --------------------------------------------------------------------- server

// Handler returns the reply payload. It must not throw; the server turns any
// escaped exception into an internal error so one bad request cannot take the
// cell down.
using RequestHandler = std::function<std::vector<uint8_t>(MsgType, Reader*)>;

class Server {
 public:
  Server(std::string bind_host, int port, RequestHandler handler);
  ~Server();

  Status Start();
  void Stop();
  int port() const { return port_; }   // resolved port, useful when asked for 0
  uint64_t connections() const { return conns_.load(); }

 private:
  void AcceptLoop();
  void Serve(int fd);
  void RetireConnection(int fd);

  std::string host_;
  int port_;
  int listen_fd_ = -1;
  RequestHandler handler_;
  std::thread accept_thread_;
  std::atomic<bool> stop_{false};
  std::atomic<uint64_t> conns_{0};

  // Connection threads are detached, so shutdown has to wait for them
  // explicitly: a worker still blocked in recv when the Server is destroyed
  // would otherwise read freed memory. Stop shuts down each live socket to
  // break the worker out of its read, then waits for the set to empty.
  mutable std::mutex conn_mu_;
  std::condition_variable conn_cv_;
  std::set<int> conn_fds_;
};

}  // namespace strata
