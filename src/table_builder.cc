#include "table_builder.h"

#include <cassert>

#include "internal_key.h"

namespace stratakv {

TableBuilder::TableBuilder(const TableOptions& options, WritableFile* file)
    : options_(options), file_(file), filter_(options.bloom_bits_per_key) {}

void TableBuilder::Add(std::string_view internal_key, std::string_view value) {
  assert(!finished_);
  assert(num_entries_ == 0 || CompareInternalKeys(last_key_, internal_key) < 0);
  if (!status_.ok()) return;

  PutLengthPrefixed(&data_block_, internal_key);
  PutLengthPrefixed(&data_block_, value);
  last_key_.assign(internal_key.data(), internal_key.size());
  if (options_.bloom_bits_per_key > 0) filter_.AddKey(ExtractUserKey(internal_key));
  ++num_entries_;

  if (data_block_.size() >= options_.block_size) FlushDataBlock();
}

void TableBuilder::FlushDataBlock() {
  if (data_block_.empty() || !status_.ok()) return;
  BlockHandle handle;
  status_ = WriteBlock(&data_block_, &handle);
  if (!status_.ok()) return;
  // Index entry: the block's last key, so a binary search over the index
  // finds the first block that could contain a target key.
  PutLengthPrefixed(&index_block_, last_key_);
  PutFixed64(&index_block_, handle.offset);
  PutFixed64(&index_block_, handle.size);
  data_block_.clear();
}

Status TableBuilder::WriteBlock(std::string* block, BlockHandle* handle) {
  handle->offset = file_->size();
  handle->size = block->size();
  AppendBlockTrailer(block);
  return file_->Append(*block);
}

Status TableBuilder::Finish() {
  assert(!finished_);
  finished_ = true;
  FlushDataBlock();
  if (!status_.ok()) return status_;

  Footer footer;
  footer.num_entries = num_entries_;

  std::string filter = options_.bloom_bits_per_key > 0 ? filter_.Finish() : std::string();
  if (!filter.empty()) {
    status_ = WriteBlock(&filter, &footer.filter);
    if (!status_.ok()) return status_;
  }

  status_ = WriteBlock(&index_block_, &footer.index);
  if (!status_.ok()) return status_;

  std::string footer_bytes;
  footer.EncodeTo(&footer_bytes);
  status_ = file_->Append(footer_bytes);
  return status_;
}

}  // namespace stratakv
