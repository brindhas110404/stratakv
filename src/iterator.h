// Internal iterators: walk over internal keys (user key + sequence + type)
// in sorted order.
//
// Each layer of the LSM tree can produce one:
//   * the memtable              (MemTable::NewInternalIterator)
//   * one table file            (NewTableIterator)
//   * a whole level >= 1        (NewLevelIterator: its files one after another)
// and a MergingIterator combines any number of them into one sorted stream.
//
// Two things are built on top of this:
//   * range scans (DB::NewIterator), which hide old versions and deletions
//   * compaction, which merges files and writes the result to the next level
#pragma once

#include <memory>
#include <string_view>
#include <vector>

#include "stratakv/status.h"

namespace stratakv {

class InternalIterator {
 public:
  virtual ~InternalIterator() = default;

  virtual bool Valid() const = 0;
  virtual void SeekToFirst() = 0;
  // Positions at the first entry whose internal key >= target.
  virtual void Seek(std::string_view target_internal_key) = 0;
  virtual void Next() = 0;

  // REQUIRES: Valid(). The views stay valid until the iterator moves.
  virtual std::string_view key() const = 0;  // internal key
  virtual std::string_view value() const = 0;

  // Not OK if an error (for example a corrupt block) stopped the iteration.
  virtual Status status() const = 0;
};

// Merges sorted children into one sorted stream. Children must not contain
// equal internal keys (true here: every write has a unique sequence number).
std::unique_ptr<InternalIterator> NewMergingIterator(
    std::vector<std::unique_ptr<InternalIterator>> children);

std::unique_ptr<InternalIterator> NewEmptyIterator(Status status = Status::OK());

}  // namespace stratakv
