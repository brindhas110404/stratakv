// Write-ahead log (WAL).
//
// Rule: a write is appended to the log on disk BEFORE it is applied in
// memory and BEFORE the caller is told it succeeded. After a crash, replaying
// the log rebuilds everything that was acknowledged.
//
// On-disk record format (all integers little-endian):
//
//   +-----------+------------+---------------------+
//   | crc32c(4) | length(4)  | payload (length B)  |
//   +-----------+------------+---------------------+
//
//   crc32c covers the length field AND the payload, so a corrupted length is
//   caught too.
//
// A crash can stop a write half-way, leaving a "torn" record at the end of
// the file. The reader stops at the first record that is incomplete or fails
// its checksum, and reports where the valid data ends so the caller can cut
// the garbage off before appending new records after it.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include "stratakv/status.h"

namespace stratakv {

constexpr size_t kWalHeaderSize = 8;  // crc32c + length

class WalWriter {
 public:
  WalWriter() = default;
  ~WalWriter();
  WalWriter(const WalWriter&) = delete;
  WalWriter& operator=(const WalWriter&) = delete;

  // Opens path for appending, creating it if needed.
  Status Open(const std::string& path);

  // Appends one record. If sync is true, also fsyncs the file before
  // returning. On failure the log may end in a partial record; the caller
  // must stop writing to this log.
  Status AddRecord(std::string_view payload, bool sync);

  Status Sync();
  Status Close();

 private:
  int fd_ = -1;
  std::string path_;
};

struct WalReadResult {
  uint64_t records = 0;        // complete, valid records delivered
  uint64_t valid_bytes = 0;    // file offset where valid data ends
  uint64_t dropped_bytes = 0;  // bytes after valid_bytes that were ignored
};

// Reads every valid record in path and calls fn(payload) for each, in order.
// Stops at the first incomplete or corrupt record (a torn tail after a crash
// is normal and not an error). If fn returns a non-OK status, reading stops
// and that status is returned. A missing file is treated as an empty log.
Status ReadWal(const std::string& path,
               const std::function<Status(std::string_view payload)>& fn,
               WalReadResult* result);

// Cuts the file down to `size` bytes (used to remove a torn tail).
Status TruncateFile(const std::string& path, uint64_t size);

}  // namespace stratakv
