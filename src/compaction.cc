#include "compaction.h"

#include <algorithm>

#include "table_builder.h"

namespace stratakv {
namespace {

// Smallest and largest user key over a set of files.
void KeyRange(const TableList& files, std::string* smallest, std::string* largest) {
  bool first = true;
  for (const auto& t : files) {
    if (first || t->smallest_user_key() < *smallest) smallest->assign(t->smallest_user_key());
    if (first || t->largest_user_key() > *largest) largest->assign(t->largest_user_key());
    first = false;
  }
}

// True if no level deeper than output_level could hold user_key. Only then
// is it safe to drop a tombstone for that key: nothing older remains below
// for it to hide. (Deeper levels cannot change during this compaction:
// flushes only add level-0 files, and only one compaction runs at a time.)
bool IsBottomForKey(const Version& v, int output_level, std::string_view user_key) {
  for (int level = output_level + 1; level < kNumLevels; ++level) {
    for (const auto& t : v.files[level]) {
      if (t->MayContainUserKey(user_key)) return false;
    }
  }
  return true;
}

// Writes one output file; finished files are opened and added to outputs.
class OutputWriter {
 public:
  OutputWriter(const Options& options, const std::string& dir,
               const std::function<uint64_t()>& new_file_number, CompactionResult* result)
      : options_(options), dir_(dir), new_file_number_(new_file_number), result_(result) {}

  ~OutputWriter() {
    if (builder_) Abandon();
  }

  Status Add(std::string_view ikey, std::string_view value) {
    if (!builder_) {
      Status s = Start();
      if (!s.ok()) return s;
    }
    builder_->Add(ikey, value);
    return Status::OK();
  }

  bool Full() const {
    return builder_ && builder_->EstimatedSize() >= options_.target_file_size;
  }

  Status Finish() {
    if (!builder_) return Status::OK();
    Status s = builder_->Finish();
    if (s.ok()) s = file_.Sync();
    Status c = file_.Close();
    if (s.ok()) s = c;
    builder_.reset();
    std::shared_ptr<const Table> table;
    if (s.ok()) s = Table::Open(path_, number_, &table);
    if (!s.ok()) {
      RemoveFile(path_);
      return s;
    }
    result_->bytes_written += table->file_size();
    result_->outputs.push_back(std::move(table));
    return Status::OK();
  }

  // Deletes the file being written (used when the compaction fails).
  void Abandon() {
    builder_.reset();
    file_.Close();
    RemoveFile(path_);
  }

 private:
  Status Start() {
    number_ = new_file_number_();
    path_ = dir_ + "/" + TableFileName(number_);
    Status s = file_.Create(path_);
    if (!s.ok()) return s;
    TableOptions topts;
    topts.block_size = options_.block_size;
    topts.bloom_bits_per_key = options_.bloom_bits_per_key;
    builder_ = std::make_unique<TableBuilder>(topts, &file_);
    return Status::OK();
  }

  const Options& options_;
  const std::string& dir_;
  const std::function<uint64_t()>& new_file_number_;
  CompactionResult* result_;
  WritableFile file_;
  std::unique_ptr<TableBuilder> builder_;
  uint64_t number_ = 0;
  std::string path_;
};

}  // namespace

uint64_t Compaction::InputBytes() const {
  uint64_t total = 0;
  for (const auto& list : inputs) {
    for (const auto& t : list) total += t->file_size();
  }
  return total;
}

bool PickCompaction(std::shared_ptr<const Version> v, const Options& options,
                    std::vector<std::string>* compact_pointer, Compaction* c) {
  double score;
  int level = BestLevelToCompact(*v, options, &score);
  if (score < 1.0) return false;

  *c = Compaction{};
  c->level = level;
  c->base = v;

  if (level == 0) {
    c->inputs[0] = v->files[0];  // all of them, see the header
  } else {
    // The first file that starts after where the last compaction of this
    // level ended; wrap around to the first file.
    const TableList& files = v->files[level];
    const std::string& ptr = (*compact_pointer)[level];
    auto it = std::find_if(files.begin(), files.end(), [&](const std::shared_ptr<const Table>& t) {
      return ptr.empty() || t->largest_user_key() > std::string_view(ptr);
    });
    if (it == files.end()) it = files.begin();
    c->inputs[0].push_back(*it);
  }

  // Every file in the next level that overlaps the inputs' combined range.
  // Using the combined range (not each file's) matters for level 0: two
  // inputs [a..c] and [x..z] must also pull in a level-1 file [m..n] in the
  // gap, or the merged output [a..z] would overlap it.
  std::string smallest, largest;
  KeyRange(c->inputs[0], &smallest, &largest);
  c->inputs[1] = v->Overlapping(level + 1, smallest, largest);

  if (level > 0) (*compact_pointer)[level] = largest;
  return true;
}

Status RunCompaction(const Compaction& c, const Options& options, const std::string& dir,
                     const std::function<uint64_t()>& new_file_number, const ReadContext& ctx,
                     const std::atomic<bool>* stop, CompactionResult* result) {
  *result = CompactionResult{};

  // One merged, sorted stream over all inputs: each level-0 file on its own
  // (they overlap), the level >= 1 inputs as one concatenated run.
  std::vector<std::unique_ptr<InternalIterator>> children;
  for (int which = 0; which < 2; ++which) {
    const TableList& list = c.inputs[which];
    if (list.empty()) continue;
    int level = c.level + which;
    if (level == 0) {
      for (const auto& t : list) children.push_back(NewTableIterator(t, ctx));
    } else {
      children.push_back(NewLevelIterator(list, ctx));
    }
    for (const auto& t : list) result->bytes_read += t->file_size();
  }
  auto input = NewMergingIterator(std::move(children));

  OutputWriter out(options, dir, new_file_number, result);
  std::string current_user_key;
  bool has_current = false;
  Status s;

  for (input->SeekToFirst(); input->Valid(); input->Next()) {
    if ((result->entries_in & 1023) == 0 && stop != nullptr && stop->load()) {
      return Status::IOError("compaction stopped: database is closing");
    }
    ++result->entries_in;

    ParsedInternalKey p;
    if (!ParseInternalKey(input->key(), &p)) return Status::Corruption("bad key during compaction");

    // Entries for one user key arrive newest first. Keep the first; every
    // later one is an older version that no new read can see. (An open
    // iterator is not affected: it pinned the OLD input files when it was
    // created and keeps reading those until it is destroyed.)
    if (has_current && p.user_key == current_user_key) {
      ++result->entries_dropped;
      continue;
    }
    current_user_key.assign(p.user_key);
    has_current = true;

    if (p.type == ValueType::kDeletion && IsBottomForKey(*c.base, c.output_level(), p.user_key)) {
      ++result->entries_dropped;  // nothing deeper left to hide
      continue;
    }

    // Start a new output file at a key boundary once this one is big enough.
    if (out.Full()) {
      s = out.Finish();
      if (!s.ok()) return s;
    }
    s = out.Add(input->key(), input->value());
    if (!s.ok()) return s;
  }
  if (!input->status().ok()) return input->status();
  s = out.Finish();
  if (!s.ok()) return s;
  return SyncDir(dir);  // make the new files' directory entries durable
}

}  // namespace stratakv
