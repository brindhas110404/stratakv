// StrataKV public API.
//
// A DB is a persistent, ordered map from byte-string keys to byte-string
// values, stored in one directory.
//
// Write path: every write is appended to a write-ahead log (WAL) on disk,
// then inserted into an in-memory sorted table (the memtable). When the
// memtable grows past Options::write_buffer_size it is written out as an
// immutable sorted file (an SSTable, with a Bloom filter), a fresh log is
// started, and the MANIFEST is updated atomically to list the new file.
//
// Read path: memtable first (newest data), then table files from newest to
// oldest. The first version found wins; a deletion marker means NotFound.
//
// Not yet implemented (Week 3): compaction. Table files accumulate, so reads
// of keys in old files get slower as files pile up.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "stratakv/status.h"

namespace stratakv {

struct Options {
  // Create the database directory if it does not exist.
  bool create_if_missing = true;

  // Approximate memtable size at which it is written to a table file.
  // Bigger means fewer, larger files; smaller means less memory and faster
  // recovery (less log to replay).
  size_t write_buffer_size = 4 * 1024 * 1024;

  // Target size of a data block inside a table file. A lookup reads one block.
  size_t block_size = 4096;

  // Bloom filter size per key in each table file. 10 bits gives about a 1%
  // false-positive rate. 0 disables Bloom filters.
  int bloom_bits_per_key = 10;
};

// Counters for tests, benchmarks and curiosity.
struct DBStats {
  uint64_t num_tables = 0;       // live table files
  uint64_t table_bytes = 0;      // total size of live table files
  uint64_t memtable_bytes = 0;   // approximate size of the current memtable
  uint64_t flushes = 0;          // memtables written to tables since Open
  uint64_t bloom_checks = 0;     // table lookups that consulted a Bloom filter
  uint64_t bloom_skips = 0;      // ...where the filter said "not in this file"
  uint64_t block_reads = 0;      // data blocks read from table files
};

struct WriteOptions {
  // If true, the write is flushed to stable storage (fsync) before Put/Delete
  // returns. This protects against power loss and OS crashes.
  //
  // If false, the write is handed to the operating system before returning.
  // That is enough to survive the *process* being killed (kill -9), but not a
  // power failure. This is the same trade-off LevelDB and RocksDB offer.
  bool sync = false;
};

class DB {
 public:
  // Opens (or creates) the database stored in directory `path`.
  // Only one DB object may have a directory open at a time; a second Open on
  // the same directory, from this process or another, fails with IOError.
  static Status Open(const Options& options, const std::string& path,
                     std::unique_ptr<DB>* db);

  DB() = default;
  DB(const DB&) = delete;
  DB& operator=(const DB&) = delete;
  virtual ~DB() = default;

  // Sets key to value, replacing any existing value.
  virtual Status Put(const WriteOptions& options, std::string_view key,
                     std::string_view value) = 0;

  // Removes key. Deleting a key that does not exist is not an error.
  virtual Status Delete(const WriteOptions& options, std::string_view key) = 0;

  // On success stores the value in *value and returns OK.
  // Returns NotFound if the key does not exist or was deleted.
  virtual Status Get(std::string_view key, std::string* value) = 0;

  // Writes the current memtable to a table file now (normally this happens
  // automatically when the memtable is full). Does nothing if it is empty.
  virtual Status Flush() = 0;

  virtual DBStats GetStats() = 0;
};

}  // namespace stratakv
