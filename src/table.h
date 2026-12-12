// Table: read-only access to one SSTable file.
//
// Opening a table reads its footer, index and Bloom filter into memory, and
// records its smallest and largest key (compaction uses those to find which
// files overlap). Each lookup then costs at most one block read, served from
// the block cache when possible, and zero if the Bloom filter rules the key
// out. A Table is immutable after Open, so any number of threads can use it.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "block_cache.h"
#include "file_util.h"
#include "internal_key.h"
#include "iterator.h"
#include "stratakv/status.h"
#include "table_format.h"

namespace stratakv {

// Counters shared by all tables of a DB (for stats and benchmarks).
struct TableReadStats {
  std::atomic<uint64_t> bloom_checks{0};     // lookups that asked a filter
  std::atomic<uint64_t> bloom_negatives{0};  // ...and were told "not here"
  std::atomic<uint64_t> block_reads{0};      // blocks read from disk (cache misses)
};

// How a read should go: where to count, which cache to use.
struct ReadContext {
  TableReadStats* stats = nullptr;  // may be null
  BlockCache* cache = nullptr;      // may be null: no caching
  // Compaction reads every block once; caching those would push out the
  // blocks that point lookups actually reuse.
  bool fill_cache = true;
};

class Table {
 public:
  static Status Open(const std::string& path, uint64_t file_number,
                     std::shared_ptr<const Table>* table);

  enum class LookupResult { kFound, kDeleted, kNotPresent };

  // Finds the newest version of user_key stored in this file.
  Status Get(std::string_view user_key, LookupResult* result, std::string* value,
             const ReadContext& ctx) const;

  // Calls fn(internal_key, value) for every entry, in sorted order.
  template <typename Fn>
  Status ForEach(Fn&& fn) const;

  uint64_t file_number() const { return file_number_; }
  uint64_t file_size() const { return file_.size(); }
  uint64_t num_entries() const { return footer_.num_entries; }
  bool has_filter() const { return !filter_.empty(); }

  // Smallest and largest internal keys in the file, and their user keys.
  const std::string& smallest() const { return smallest_; }
  const std::string& largest() const { return largest_; }
  std::string_view smallest_user_key() const { return ExtractUserKey(smallest_); }
  std::string_view largest_user_key() const { return ExtractUserKey(largest_); }

  // True if user_key could be in this file judging by its key range.
  bool MayContainUserKey(std::string_view user_key) const {
    return user_key >= smallest_user_key() && user_key <= largest_user_key();
  }

 private:
  friend class TableIterator;

  struct IndexEntry {
    std::string last_key;  // internal key
    BlockHandle handle;
  };

  Table() = default;
  // Reads and checksums a block, going through the cache if there is one.
  Status ReadBlock(const BlockHandle& handle, const ReadContext& ctx,
                   BlockCache::Block* block) const;
  Status ReadBlockUncached(const BlockHandle& handle, std::string* contents) const;

  RandomAccessFile file_;
  uint64_t file_number_ = 0;
  Footer footer_;
  std::vector<IndexEntry> index_;
  std::string filter_;
  std::string smallest_;
  std::string largest_;
};

// Iterator over every entry of a table. Holds a reference to the table, so
// the table (and its open file) stays alive as long as the iterator does.
std::unique_ptr<InternalIterator> NewTableIterator(std::shared_ptr<const Table> table,
                                                   const ReadContext& ctx);

template <typename Fn>
Status Table::ForEach(Fn&& fn) const {
  std::string block;
  for (const IndexEntry& e : index_) {
    Status s = ReadBlockUncached(e.handle, &block);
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
