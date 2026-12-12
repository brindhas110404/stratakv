// StrataKV public API.
//
// A DB is a persistent, ordered map from byte-string keys to byte-string
// values, stored in one directory.
//
// Week 1 scope: every write goes to a write-ahead log (WAL) on disk and then
// to an in-memory sorted table (the memtable). On Open, the WAL is replayed to
// rebuild the memtable, so acknowledged writes survive a process crash.
// Flushing the memtable to sorted files on disk arrives in Week 2.
#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "stratakv/status.h"

namespace stratakv {

struct Options {
  // Create the database directory if it does not exist.
  bool create_if_missing = true;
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
};

}  // namespace stratakv
