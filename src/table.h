// Table: read-only access to one SSTable file.
//
// Opening a table reads its footer, index and Bloom filter into memory.
// Each lookup then costs at most one disk read (one data block), and zero
// if the Bloom filter rules the key out. A Table is immutable after Open, so
// any number of threads can call Get at the same time.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "file_util.h"
#include "stratakv/status.h"
#include "table_format.h"

namespace stratakv {

// Counters shared by all tables of a DB (for stats and benchmarks).
struct TableReadStats {
  std::atomic<uint64_t> bloom_checks{0};   // lookups that asked a filter
  std::atomic<uint64_t> bloom_negatives{0};  // ...and were told "not here"
  std::atomic<uint64_t> block_reads{0};    // data blocks read from disk
};

class Table {
 public:
  static Status Open(const std::string& path, uint64_t file_number,
                     std::shared_ptr<const Table>* table);

  enum class LookupResult { kFound, kDeleted, kNotPresent };

  // Finds the newest version of user_key stored in this file.
  Status Get(std::string_view user_key, LookupResult* result, std::string* value,
             TableReadStats* stats) const;

  // Calls fn(internal_key, value) for every entry, in sorted order.
  // Used by tests now and by compaction in Week 3.
  template <typename Fn>
  Status ForEach(Fn&& fn) const;

  uint64_t file_number() const { return file_number_; }
  uint64_t file_size() const { return file_.size(); }
  uint64_t num_entries() const { return footer_.num_entries; }
  bool has_filter() const { return !filter_.empty(); }

 private:
  struct IndexEntry {
    std::string last_key;  // internal key
    BlockHandle handle;
  };

  Table() = default;
  Status ReadBlock(const BlockHandle& handle, std::string* contents) const;

  RandomAccessFile file_;
  uint64_t file_number_ = 0;
  Footer footer_;
  std::vector<IndexEntry> index_;
  std::string filter_;
};

template <typename Fn>
Status Table::ForEach(Fn&& fn) const {
  std::string block;
  for (const IndexEntry& e : index_) {
    Status s = ReadBlock(e.handle, &block);
    if (!s.ok()) return s;
    std::string_view in(block);
    while (!in.empty()) {
      std::string_view key, value;
      if (!GetLengthPrefixed(&in, &key) || !GetLengthPrefixed(&in, &value)) {
        return Status::Corruption("bad entry in " + file_.path());
      }
      fn(key, value);
    }
  }
  return Status::OK();
}

}  // namespace stratakv
