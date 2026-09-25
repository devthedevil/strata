// Copyright (c) 2026 Strata authors. MIT licence.
#pragma once
#include <string>
#include <utility>

namespace strata {

// Error codes are part of the wire contract. A client must be able to decide
// "may I retry this?" without parsing a human-readable message, so retryability
// is a property of the code rather than a guess made at the call site.
enum class Code : int {
  kOk = 0,
  kInvalidArgument = 1,   // caller's fault, never retryable
  kNotFound = 2,
  kCorruption = 3,        // checksum or structural failure on read
  kIoError = 4,           // transient device or syscall failure
  kUnavailable = 5,       // cell is up but cannot serve right now
  kTimeout = 6,
  kNotSupported = 7,      // offload not possible; caller should fall back
  kInternal = 8,
};

const char* CodeName(Code c);

// True when re-issuing the identical request may succeed. Scan requests are
// idempotent per extent (see docs/fault-tolerance.md), so a retryable failure
// can always be re-driven at another replica without double counting.
bool IsRetryable(Code c);

class Status {
 public:
  Status() : code_(Code::kOk) {}
  Status(Code c, std::string msg) : code_(c), msg_(std::move(msg)) {}

  static Status Ok() { return Status(); }
  static Status InvalidArgument(std::string m) { return {Code::kInvalidArgument, std::move(m)}; }
  static Status NotFound(std::string m) { return {Code::kNotFound, std::move(m)}; }
  static Status Corruption(std::string m) { return {Code::kCorruption, std::move(m)}; }
  static Status IoError(std::string m) { return {Code::kIoError, std::move(m)}; }
  static Status Unavailable(std::string m) { return {Code::kUnavailable, std::move(m)}; }
  static Status Timeout(std::string m) { return {Code::kTimeout, std::move(m)}; }
  static Status NotSupported(std::string m) { return {Code::kNotSupported, std::move(m)}; }
  static Status Internal(std::string m) { return {Code::kInternal, std::move(m)}; }

  bool ok() const { return code_ == Code::kOk; }
  Code code() const { return code_; }
  bool retryable() const { return IsRetryable(code_); }
  const std::string& message() const { return msg_; }
  std::string ToString() const;

 private:
  Code code_;
  std::string msg_;
};

#define STRATA_RETURN_IF_ERROR(expr)          \
  do {                                        \
    ::strata::Status _s = (expr);             \
    if (!_s.ok()) return _s;                  \
  } while (0)

}  // namespace strata
