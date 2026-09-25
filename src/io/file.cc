#include "file.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>

namespace strata {

IoStats& GlobalIoStats() {
  static IoStats s;
  return s;
}

namespace {
std::string Err(const std::string& what, const std::string& path) {
  return what + " " + path + ": " + strerror(errno);
}
}  // namespace

File::~File() { if (fd_ >= 0) ::close(fd_); }

File& File::operator=(File&& o) noexcept {
  if (this != &o) {
    if (fd_ >= 0) ::close(fd_);
    fd_ = o.fd_; path_ = std::move(o.path_);
    o.fd_ = -1;
  }
  return *this;
}

Status File::OpenRead(const std::string& path, File* out) {
  int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    if (errno == ENOENT) return Status::NotFound(Err("open", path));
    return Status::IoError(Err("open", path));
  }
  out->Close();
  out->fd_ = fd;
  out->path_ = path;
  return Status::Ok();
}

Status File::OpenWrite(const std::string& path, File* out) {
  int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) return Status::IoError(Err("create", path));
  out->Close();
  out->fd_ = fd;
  out->path_ = path;
  return Status::Ok();
}

Status File::OpenReadWrite(const std::string& path, File* out) {
  int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) return Status::IoError(Err("create", path));
  out->Close();
  out->fd_ = fd;
  out->path_ = path;
  return Status::Ok();
}

Status File::Size(uint64_t* out) const {
  struct stat st;
  if (::fstat(fd_, &st) != 0) return Status::IoError(Err("fstat", path_));
  *out = uint64_t(st.st_size);
  return Status::Ok();
}

Status File::ReadAtInto(uint64_t off, size_t n, uint8_t* dst) const {
  size_t done = 0;
  while (done < n) {
    ssize_t r = ::pread(fd_, dst + done, n - done, off_t(off + done));
    if (r < 0) {
      if (errno == EINTR) continue;
      return Status::IoError(Err("pread", path_));
    }
    if (r == 0) {
      return Status::Corruption("short read on " + path_ + " at offset " +
                                std::to_string(off));
    }
    done += size_t(r);
  }
  GlobalIoStats().reads.fetch_add(1, std::memory_order_relaxed);
  GlobalIoStats().bytes_read.fetch_add(n, std::memory_order_relaxed);
  return Status::Ok();
}

Status File::ReadAt(uint64_t off, size_t n, std::vector<uint8_t>* out) const {
  out->resize(n);
  if (n == 0) return Status::Ok();
  return ReadAtInto(off, n, out->data());
}

Status File::Append(const void* data, size_t n) {
  const uint8_t* p = static_cast<const uint8_t*>(data);
  size_t done = 0;
  while (done < n) {
    ssize_t w = ::write(fd_, p + done, n - done);
    if (w < 0) {
      if (errno == EINTR) continue;
      return Status::IoError(Err("write", path_));
    }
    done += size_t(w);
  }
  GlobalIoStats().writes.fetch_add(1, std::memory_order_relaxed);
  GlobalIoStats().bytes_written.fetch_add(n, std::memory_order_relaxed);
  return Status::Ok();
}

Status File::Sync() {
  if (::fsync(fd_) != 0) return Status::IoError(Err("fsync", path_));
  GlobalIoStats().fsyncs.fetch_add(1, std::memory_order_relaxed);
  return Status::Ok();
}

Status File::Close() {
  if (fd_ >= 0) {
    int fd = fd_;
    fd_ = -1;
    if (::close(fd) != 0) return Status::IoError(Err("close", path_));
  }
  return Status::Ok();
}

std::string JoinPath(const std::string& a, const std::string& b) {
  if (a.empty()) return b;
  if (!a.empty() && a.back() == '/') return a + b;
  return a + "/" + b;
}

Status EnsureDirectory(const std::string& dir) {
  if (::mkdir(dir.c_str(), 0755) == 0) return Status::Ok();
  if (errno == EEXIST) {
    struct stat st;
    if (::stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) return Status::Ok();
    return Status::IoError(dir + " exists and is not a directory");
  }
  return Status::IoError(Err("mkdir", dir));
}

Status SyncDirectory(const std::string& dir) {
  int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) return Status::IoError(Err("opendir", dir));
  int rc = ::fsync(fd);
  ::close(fd);
  if (rc != 0) return Status::IoError(Err("fsync dir", dir));
  GlobalIoStats().fsyncs.fetch_add(1, std::memory_order_relaxed);
  return Status::Ok();
}

Status WriteFileAtomic(const std::string& path, const std::vector<uint8_t>& data) {
  const std::string tmp = path + ".tmp";
  {
    File f;
    STRATA_RETURN_IF_ERROR(File::OpenWrite(tmp, &f));
    STRATA_RETURN_IF_ERROR(f.Append(data.data(), data.size()));
    // fsync before rename: the rename is the commit point, and a rename that
    // is durable before its contents are is exactly how a file becomes a
    // correctly named block of zeroes after a power cut.
    STRATA_RETURN_IF_ERROR(f.Sync());
    STRATA_RETURN_IF_ERROR(f.Close());
  }
  if (::rename(tmp.c_str(), path.c_str()) != 0) {
    ::unlink(tmp.c_str());
    return Status::IoError(Err("rename", tmp));
  }
  size_t slash = path.find_last_of('/');
  return SyncDirectory(slash == std::string::npos ? "." : path.substr(0, slash));
}

Status ListDirectory(const std::string& dir, std::vector<std::string>* names) {
  names->clear();
  DIR* d = ::opendir(dir.c_str());
  if (!d) {
    if (errno == ENOENT) return Status::NotFound(Err("opendir", dir));
    return Status::IoError(Err("opendir", dir));
  }
  while (struct dirent* e = ::readdir(d)) {
    std::string n = e->d_name;
    if (n == "." || n == "..") continue;
    names->push_back(std::move(n));
  }
  ::closedir(d);
  std::sort(names->begin(), names->end());
  return Status::Ok();
}

Status RemoveFile(const std::string& path) {
  if (::unlink(path.c_str()) != 0 && errno != ENOENT) {
    return Status::IoError(Err("unlink", path));
  }
  return Status::Ok();
}

bool FileExists(const std::string& path) {
  struct stat st;
  return ::stat(path.c_str(), &st) == 0;
}

}  // namespace strata
