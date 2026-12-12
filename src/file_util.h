// Small POSIX file helpers shared by the WAL, table files and the MANIFEST.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "stratakv/status.h"

namespace stratakv {

// Makes data already written to fd durable. On macOS this uses F_FULLFSYNC,
// because plain fsync() there does not flush the drive's own cache.
Status SyncFd(int fd, const std::string& path_for_errors);

// Makes a directory's entries (new, renamed or deleted files) durable.
Status SyncDir(const std::string& dir);

Status ReadFileToString(const std::string& path, std::string* out);

// Writes contents to dir/name so that after a crash the file holds either
// the old contents or the new ones, never a mix: write to name.tmp, fsync,
// rename over name, fsync the directory.
Status WriteFileAtomically(const std::string& dir, const std::string& name,
                           std::string_view contents);

// Lists the plain file names in dir.
Status ListDir(const std::string& dir, std::vector<std::string>* names);

Status RemoveFile(const std::string& path);

// Append-only file with a small user-space buffer, used to write tables.
class WritableFile {
 public:
  WritableFile() = default;
  ~WritableFile();
  WritableFile(const WritableFile&) = delete;
  WritableFile& operator=(const WritableFile&) = delete;

  // Creates path (fails if it already exists).
  Status Create(const std::string& path);
  Status Append(std::string_view data);
  Status Flush();  // hands buffered bytes to the OS
  Status Sync();   // Flush + make durable
  Status Close();
  uint64_t size() const { return size_; }

 private:
  int fd_ = -1;
  std::string path_;
  std::string buf_;
  uint64_t size_ = 0;
};

// Read-only file for positional reads. Read() uses pread(), which has no
// shared file offset, so many threads can read the same file at once.
class RandomAccessFile {
 public:
  RandomAccessFile() = default;
  ~RandomAccessFile();
  RandomAccessFile(const RandomAccessFile&) = delete;
  RandomAccessFile& operator=(const RandomAccessFile&) = delete;

  Status Open(const std::string& path);
  // Reads exactly n bytes at offset into *out, or returns an error.
  Status Read(uint64_t offset, size_t n, std::string* out) const;
  uint64_t size() const { return size_; }
  const std::string& path() const { return path_; }

 private:
  int fd_ = -1;
  std::string path_;
  uint64_t size_ = 0;
};

}  // namespace stratakv
