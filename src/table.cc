#include "table.h"

#include <algorithm>

#include "bloom.h"
#include "internal_key.h"

namespace stratakv {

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
  s = t->ReadBlock(t->footer_.index, &index);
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

  if (t->footer_.filter.size > 0) {
    s = t->ReadBlock(t->footer_.filter, &t->filter_);
    if (!s.ok()) return s;
  }

  *table = std::move(t);
  return Status::OK();
}

Status Table::ReadBlock(const BlockHandle& handle, std::string* contents) const {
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

Status Table::Get(std::string_view user_key, LookupResult* result, std::string* value,
                  TableReadStats* stats) const {
  *result = LookupResult::kNotPresent;

  // 1) Bloom filter: skip this file entirely if the key is definitely absent.
  if (!filter_.empty()) {
    stats->bloom_checks.fetch_add(1, std::memory_order_relaxed);
    if (!BloomMayContain(filter_, user_key)) {
      stats->bloom_negatives.fetch_add(1, std::memory_order_relaxed);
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

  // 3) Read that one block and scan it for the first entry >= target.
  std::string block;
  stats->block_reads.fetch_add(1, std::memory_order_relaxed);
  Status s = ReadBlock(it->handle, &block);
  if (!s.ok()) return s;

  std::string_view in(block);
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

}  // namespace stratakv
