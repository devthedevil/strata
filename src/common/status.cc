#include "status.h"

namespace strata {

const char* CodeName(Code c) {
  switch (c) {
    case Code::kOk: return "ok";
    case Code::kInvalidArgument: return "invalid_argument";
    case Code::kNotFound: return "not_found";
    case Code::kCorruption: return "corruption";
    case Code::kIoError: return "io_error";
    case Code::kUnavailable: return "unavailable";
    case Code::kTimeout: return "timeout";
    case Code::kNotSupported: return "not_supported";
    case Code::kInternal: return "internal";
  }
  return "unknown";
}

bool IsRetryable(Code c) {
  switch (c) {
    // A transient device error, an overloaded cell, or a deadline exceeded may
    // all succeed on a second attempt, possibly at the mirror.
    case Code::kIoError:
    case Code::kUnavailable:
    case Code::kTimeout:
      return true;
    // Corruption is retryable *at a different replica* only. The coordinator
    // treats it that way explicitly rather than folding it in here, because
    // retrying corruption against the same cell is an infinite loop.
    default:
      return false;
  }
}

std::string Status::ToString() const {
  if (ok()) return "ok";
  std::string s = CodeName(code_);
  if (!msg_.empty()) { s += ": "; s += msg_; }
  return s;
}

}  // namespace strata
