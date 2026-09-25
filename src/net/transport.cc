#include "transport.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../common/logging.h"

namespace {
constexpr size_t kMaxConnections = 256;
}  // namespace

namespace strata {

namespace {

Status WriteAll(int fd, const uint8_t* p, size_t n) {
  size_t done = 0;
  while (done < n) {
    ssize_t w = ::send(fd, p + done, n - done, MSG_NOSIGNAL);
    if (w < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        return Status::Timeout("send timed out");
      }
      return Status::Unavailable(std::string("send: ") + strerror(errno));
    }
    done += size_t(w);
  }
  return Status::Ok();
}

Status ReadAll(int fd, uint8_t* p, size_t n) {
  size_t done = 0;
  while (done < n) {
    ssize_t r = ::recv(fd, p + done, n - done, 0);
    if (r < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        return Status::Timeout("receive timed out");
      }
      return Status::Unavailable(std::string("recv: ") + strerror(errno));
    }
    if (r == 0) return Status::Unavailable("peer closed the connection");
    done += size_t(r);
  }
  return Status::Ok();
}

bool SplitEndpoint(const std::string& ep, std::string* host, int* port) {
  const size_t colon = ep.find_last_of(':');
  if (colon == std::string::npos) return false;
  *host = ep.substr(0, colon);
  *port = atoi(ep.c_str() + colon + 1);
  return *port > 0 && *port < 65536;
}

void SetTimeouts(int fd, int ms) {
  struct timeval tv;
  tv.tv_sec = ms / 1000;
  tv.tv_usec = (ms % 1000) * 1000;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  int one = 1;
  // Scan replies are latency sensitive and often small; Nagle would add a
  // round trip of delay for no benefit here.
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

}  // namespace

Status WriteFrame(int fd, MsgType type, const std::vector<uint8_t>& payload) {
  if (payload.size() + 1 > kMaxFrame) return Status::InvalidArgument("frame too large");
  std::vector<uint8_t> head;
  PutU32(&head, uint32_t(payload.size() + 1));
  PutU8(&head, uint8_t(type));
  STRATA_RETURN_IF_ERROR(WriteAll(fd, head.data(), head.size()));
  if (!payload.empty()) STRATA_RETURN_IF_ERROR(WriteAll(fd, payload.data(), payload.size()));
  return Status::Ok();
}

Status ReadFrame(int fd, Frame* out) {
  uint8_t head[5];
  STRATA_RETURN_IF_ERROR(ReadAll(fd, head, 5));
  const uint32_t len = uint32_t(head[0]) | uint32_t(head[1]) << 8 |
                       uint32_t(head[2]) << 16 | uint32_t(head[3]) << 24;
  if (len == 0 || len > kMaxFrame) return Status::Corruption("frame length out of range");
  out->type = MsgType(head[4]);
  out->payload.resize(len - 1);
  if (len > 1) STRATA_RETURN_IF_ERROR(ReadAll(fd, out->payload.data(), len - 1));
  return Status::Ok();
}

// --------------------------------------------------------------------- client

CellClient::~CellClient() { Close(); }

void CellClient::Close() {
  if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
}

Status CellClient::Connect(const std::string& endpoint, int timeout_ms, CellClient* out) {
  std::string host;
  int port = 0;
  if (!SplitEndpoint(endpoint, &host, &port)) {
    return Status::InvalidArgument("endpoint must be host:port, got " + endpoint);
  }

  struct addrinfo hints;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo* res = nullptr;
  const std::string portstr = std::to_string(port);
  if (::getaddrinfo(host.c_str(), portstr.c_str(), &hints, &res) != 0 || !res) {
    return Status::Unavailable("cannot resolve " + endpoint);
  }

  int fd = ::socket(res->ai_family, res->ai_socktype, res->ai_protocol);
  if (fd < 0) {
    ::freeaddrinfo(res);
    return Status::Unavailable("socket: " + std::string(strerror(errno)));
  }
  SetTimeouts(fd, timeout_ms);

  // Non-blocking connect so the timeout bounds it; a cell whose host has gone
  // away would otherwise hold the caller for the kernel's SYN retry budget.
  const int flags = ::fcntl(fd, F_GETFL, 0);
  ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  int rc = ::connect(fd, res->ai_addr, res->ai_addrlen);
  if (rc != 0 && errno == EINPROGRESS) {
    struct pollfd p{fd, POLLOUT, 0};
    rc = ::poll(&p, 1, timeout_ms);
    if (rc <= 0) {
      ::close(fd);
      ::freeaddrinfo(res);
      return Status::Timeout("connect to " + endpoint + " timed out");
    }
    int err = 0;
    socklen_t elen = sizeof(err);
    ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen);
    if (err != 0) {
      ::close(fd);
      ::freeaddrinfo(res);
      return Status::Unavailable("connect to " + endpoint + ": " + strerror(err));
    }
  } else if (rc != 0) {
    ::close(fd);
    ::freeaddrinfo(res);
    return Status::Unavailable("connect to " + endpoint + ": " + strerror(errno));
  }
  ::fcntl(fd, F_SETFL, flags);
  ::freeaddrinfo(res);

  out->Close();
  out->fd_ = fd;
  out->endpoint_ = endpoint;
  return Status::Ok();
}

Status CellClient::Call(MsgType type, const std::vector<uint8_t>& req,
                        std::vector<uint8_t>* reply) {
  if (fd_ < 0) return Status::Unavailable("not connected to " + endpoint_);
  Status s = WriteFrame(fd_, type, req);
  if (!s.ok()) { Close(); return s; }
  Frame f;
  s = ReadFrame(fd_, &f);
  if (!s.ok()) { Close(); return s; }
  *reply = std::move(f.payload);
  return Status::Ok();
}

// --------------------------------------------------------------------- server

Server::Server(std::string host, int port, RequestHandler handler)
    : host_(std::move(host)), port_(port), handler_(std::move(handler)) {}

Server::~Server() { Stop(); }

Status Server::Start() {
  listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
  if (listen_fd_ < 0) return Status::Unavailable("socket: " + std::string(strerror(errno)));
  int one = 1;
  ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

  struct sockaddr_in a;
  memset(&a, 0, sizeof(a));
  a.sin_family = AF_INET;
  a.sin_port = htons(uint16_t(port_));
  if (host_.empty() || host_ == "0.0.0.0") a.sin_addr.s_addr = INADDR_ANY;
  else if (::inet_pton(AF_INET, host_.c_str(), &a.sin_addr) != 1) {
    return Status::InvalidArgument("cannot parse bind address " + host_);
  }
  if (::bind(listen_fd_, (struct sockaddr*)&a, sizeof(a)) != 0) {
    return Status::Unavailable("bind " + host_ + ":" + std::to_string(port_) + ": " +
                               strerror(errno));
  }
  if (::listen(listen_fd_, 128) != 0) {
    return Status::Unavailable("listen: " + std::string(strerror(errno)));
  }
  socklen_t alen = sizeof(a);
  if (::getsockname(listen_fd_, (struct sockaddr*)&a, &alen) == 0) {
    port_ = ntohs(a.sin_port);
  }
  accept_thread_ = std::thread([this] { AcceptLoop(); });
  LOG_INFO << "listening on " << host_ << ":" << port_;
  return Status::Ok();
}

void Server::Stop() {
  if (stop_.exchange(true)) return;

  // Stop accepting first, and join the accept thread, so that no new
  // connection can be registered after the sweep below.
  if (listen_fd_ >= 0) {
    ::shutdown(listen_fd_, SHUT_RDWR);
    ::close(listen_fd_);
    listen_fd_ = -1;
  }
  if (accept_thread_.joinable()) accept_thread_.join();

  // Break every live connection out of its blocking recv. The worker owns the
  // close; shutdown here only wakes it, so there is no double close.
  {
    std::lock_guard<std::mutex> g(conn_mu_);
    for (int fd : conn_fds_) ::shutdown(fd, SHUT_RDWR);
  }

  std::unique_lock<std::mutex> g(conn_mu_);
  conn_cv_.wait(g, [this] { return conn_fds_.empty(); });
}

void Server::RetireConnection(int fd) {
  std::lock_guard<std::mutex> g(conn_mu_);
  conn_fds_.erase(fd);
  ::close(fd);
  conn_cv_.notify_all();
}

void Server::AcceptLoop() {
  while (!stop_.load()) {
    struct sockaddr_in peer;
    socklen_t plen = sizeof(peer);
    int fd = ::accept(listen_fd_, (struct sockaddr*)&peer, &plen);
    if (fd < 0) {
      if (stop_.load()) break;
      if (errno == EINTR) continue;
      continue;
    }

    size_t active = 0;
    {
      std::lock_guard<std::mutex> g(conn_mu_);
      active = conn_fds_.size();
      // Shed rather than queue without bound. A cell that accepts every
      // connection during an incident just converts a load problem into an
      // out-of-memory problem.
      if (active < kMaxConnections && !stop_.load()) conn_fds_.insert(fd);
    }
    if (active >= kMaxConnections || stop_.load()) {
      ::close(fd);
      continue;
    }

    conns_.fetch_add(1, std::memory_order_relaxed);
    std::thread([this, fd] {
      Serve(fd);
      RetireConnection(fd);
    }).detach();
  }
}

void Server::Serve(int fd) {
  SetTimeouts(fd, 30000);
  while (!stop_.load()) {
    Frame f;
    Status s = ReadFrame(fd, &f);
    if (!s.ok()) return;  // peer closed, timed out, or sent a bad frame

    std::vector<uint8_t> reply;
    try {
      Reader r{Slice(f.payload)};
      reply = handler_(f.type, &r);
    } catch (const std::exception& e) {
      reply.clear();
      EncodeStatus(&reply, Status::Internal(std::string("handler threw: ") + e.what()));
    } catch (...) {
      reply.clear();
      EncodeStatus(&reply, Status::Internal("handler threw an unknown exception"));
    }
    if (!WriteFrame(fd, f.type, reply).ok()) return;
  }
}

}  // namespace strata
