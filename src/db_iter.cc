#include "db_iter.h"

#include <string>

namespace stratakv {
namespace {

class DBIter final : public Iterator {
 public:
  DBIter(std::unique_ptr<InternalIterator> internal, SequenceNumber snapshot)
      : iter_(std::move(internal)), snapshot_(snapshot) {}

  bool Valid() const override { return valid_; }

  void SeekToFirst() override {
    iter_->SeekToFirst();
    FindNextUserEntry(/*skip=*/nullptr);
  }

  void Seek(std::string_view target) override {
    // (target, snapshot) sorts before every visible version of target and
    // after every version too new to see.
    iter_->Seek(MakeInternalKey(target, snapshot_, ValueType::kValue));
    FindNextUserEntry(nullptr);
  }

  void Next() override {
    // Skip the remaining (older) versions of the current key.
    std::string skip(key_);
    iter_->Next();
    FindNextUserEntry(&skip);
  }

  std::string_view key() const override { return key_; }
  std::string_view value() const override { return iter_->value(); }
  Status status() const override { return status_.ok() ? iter_->status() : status_; }

 private:
  // Moves to the newest visible version of the next user key that is not
  // `skip` and not deleted.
  void FindNextUserEntry(const std::string* skip) {
    std::string deleted;  // user key whose newest visible version is a deletion
    bool have_deleted = false;
    valid_ = false;
    for (; iter_->Valid(); iter_->Next()) {
      ParsedInternalKey p;
      if (!ParseInternalKey(iter_->key(), &p)) {
        status_ = Status::Corruption("bad internal key during iteration");
        return;
      }
      if (p.seq > snapshot_) continue;                               // too new
      if (skip != nullptr && p.user_key == *skip) continue;          // older version
      if (have_deleted && p.user_key == deleted) continue;           // hidden by deletion
      if (p.type == ValueType::kDeletion) {
        deleted.assign(p.user_key);
        have_deleted = true;
        continue;
      }
      key_ = p.user_key;  // view into iter_'s current key
      valid_ = true;
      return;
    }
  }

  std::unique_ptr<InternalIterator> iter_;
  const SequenceNumber snapshot_;
  bool valid_ = false;
  std::string_view key_;
  Status status_;
};

}  // namespace

std::unique_ptr<Iterator> NewDBIterator(std::unique_ptr<InternalIterator> internal,
                                        SequenceNumber snapshot) {
  return std::make_unique<DBIter>(std::move(internal), snapshot);
}

}  // namespace stratakv
