// MemTable: the in-memory, sorted buffer of recent writes.
//
// Every Put and Delete is stored as a versioned entry:
//
//     (user_key, sequence_number, type, value)
//
// The sequence number is a counter that increases with every write. A Delete
// is not a removal; it is a new entry with type kDeletion (a "tombstone").
// This matters in Stage 2+: an older value for the key may still sit in a file
// on disk, and the tombstone is what hides it.
//
// Entries are ordered by user_key ascending, then sequence number DESCENDING,
// so for any key the newest version comes first. A lookup seeks to
// (key, max sequence) and the first entry it lands on is the latest version.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "internal_key.h"
#include "iterator.h"
#include "skiplist.h"

namespace stratakv {

struct MemEntry {
  std::string user_key;
  SequenceNumber seq = 0;
  ValueType type = ValueType::kValue;
  std::string value;
};

struct MemEntryComparator {
  int operator()(const MemEntry& a, const MemEntry& b) const {
    int r = a.user_key.compare(b.user_key);
    if (r != 0) return r;
    if (a.seq > b.seq) return -1;  // newer first
    if (a.seq < b.seq) return +1;
    return 0;
  }
};

class MemTable {
 public:
  using Table = SkipList<MemEntry, MemEntryComparator>;

  MemTable() : table_(MemEntryComparator{}) {}

  // REQUIRES: external synchronization (single writer).
  void Add(SequenceNumber seq, ValueType type, std::string_view key, std::string_view value);

  enum class LookupResult { kFound, kDeleted, kNotPresent };

  // Finds the newest version of key. Safe to call concurrently with Add.
  // kFound: *value is set. kDeleted: the newest version is a tombstone.
  // kNotPresent: this memtable has no entry for key.
  LookupResult Get(std::string_view key, std::string* value) const;

  // Rough bytes used; the DB flushes the memtable to disk when this passes
  // Options::write_buffer_size.
  size_t ApproximateMemoryUsage() const {
    return memory_usage_.load(std::memory_order_relaxed);
  }
  size_t NumEntries() const { return table_.size(); }

  Table::Iterator NewIterator() const { return Table::Iterator(&table_); }

  // Iterator over internal keys (see iterator.h). Safe to use while the
  // writer keeps adding; it may or may not see entries added after creation,
  // which is why range scans also filter by sequence number.
  // REQUIRES: the memtable outlives the iterator.
  std::unique_ptr<InternalIterator> NewInternalIterator() const;

 private:
  Table table_;
  std::atomic<size_t> memory_usage_{0};
};

}  // namespace stratakv
