#pragma once
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "../common/status.h"

namespace strata {

// Counters for the storage IO path. These are the numbers an operator looks at
// first when a scan is slow, and the numbers the offload efficiency figure is
// computed from, so they are maintained on the hot path rather than sampled.
struct IoStats {
  std::atomic<uint64_t> reads{0};
  std::atomic<uint64_t> bytes_read{0};
  std::atomic<uint64_t> writes{0};
  std::atomic<uint64_t> bytes_written{0};
  std::atomic<uint64_t> fsyncs{0};

  void Reset() {
    reads = 0; bytes_read = 0; writes = 0; bytes_written = 0; fsyncs = 0;
  }
};

IoStats& GlobalIoStats();

// A read-only or read-write file handle. All reads are positional, so one
// handle is shared safely across every scan thread without a seek lock.
class File {
 public:
  File() = default;
  ~File();
  File(const File&) = delete;
  File& operator=(const File&) = delete;
  File(File&& o) noexcept { *this = std::move(o); }
  File& operator=(File&& o) noexcept;

  static Status OpenRead(const std::string& path, File* out);
  static Status OpenWrite(const std::string& path, File* out);  // create/truncate
  // Create/truncate and keep the handle readable. The flash cache needs this:
  // it writes slabs and reads them back through the same descriptor.
  static Status OpenReadWrite(const std::string& path, File* out);

  bool valid() const { return fd_ >= 0; }
  int fd() const { return fd_; }
  const std::string& path() const { return path_; }

  Status Size(uint64_t* out) const;

  // Reads exactly n bytes at off, retrying short reads. A read that runs off
  // the end is kCorruption, not a short buffer: every caller derived its offset
  // from a structure that claimed the bytes were there.
  Status ReadAt(uint64_t off, size_t n, std::vector<uint8_t>* out) const;
  Status ReadAtInto(uint64_t off, size_t n, uint8_t* dst) const;

  Status Append(const void* data, size_t n);
  Status Sync();
  Status Close();

 private:
  int fd_ = -1;
  std::string path_;
};

// Durable publish: write the whole payload to a sibling temporary file, fsync
// it, rename it into place, then fsync the directory. A crash at any point
// leaves either the previous file or the new one, never a half-written file
// that parses as valid because its footer happened to land.
Status WriteFileAtomic(const std::string& path, const std::vector<uint8_t>& data);

Status SyncDirectory(const std::string& dir);
Status EnsureDirectory(const std::string& dir);
Status ListDirectory(const std::string& dir, std::vector<std::string>* names);
Status RemoveFile(const std::string& path);
bool FileExists(const std::string& path);
std::string JoinPath(const std::string& a, const std::string& b);

}  // namespace strata
