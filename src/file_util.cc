#include "file_util.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>

namespace stratakv {
namespace {

Status ErrnoStatus(const std::string& context, int err) {
  return Status::IOError(context + ": " + std::strerror(err));
}

Status WriteAll(int fd, const char* data, size_t n, const std::string& path) {
  while (n > 0) {
    ssize_t w = ::write(fd, data, n);
    if (w < 0) {
      if (errno == EINTR) continue;
      return ErrnoStatus("write " + path, errno);
    }
    data += w;
    n -= static_cast<size_t>(w);
  }
  return Status::OK();
}

constexpr size_t kWriteBufferSize = 64 * 1024;

}  // namespace

Status SyncFd(int fd, const std::string& path_for_errors) {
#if defined(__APPLE__)
  if (::fcntl(fd, F_FULLFSYNC) == 0) return Status::OK();
  // Some filesystems (e.g. network mounts) refuse F_FULLFSYNC; fall back.
#endif
  if (::fsync(fd) != 0) return ErrnoStatus("fsync " + path_for_errors, errno);
  return Status::OK();
}

Status SyncDir(const std::string& dir) {
  int fd = ::open(dir.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return ErrnoStatus("open dir " + dir, errno);
  int r = ::fsync(fd);
  int err = errno;
  ::close(fd);
  if (r != 0) return ErrnoStatus("fsync dir " + dir, err);
  return Status::OK();
}

Status ReadFileToString(const std::string& path, std::string* out) {
  out->clear();
  int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return ErrnoStatus("open " + path, errno);
  char buf[1 << 16];
  while (true) {
    ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n < 0) {
      if (errno == EINTR) continue;
      int err = errno;
      ::close(fd);
      return ErrnoStatus("read " + path, err);
    }
    if (n == 0) break;
    out->append(buf, static_cast<size_t>(n));
  }
  ::close(fd);
  return Status::OK();
}

Status WriteFileAtomically(const std::string& dir, const std::string& name,
                           std::string_view contents) {
  const std::string final_path = dir + "/" + name;
  const std::string tmp_path = final_path + ".tmp";
  int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
  if (fd < 0) return ErrnoStatus("open " + tmp_path, errno);
  Status s = WriteAll(fd, contents.data(), contents.size(), tmp_path);
  if (s.ok()) s = SyncFd(fd, tmp_path);
  if (::close(fd) != 0 && s.ok()) s = ErrnoStatus("close " + tmp_path, errno);
  if (s.ok() && ::rename(tmp_path.c_str(), final_path.c_str()) != 0) {
    s = ErrnoStatus("rename " + tmp_path, errno);
  }
  if (s.ok()) s = SyncDir(dir);
  if (!s.ok()) ::unlink(tmp_path.c_str());
  return s;
}

Status ListDir(const std::string& dir, std::vector<std::string>* names) {
  names->clear();
  DIR* d = ::opendir(dir.c_str());
  if (d == nullptr) return ErrnoStatus("opendir " + dir, errno);
  while (dirent* e = ::readdir(d)) {
    std::string n = e->d_name;
    if (n != "." && n != "..") names->push_back(std::move(n));
  }
  ::closedir(d);
  return Status::OK();
}

Status RemoveFile(const std::string& path) {
  if (::unlink(path.c_str()) != 0) return ErrnoStatus("unlink " + path, errno);
  return Status::OK();
}

// ---------------- WritableFile ----------------

WritableFile::~WritableFile() { Close(); }

Status WritableFile::Create(const std::string& path) {
  Close();
  int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
  if (fd < 0) return ErrnoStatus("create " + path, errno);
  fd_ = fd;
  path_ = path;
  size_ = 0;
  buf_.clear();
  return Status::OK();
}

Status WritableFile::Append(std::string_view data) {
  if (fd_ < 0) return Status::IOError("file is not open");
  size_ += data.size();
  if (buf_.size() + data.size() <= kWriteBufferSize) {
    buf_.append(data.data(), data.size());
    return Status::OK();
  }
  Status s = Flush();
  if (!s.ok()) return s;
  if (data.size() <= kWriteBufferSize) {
    buf_.append(data.data(), data.size());
    return Status::OK();
  }
  return WriteAll(fd_, data.data(), data.size(), path_);
}

Status WritableFile::Flush() {
  if (fd_ < 0) return Status::IOError("file is not open");
  Status s = WriteAll(fd_, buf_.data(), buf_.size(), path_);
  buf_.clear();
  return s;
}

Status WritableFile::Sync() {
  Status s = Flush();
  if (s.ok()) s = SyncFd(fd_, path_);
  return s;
}

Status WritableFile::Close() {
  if (fd_ < 0) return Status::OK();
  Status s = Flush();
  if (::close(fd_) != 0 && s.ok()) s = ErrnoStatus("close " + path_, errno);
  fd_ = -1;
  return s;
}

// ---------------- RandomAccessFile ----------------

RandomAccessFile::~RandomAccessFile() {
  if (fd_ >= 0) ::close(fd_);
}

Status RandomAccessFile::Open(const std::string& path) {
  int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return ErrnoStatus("open " + path, errno);
  struct stat st;
  if (::fstat(fd, &st) != 0) {
    int err = errno;
    ::close(fd);
    return ErrnoStatus("stat " + path, err);
  }
  fd_ = fd;
  path_ = path;
  size_ = static_cast<uint64_t>(st.st_size);
  return Status::OK();
}

Status RandomAccessFile::Read(uint64_t offset, size_t n, std::string* out) const {
  if (offset > size_ || n > size_ - offset) {
    return Status::Corruption("read past end of " + path_);
  }
  out->resize(n);
  size_t done = 0;
  while (done < n) {
    ssize_t r = ::pread(fd_, out->data() + done, n - done, static_cast<off_t>(offset + done));
    if (r < 0) {
      if (errno == EINTR) continue;
      return ErrnoStatus("pread " + path_, errno);
    }
    if (r == 0) return Status::Corruption("unexpected end of " + path_);
    done += static_cast<size_t>(r);
  }
  return Status::OK();
}

}  // namespace stratakv
