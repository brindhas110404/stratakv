#include "memtable.h"

namespace stratakv {

void MemTable::Add(SequenceNumber seq, ValueType type, std::string_view key,
                   std::string_view value) {
  MemEntry entry;
  entry.user_key.assign(key.data(), key.size());
  entry.seq = seq;
  entry.type = type;
  if (type == ValueType::kValue) entry.value.assign(value.data(), value.size());

  // Key and value bytes plus a rough per-node overhead (links, strings).
  const size_t bytes = key.size() + entry.value.size() + 64;
  table_.Insert(entry);
  memory_usage_.fetch_add(bytes, std::memory_order_relaxed);
}

MemTable::LookupResult MemTable::Get(std::string_view key, std::string* value) const {
  MemEntry target;
  target.user_key.assign(key.data(), key.size());
  target.seq = kMaxSequenceNumber;  // sorts before every real version of key

  Table::Iterator it(&table_);
  it.Seek(target);
  if (!it.Valid() || it.key().user_key != key) return LookupResult::kNotPresent;

  const MemEntry& newest = it.key();
  if (newest.type == ValueType::kDeletion) return LookupResult::kDeleted;
  value->assign(newest.value);
  return LookupResult::kFound;
}

}  // namespace stratakv
