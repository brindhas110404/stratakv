// StrataKV public API.
//
// A DB is a persistent, ordered map from byte-string keys to byte-string
// values, stored in one directory, organized as a log-structured merge tree:
//
//   * Writes go to a write-ahead log on disk, then to an in-memory sorted
//     table (the memtable).
//   * A full memtable is flushed to an immutable sorted file in level 0.
//   * A background thread compacts files level by level (L0 -> L1 -> L2 ...),
//     keeping only the newest version of each key and dropping deletions.
//   * Reads check the memtable, then level 0, then at most one file per
//     deeper level, with Bloom filters and a block cache to avoid disk reads.
//   * Iterators give ordered range scans over a consistent snapshot.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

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

  // Memory for caching recently read table blocks (LRU). 0 disables it.
  size_t block_cache_size = 8 * 1024 * 1024;

  // ---- compaction ----

  // Compact level 0 once it has this many files.
  int l0_compaction_trigger = 4;
  // If level 0 reaches this many files, writes wait for compaction to catch
  // up ("write stall") instead of letting reads get ever slower.
  int l0_stop_writes_trigger = 12;
  // Compaction output files are cut at about this size.
  size_t target_file_size = 2 * 1024 * 1024;
  // Target size of level 1; each deeper level is level_size_multiplier
  // times bigger (10 MB, 100 MB, 1 GB, ... by default).
  uint64_t max_bytes_for_level_base = 10 * 1024 * 1024;
  double level_size_multiplier = 10;
};

// Counters for tests, benchmarks and curiosity.
struct DBStats {
  uint64_t num_tables = 0;       // live table files, all levels
  uint64_t table_bytes = 0;      // total size of live table files
  std::vector<uint64_t> files_per_level;  // number of files in L0, L1, ...
  std::vector<uint64_t> bytes_per_level;
  uint64_t memtable_bytes = 0;   // approximate size of the current memtable

  uint64_t flushes = 0;          // memtables written to level 0 since Open
  uint64_t flush_bytes_written = 0;
  uint64_t compactions = 0;      // compactions finished since Open
  uint64_t compaction_bytes_read = 0;
  uint64_t compaction_bytes_written = 0;
  uint64_t compaction_entries_dropped = 0;  // old versions and tombstones removed
  uint64_t write_stalls = 0;     // times a write waited for compaction

  uint64_t bloom_checks = 0;     // table lookups that consulted a Bloom filter
  uint64_t bloom_skips = 0;      // ...where the filter said "not in this file"
  uint64_t block_reads = 0;      // blocks read from disk (block cache misses)
  uint64_t cache_hits = 0;       // blocks served from the block cache
  uint64_t cache_misses = 0;
};

// Iterates over the database in key order. It sees a consistent snapshot:
// the data as it was when the iterator was created, even while other
// threads keep writing, flushing and compacting. Forward only.
class Iterator {
 public:
  virtual ~Iterator() = default;

  virtual bool Valid() const = 0;
  virtual void SeekToFirst() = 0;
  // Positions at the first key >= target.
  virtual void Seek(std::string_view target) = 0;
  // REQUIRES: Valid().
  virtual void Next() = 0;
  // REQUIRES: Valid(). The views stay valid until the iterator moves.
  virtual std::string_view key() const = 0;
  virtual std::string_view value() const = 0;
  // Not OK if an error (for example a damaged file) stopped the iteration.
  virtual Status status() const = 0;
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

  // Writes the current memtable to a level-0 file now (normally this
  // happens automatically when the memtable is full). Does nothing if empty.
  virtual Status Flush() = 0;

  // Returns an iterator over a snapshot of the database. The iterator keeps
  // the files it needs alive, so it is safe to keep it while writing.
  virtual std::unique_ptr<Iterator> NewIterator() = 0;

  // Blocks until background compaction has nothing left to do (useful for
  // tests and benchmarks). Returns the background error, if any.
  virtual Status WaitForCompactions() = 0;

  virtual DBStats GetStats() = 0;
};

}  // namespace stratakv
