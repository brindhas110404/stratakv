// TableBuilder: writes sorted entries into an SSTable file.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "bloom.h"
#include "file_util.h"
#include "table_format.h"

namespace stratakv {

struct TableOptions {
  size_t block_size = 4096;     // target size of a data block
  int bloom_bits_per_key = 10;  // 0 = no Bloom filter
};

class TableBuilder {
 public:
  // Does not take ownership of file; the caller syncs and closes it.
  TableBuilder(const TableOptions& options, WritableFile* file);

  // REQUIRES: internal keys are added in strictly increasing internal-key
  // order (see internal_key.h).
  void Add(std::string_view internal_key, std::string_view value);

  // Writes the remaining data block, the filter, the index and the footer.
  Status Finish();

  uint64_t NumEntries() const { return num_entries_; }

  // Bytes written so far plus the block being built: used by compaction to
  // decide when to start a new output file.
  uint64_t EstimatedSize() const { return file_->size() + data_block_.size(); }

 private:
  void FlushDataBlock();
  Status WriteBlock(std::string* block, BlockHandle* handle);

  TableOptions options_;
  WritableFile* file_;
  Status status_;

  std::string data_block_;       // entries of the block being built
  std::string last_key_;         // last internal key added
  std::string index_block_;      // entries for blocks already written
  BloomFilterBuilder filter_;
  uint64_t num_entries_ = 0;
  bool finished_ = false;
};

}  // namespace stratakv
