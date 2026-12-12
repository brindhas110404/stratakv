#include "table.h"

#include <algorithm>

#include "bloom.h"

namespace stratakv {
namespace {

struct BlockEntry {
  std::string_view key;  // internal key
  std::string_view value;
};

// Splits a data block into its entries (views into the block's bytes).
bool ParseBlock(std::string_view in, std::vector<BlockEntry>* out) {
  out->clear();
  while (!in.empty()) {
    BlockEntry e;
    if (!GetLengthPrefixed(&in, &e.key) || !GetLengthPrefixed(&in, &e.value) || e.key.size() < 8) {
      return false;
    }
    out->push_back(e);
  }
  return true;
}

}  // namespace

Status Table::Open(const std::string& path, uint64_t file_number,
                   std::shared_ptr<const Table>* table) {
  std::shared_ptr<Table> t(new Table());
  t->file_number_ = file_number;
  Status s = t->file_.Open(path);
  if (!s.ok()) return s;
  if (t->file_.size() < kFooterSize) return Status::Corruption("table too short: " + path);

  std::string footer_bytes;
  s = t->file_.Read(t->file_.size() - kFooterSize, kFooterSize, &footer_bytes);
  if (!s.ok()) return s;
  if (!t->footer_.DecodeFrom(footer_bytes)) return Status::Corruption("bad table footer: " + path);

  // Index: decode it fully into memory.
  std::string index;
  s = t->ReadBlockUncached(t->footer_.index, &index);
  if (!s.ok()) return s;
  std::string_view in(index);
  while (!in.empty()) {
    std::string_view key;
    if (!GetLengthPrefixed(&in, &key) || in.size() < 16 || key.size() < 8) {
      return Status::Corruption("bad index in " + path);
    }
    IndexEntry e;
    e.last_key.assign(key.data(), key.size());
    e.handle.offset = DecodeFixed64(in.data());
    e.handle.size = DecodeFixed64(in.data() + 8);
    in.remove_prefix(16);
    t->index_.push_back(std::move(e));
  }
  if (t->index_.empty()) return Status::Corruption("table has no data blocks: " + path);

  if (t->footer_.filter.size > 0) {
    s = t->ReadBlockUncached(t->footer_.filter, &t->filter_);
    if (!s.ok()) return s;
  }

  // Key range: the largest key is the last block's last key (in the index);
  // the smallest is the first entry of the first block.
  t->largest_ = t->index_.back().last_key;
  std::string first_block;
  s = t->ReadBlockUncached(t->index_.front().handle, &first_block);
  if (!s.ok()) return s;
  std::string_view fb(first_block), first_key;
  if (!GetLengthPrefixed(&fb, &first_key) || first_key.size() < 8) {
    return Status::Corruption("bad first block in " + path);
  }
  t->smallest_.assign(first_key.data(), first_key.size());

  *table = std::move(t);
  return Status::OK();
}

Status Table::ReadBlockUncached(const BlockHandle& handle, std::string* contents) const {
  std::string raw;
  Status s = file_.Read(handle.offset, handle.size + kBlockTrailerSize, &raw);
  if (!s.ok()) return s;
  std::string_view body;
  if (!CheckBlockTrailer(raw, &body)) {
    return Status::Corruption("block checksum mismatch in " + file_.path());
  }
  raw.resize(body.size());  // drop the trailer, keep the contents
  *contents = std::move(raw);
  return Status::OK();
}

Status Table::ReadBlock(const BlockHandle& handle, const ReadContext& ctx,
                        BlockCache::Block* block) const {
  if (ctx.cache != nullptr) {
    *block = ctx.cache->Lookup(file_number_, handle.offset);
    if (*block != nullptr) return Status::OK();
  }
  if (ctx.stats != nullptr) ctx.stats->block_reads.fetch_add(1, std::memory_order_relaxed);
  auto contents = std::make_shared<std::string>();
  Status s = ReadBlockUncached(handle, contents.get());
  if (!s.ok()) return s;
  *block = std::move(contents);
  if (ctx.cache != nullptr && ctx.fill_cache) ctx.cache->Insert(file_number_, handle.offset, *block);
  return Status::OK();
}

Status Table::Get(std::string_view user_key, LookupResult* result, std::string* value,
                  const ReadContext& ctx) const {
  *result = LookupResult::kNotPresent;

  // 1) Bloom filter: skip this file entirely if the key is definitely absent.
  if (!filter_.empty()) {
    if (ctx.stats != nullptr) ctx.stats->bloom_checks.fetch_add(1, std::memory_order_relaxed);
    if (!BloomMayContain(filter_, user_key)) {
      if (ctx.stats != nullptr) {
        ctx.stats->bloom_negatives.fetch_add(1, std::memory_order_relaxed);
      }
      return Status::OK();
    }
  }

  // 2) Index: first block whose last key >= (user_key, newest possible).
  const std::string target = MakeInternalKey(user_key, kMaxSequenceNumber, ValueType::kValue);
  auto it = std::lower_bound(index_.begin(), index_.end(), target,
                             [](const IndexEntry& e, const std::string& t) {
                               return CompareInternalKeys(e.last_key, t) < 0;
                             });
  if (it == index_.end()) return Status::OK();

  // 3) Read that one block (from the cache if possible) and scan it.
  BlockCache::Block block;
  Status s = ReadBlock(it->handle, ctx, &block);
  if (!s.ok()) return s;

  std::string_view in(*block);
  while (!in.empty()) {
    std::string_view ikey, v;
    if (!GetLengthPrefixed(&in, &ikey) || !GetLengthPrefixed(&in, &v) || ikey.size() < 8) {
      return Status::Corruption("bad entry in " + file_.path());
    }
    if (CompareInternalKeys(ikey, target) < 0) continue;

    ParsedInternalKey parsed;
    if (!ParseInternalKey(ikey, &parsed)) return Status::Corruption("bad key in " + file_.path());
    if (parsed.user_key != user_key) return Status::OK();  // passed it: not here
    if (parsed.type == ValueType::kDeletion) {
      *result = LookupResult::kDeleted;
    } else {
      value->assign(v.data(), v.size());
      *result = LookupResult::kFound;
    }
    return Status::OK();
  }
  return Status::OK();
}

// ---------------- TableIterator ----------------

class TableIterator final : public InternalIterator {
 public:
  TableIterator(std::shared_ptr<const Table> table, const ReadContext& ctx)
      : table_(std::move(table)), ctx_(ctx) {}

  bool Valid() const override { return block_index_ < table_->index_.size() && pos_ < entries_.size(); }

  void SeekToFirst() override {
    LoadBlock(0);
    pos_ = 0;
    SkipEmptyBlocks();
  }

  void Seek(std::string_view target) override {
    const auto& index = table_->index_;
    auto it = std::lower_bound(index.begin(), index.end(), target,
                               [](const Table::IndexEntry& e, std::string_view t) {
                                 return CompareInternalKeys(e.last_key, t) < 0;
                               });
    LoadBlock(static_cast<size_t>(it - index.begin()));
    // Binary search inside the block for the first entry >= target.
    auto e = std::lower_bound(entries_.begin(), entries_.end(), target,
                              [](const BlockEntry& be, std::string_view t) {
                                return CompareInternalKeys(be.key, t) < 0;
                              });
    pos_ = static_cast<size_t>(e - entries_.begin());
    SkipEmptyBlocks();
  }

  void Next() override {
    ++pos_;
    SkipEmptyBlocks();
  }

  std::string_view key() const override { return entries_[pos_].key; }
  std::string_view value() const override { return entries_[pos_].value; }
  Status status() const override { return status_; }

 private:
  void LoadBlock(size_t i) {
    block_index_ = i;
    entries_.clear();
    pos_ = 0;
    block_.reset();
    if (i >= table_->index_.size() || !status_.ok()) return;
    Status s = table_->ReadBlock(table_->index_[i].handle, ctx_, &block_);
    if (s.ok() && !ParseBlock(*block_, &entries_)) s = Status::Corruption("bad block entry");
    if (!s.ok()) {
      status_ = s;
      block_index_ = table_->index_.size();  // stop
      entries_.clear();
    }
  }

  // Moves to the next block while the current one is used up.
  void SkipEmptyBlocks() {
    while (block_index_ < table_->index_.size() && pos_ >= entries_.size()) {
      LoadBlock(block_index_ + 1);
    }
  }

  std::shared_ptr<const Table> table_;
  ReadContext ctx_;
  size_t block_index_ = 0;
  BlockCache::Block block_;  // keeps the bytes behind entries_ alive
  std::vector<BlockEntry> entries_;
  size_t pos_ = 0;
  Status status_;
};

std::unique_ptr<InternalIterator> NewTableIterator(std::shared_ptr<const Table> table,
                                                   const ReadContext& ctx) {
  return std::make_unique<TableIterator>(std::move(table), ctx);
}

}  // namespace stratakv
