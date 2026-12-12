#include "version.h"

#include <algorithm>
#include <cmath>

namespace stratakv {

uint64_t Version::LevelBytes(int level) const {
  uint64_t total = 0;
  for (const auto& t : files[level]) total += t->file_size();
  return total;
}

size_t Version::NumFiles() const {
  size_t n = 0;
  for (const auto& l : files) n += l.size();
  return n;
}

Status Version::GetFromTables(std::string_view user_key, Table::LookupResult* result,
                              std::string* value, const ReadContext& ctx) const {
  *result = Table::LookupResult::kNotPresent;

  // Level 0: every file whose range covers the key, newest first.
  for (const auto& t : files[0]) {
    if (!t->MayContainUserKey(user_key)) continue;
    Status s = t->Get(user_key, result, value, ctx);
    if (!s.ok() || *result != Table::LookupResult::kNotPresent) return s;
  }

  // Deeper levels: files are sorted and disjoint, so binary-search for the
  // single file whose largest key >= user_key, then check its smallest key.
  for (int level = 1; level < kNumLevels; ++level) {
    const TableList& list = files[level];
    auto it = std::lower_bound(list.begin(), list.end(), user_key,
                               [](const std::shared_ptr<const Table>& t, std::string_view k) {
                                 return t->largest_user_key() < k;
                               });
    if (it == list.end() || !(*it)->MayContainUserKey(user_key)) continue;
    Status s = (*it)->Get(user_key, result, value, ctx);
    if (!s.ok() || *result != Table::LookupResult::kNotPresent) return s;
  }
  return Status::OK();
}

TableList Version::Overlapping(int level, std::string_view smallest,
                               std::string_view largest) const {
  TableList out;
  for (const auto& t : files[level]) {
    if (t->largest_user_key() < smallest || t->smallest_user_key() > largest) continue;
    out.push_back(t);
  }
  return out;
}

void Version::SaveTo(ManifestState* state) const {
  for (int level = 0; level < kNumLevels; ++level) {
    state->levels[level].clear();
    for (const auto& t : files[level]) state->levels[level].push_back(t->file_number());
  }
}

// ---------------- LevelIterator ----------------

namespace {

class LevelIterator final : public InternalIterator {
 public:
  LevelIterator(TableList files, const ReadContext& ctx) : files_(std::move(files)), ctx_(ctx) {}

  bool Valid() const override { return file_iter_ != nullptr && file_iter_->Valid(); }

  void SeekToFirst() override {
    OpenFile(0);
    if (file_iter_) file_iter_->SeekToFirst();
    SkipEmptyFiles();
  }

  void Seek(std::string_view target) override {
    // First file whose largest key >= target.
    auto it = std::lower_bound(files_.begin(), files_.end(), target,
                               [](const std::shared_ptr<const Table>& t, std::string_view k) {
                                 return CompareInternalKeys(t->largest(), k) < 0;
                               });
    OpenFile(static_cast<size_t>(it - files_.begin()));
    if (file_iter_) file_iter_->Seek(target);
    SkipEmptyFiles();
  }

  void Next() override {
    file_iter_->Next();
    SkipEmptyFiles();
  }

  std::string_view key() const override { return file_iter_->key(); }
  std::string_view value() const override { return file_iter_->value(); }
  Status status() const override {
    if (!status_.ok()) return status_;
    return file_iter_ ? file_iter_->status() : Status::OK();
  }

 private:
  void OpenFile(size_t i) {
    if (file_iter_ && !file_iter_->status().ok()) status_ = file_iter_->status();
    index_ = i;
    file_iter_.reset();
    if (i < files_.size() && status_.ok()) file_iter_ = NewTableIterator(files_[i], ctx_);
  }

  void SkipEmptyFiles() {
    while (file_iter_ != nullptr && !file_iter_->Valid()) {
      if (!file_iter_->status().ok()) {
        status_ = file_iter_->status();
        file_iter_.reset();
        return;
      }
      OpenFile(index_ + 1);
      if (file_iter_) file_iter_->SeekToFirst();
    }
  }

  TableList files_;
  ReadContext ctx_;
  size_t index_ = 0;
  std::unique_ptr<InternalIterator> file_iter_;
  Status status_;
};

// Keeps the Version (memtable and files) alive while its iterator is used.
class VersionIterator final : public InternalIterator {
 public:
  VersionIterator(std::shared_ptr<const Version> v, std::unique_ptr<InternalIterator> inner)
      : version_(std::move(v)), inner_(std::move(inner)) {}
  bool Valid() const override { return inner_->Valid(); }
  void SeekToFirst() override { inner_->SeekToFirst(); }
  void Seek(std::string_view t) override { inner_->Seek(t); }
  void Next() override { inner_->Next(); }
  std::string_view key() const override { return inner_->key(); }
  std::string_view value() const override { return inner_->value(); }
  Status status() const override { return inner_->status(); }

 private:
  std::shared_ptr<const Version> version_;
  std::unique_ptr<InternalIterator> inner_;
};

}  // namespace

std::unique_ptr<InternalIterator> NewLevelIterator(TableList files, const ReadContext& ctx) {
  return std::make_unique<LevelIterator>(std::move(files), ctx);
}

std::unique_ptr<InternalIterator> NewVersionIterator(std::shared_ptr<const Version> v,
                                                     const ReadContext& ctx) {
  std::vector<std::unique_ptr<InternalIterator>> children;
  children.push_back(v->mem->NewInternalIterator());
  for (const auto& t : v->files[0]) children.push_back(NewTableIterator(t, ctx));
  for (int level = 1; level < kNumLevels; ++level) {
    if (!v->files[level].empty()) children.push_back(NewLevelIterator(v->files[level], ctx));
  }
  auto merged = NewMergingIterator(std::move(children));
  return std::make_unique<VersionIterator>(std::move(v), std::move(merged));
}

// ---------------- scoring ----------------

uint64_t MaxBytesForLevel(const Options& options, int level) {
  double bytes = static_cast<double>(options.max_bytes_for_level_base);
  for (int l = 1; l < level; ++l) bytes *= options.level_size_multiplier;
  return static_cast<uint64_t>(bytes);
}

double LevelScore(const Version& v, const Options& options, int level) {
  if (level == 0) {
    return static_cast<double>(v.files[0].size()) /
           static_cast<double>(std::max(1, options.l0_compaction_trigger));
  }
  if (level == kNumLevels - 1) return 0;  // the last level has nowhere to go
  return static_cast<double>(v.LevelBytes(level)) /
         static_cast<double>(MaxBytesForLevel(options, level));
}

int BestLevelToCompact(const Version& v, const Options& options, double* score) {
  int best = 0;
  *score = -1;
  for (int level = 0; level < kNumLevels - 1; ++level) {
    double s = LevelScore(v, options, level);
    if (s > *score) {
      *score = s;
      best = level;
    }
  }
  return best;
}

}  // namespace stratakv
