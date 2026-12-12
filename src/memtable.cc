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

namespace {

class MemTableIterator final : public InternalIterator {
 public:
  explicit MemTableIterator(const MemTable::Table* table) : it_(table) {}

  bool Valid() const override { return it_.Valid(); }
  void SeekToFirst() override {
    it_.SeekToFirst();
    Update();
  }
  void Seek(std::string_view target) override {
    ParsedInternalKey p;
    if (!ParseInternalKey(target, &p)) {
      it_.SeekToFirst();
    } else {
      MemEntry t;
      t.user_key.assign(p.user_key.data(), p.user_key.size());
      t.seq = p.seq;
      it_.Seek(t);
    }
    Update();
  }
  void Next() override {
    it_.Next();
    Update();
  }
  std::string_view key() const override { return ikey_; }
  std::string_view value() const override { return it_.key().value; }
  Status status() const override { return Status::OK(); }

 private:
  // The skip list stores user key and sequence separately; build the
  // encoded internal key for the current entry.
  void Update() {
    if (!it_.Valid()) return;
    const MemEntry& e = it_.key();
    ikey_.clear();
    AppendInternalKey(&ikey_, e.user_key, e.seq, e.type);
  }

  MemTable::Table::Iterator it_;
  std::string ikey_;
};

}  // namespace

std::unique_ptr<InternalIterator> MemTable::NewInternalIterator() const {
  return std::make_unique<MemTableIterator>(&table_);
}

}  // namespace stratakv
