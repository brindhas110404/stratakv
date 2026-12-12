#include "wal.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include "coding.h"
#include "crc32c.h"

namespace stratakv {
namespace {

Status ErrnoStatus(const std::string& context, int err) {
  return Status::IOError(context + ": " + std::strerror(err));
}

// write() may write fewer bytes than asked; loop until all are written.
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

}  // namespace

WalWriter::~WalWriter() { Close(); }

Status WalWriter::Open(const std::string& path) {
  Close();
  int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
  if (fd < 0) return ErrnoStatus("open " + path, errno);
  fd_ = fd;
  path_ = path;
  return Status::OK();
}

Status WalWriter::AddRecord(std::string_view payload, bool sync) {
  if (fd_ < 0) return Status::IOError("WAL is not open");
  if (payload.size() > UINT32_MAX) return Status::InvalidArgument("WAL record too large");

  // Build header + payload in one buffer so the record goes out in a single
  // write() call in the common case.
  std::string record;
  record.reserve(kWalHeaderSize + payload.size());
  record.append(4, '\0');  // crc placeholder
  PutFixed32(&record, static_cast<uint32_t>(payload.size()));
  record.append(payload.data(), payload.size());

  uint32_t crc = crc32c::Value(record.data() + 4, record.size() - 4);
  std::string crc_bytes;
  PutFixed32(&crc_bytes, crc);
  std::memcpy(record.data(), crc_bytes.data(), 4);

  Status s = WriteAll(fd_, record.data(), record.size(), path_);
  if (s.ok() && sync) s = Sync();
  return s;
}

Status WalWriter::Sync() {
  if (fd_ < 0) return Status::IOError("WAL is not open");
#if defined(__APPLE__)
  // On macOS, fsync() does not force the drive to flush its cache;
  // F_FULLFSYNC does. Fall back to fsync if the filesystem refuses.
  if (::fcntl(fd_, F_FULLFSYNC) == 0) return Status::OK();
#endif
  if (::fsync(fd_) != 0) return ErrnoStatus("fsync " + path_, errno);
  return Status::OK();
}

Status WalWriter::Close() {
  if (fd_ < 0) return Status::OK();
  int r = ::close(fd_);
  fd_ = -1;
  if (r != 0) return ErrnoStatus("close " + path_, errno);
  return Status::OK();
}

Status ReadWal(const std::string& path,
               const std::function<Status(std::string_view payload)>& fn,
               WalReadResult* result) {
  *result = WalReadResult{};

  int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    if (errno == ENOENT) return Status::OK();  // no log yet: empty database
    return ErrnoStatus("open " + path, errno);
  }

  // Week 1 keeps it simple and reads the whole log into memory. The log is
  // bounded once Week 2 starts flushing the memtable and rotating logs.
  std::string data;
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
    data.append(buf, static_cast<size_t>(n));
  }
  ::close(fd);

  size_t pos = 0;
  while (true) {
    if (data.size() - pos < kWalHeaderSize) break;  // incomplete header
    const char* header = data.data() + pos;
    uint32_t stored_crc = DecodeFixed32(header);
    uint32_t length = DecodeFixed32(header + 4);
    if (data.size() - pos - kWalHeaderSize < length) break;  // incomplete payload

    uint32_t actual_crc = crc32c::Value(header + 4, 4 + static_cast<size_t>(length));
    if (actual_crc != stored_crc) break;  // torn or damaged record

    std::string_view payload(header + kWalHeaderSize, length);
    Status s = fn(payload);
    if (!s.ok()) return s;

    pos += kWalHeaderSize + length;
    ++result->records;
  }

  result->valid_bytes = pos;
  result->dropped_bytes = data.size() - pos;
  return Status::OK();
}

Status TruncateFile(const std::string& path, uint64_t size) {
  if (::truncate(path.c_str(), static_cast<off_t>(size)) != 0) {
    return ErrnoStatus("truncate " + path, errno);
  }
  return Status::OK();
}

}  // namespace stratakv
