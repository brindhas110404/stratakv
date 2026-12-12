#include "stratakv/db.h"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include "block_cache.h"
#include "coding.h"
#include "compaction.h"
#include "db_iter.h"
#include "file_util.h"
#include "internal_key.h"
#include "manifest.h"
#include "memtable.h"
#include "table.h"
#include "table_builder.h"
#include "version.h"
#include "wal.h"

namespace stratakv {
namespace {

// WAL payload for one write:
//   seq (8) | type (1) | key (4-byte length + bytes) | value (4-byte length + bytes)
std::string EncodeWrite(SequenceNumber seq, ValueType type, std::string_view key,
                        std::string_view value) {
  std::string out;
  out.reserve(8 + 1 + 4 + key.size() + 4 + value.size());
  PutFixed64(&out, seq);
  out.push_back(static_cast<char>(type));
  PutLengthPrefixed(&out, key);
  PutLengthPrefixed(&out, value);
  return out;
}

bool DecodeWrite(std::string_view in, SequenceNumber* seq, ValueType* type,
                 std::string_view* key, std::string_view* value) {
  if (in.size() < 9) return false;
  *seq = DecodeFixed64(in.data());
  auto raw_type = static_cast<uint8_t>(in[8]);
  if (raw_type > static_cast<uint8_t>(ValueType::kValue)) return false;
  *type = static_cast<ValueType>(raw_type);
  in.remove_prefix(9);
  if (!GetLengthPrefixed(&in, key)) return false;
  if (!GetLengthPrefixed(&in, value)) return false;
  return in.empty();
}

void SortLevel(TableList* files) {
  std::sort(files->begin(), files->end(),
            [](const std::shared_ptr<const Table>& a, const std::shared_ptr<const Table>& b) {
              return a->smallest_user_key() < b->smallest_user_key();
            });
}

// Threads and locks
// -----------------
//  * The caller's thread does writes and flushes (one at a time: write_mu_).
//  * One background thread does compactions.
//  * mu_ protects the shared bookkeeping: the MANIFEST state, the background
//    error, compaction status. Flush and compaction both take it to install
//    their result. It is never held during slow work (merging, writing
//    files), only while deciding and installing.
//  * version_mu_ protects only the current_ pointer, held for a pointer copy,
//    so readers never wait behind a MANIFEST fsync.
//  Lock order: write_mu_ -> mu_ -> version_mu_.
class DBImpl final : public DB {
 public:
  DBImpl(const Options& options, std::string dir)
      : options_(options),
        dir_(std::move(dir)),
        cache_(options.block_cache_size > 0 ? std::make_unique<BlockCache>(options.block_cache_size)
                                            : nullptr) {}

  ~DBImpl() override {
    {
      std::lock_guard<std::mutex> guard(mu_);
      shutting_down_.store(true);
    }
    bg_cv_.notify_all();
    if (bg_thread_.joinable()) bg_thread_.join();
    if (wal_) wal_->Close();
    if (lock_fd_ >= 0) {
      ::flock(lock_fd_, LOCK_UN);
      ::close(lock_fd_);
    }
  }

  Status Init() {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::exists(dir_, ec)) {
      if (!options_.create_if_missing) return Status::InvalidArgument(dir_ + " does not exist");
      fs::create_directories(dir_, ec);
      if (ec) return Status::IOError("create " + dir_ + ": " + ec.message());
    }

    // Only one DB may use a directory at a time: two writers appending to
    // the same log would corrupt it.
    std::string lock_path = dir_ + "/" + kLockName;
    lock_fd_ = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (lock_fd_ < 0) return Status::IOError("open " + lock_path + ": " + std::strerror(errno));
    if (::flock(lock_fd_, LOCK_EX | LOCK_NB) != 0) {
      return Status::IOError("database " + dir_ + " is already open (LOCK held)");
    }

    {
      std::lock_guard<std::mutex> wguard(write_mu_);
      std::lock_guard<std::mutex> guard(mu_);
      Status s = Recover();
      if (!s.ok()) return s;
    }
    bg_thread_ = std::thread([this] { BackgroundLoop(); });
    bg_cv_.notify_all();  // the recovered state may already need compaction
    return Status::OK();
  }

  Status Put(const WriteOptions& options, std::string_view key,
             std::string_view value) override {
    return Write(options, ValueType::kValue, key, value);
  }

  Status Delete(const WriteOptions& options, std::string_view key) override {
    return Write(options, ValueType::kDeletion, key, {});
  }

  Status Get(std::string_view key, std::string* value) override {
    std::shared_ptr<const Version> v = CurrentVersion();

    // Newest data first: the memtable...
    switch (v->mem->Get(key, value)) {
      case MemTable::LookupResult::kFound: return Status::OK();
      case MemTable::LookupResult::kDeleted: return Status::NotFound();
      case MemTable::LookupResult::kNotPresent: break;
    }
    // ...then the files, level by level (see version.h).
    Table::LookupResult r;
    Status s = v->GetFromTables(key, &r, value, ReadCtx());
    if (!s.ok()) return s;
    if (r == Table::LookupResult::kFound) return Status::OK();
    return Status::NotFound();
  }

  std::unique_ptr<Iterator> NewIterator() override {
    // Read the snapshot sequence FIRST, then the version. A write publishes
    // its sequence only after it is in the memtable, and a flush only moves
    // memtable data into files, so every write up to `snapshot` is in this
    // version (in its memtable or its files). No lock needed, so a scan
    // never waits behind a stalled writer.
    const SequenceNumber snapshot = last_sequence_.load(std::memory_order_acquire);
    std::shared_ptr<const Version> v = CurrentVersion();
    return NewDBIterator(NewVersionIterator(std::move(v), ReadCtx()), snapshot);
  }

  Status Flush() override {
    std::lock_guard<std::mutex> guard(write_mu_);
    {
      std::lock_guard<std::mutex> g(mu_);
      if (!bg_error_.ok()) return bg_error_;
    }
    return FlushMemTable();
  }

  Status WaitForCompactions() override {
    std::unique_lock<std::mutex> lock(mu_);
    bg_cv_.wait(lock, [this] {
      if (!bg_error_.ok() || shutting_down_.load()) return true;
      if (compacting_) return false;
      double score;
      BestLevelToCompact(*current_, options_, &score);
      return score < 1.0;
    });
    return bg_error_;
  }

  DBStats GetStats() override {
    std::shared_ptr<const Version> v = CurrentVersion();
    DBStats st;
    for (int level = 0; level < kNumLevels; ++level) {
      st.files_per_level.push_back(v->files[level].size());
      st.bytes_per_level.push_back(v->LevelBytes(level));
      st.num_tables += v->files[level].size();
      st.table_bytes += v->LevelBytes(level);
    }
    st.memtable_bytes = v->mem->ApproximateMemoryUsage();
    st.flushes = flushes_.load(std::memory_order_relaxed);
    st.flush_bytes_written = flush_bytes_.load(std::memory_order_relaxed);
    {
      std::lock_guard<std::mutex> guard(mu_);
      st.compactions = compaction_stats_.compactions;
      st.compaction_bytes_read = compaction_stats_.bytes_read;
      st.compaction_bytes_written = compaction_stats_.bytes_written;
      st.compaction_entries_dropped = compaction_stats_.entries_dropped;
      st.write_stalls = compaction_stats_.write_stalls;
    }
    st.bloom_checks = table_stats_.bloom_checks.load(std::memory_order_relaxed);
    st.bloom_skips = table_stats_.bloom_negatives.load(std::memory_order_relaxed);
    st.block_reads = table_stats_.block_reads.load(std::memory_order_relaxed);
    if (cache_) {
      st.cache_hits = cache_->hits();
      st.cache_misses = cache_->misses();
    }
    return st;
  }

 private:
  ReadContext ReadCtx(bool fill_cache = true) {
    ReadContext ctx;
    ctx.stats = &table_stats_;
    ctx.cache = cache_.get();
    ctx.fill_cache = fill_cache;
    return ctx;
  }

  std::shared_ptr<const Version> CurrentVersion() {
    std::lock_guard<std::mutex> guard(version_mu_);
    return current_;
  }

  // REQUIRES: mu_ held.
  void InstallVersion(std::shared_ptr<const Version> v) {
    std::lock_guard<std::mutex> guard(version_mu_);
    current_ = std::move(v);
  }

  std::string Path(const std::string& name) const { return dir_ + "/" + name; }

  // REQUIRES: mu_ held. Returns a file number no other file uses.
  uint64_t NewFileNumber() { return state_.next_file_number++; }

  // REQUIRES: write_mu_ and mu_ held.
  Status Recover() {
    bool exists = false;
    Status s = ReadManifest(dir_, &state_, &exists);
    if (!s.ok()) return s;
    if (!exists) {
      // Brand-new database: start log 1 and record it before any data.
      state_ = ManifestState{};
      state_.log_number = NewFileNumber();
      s = WriteManifest(dir_, state_);
      if (!s.ok()) return s;
    }

    auto version = std::make_shared<Version>();
    version->mem = std::make_shared<MemTable>();
    for (int level = 0; level < kNumLevels; ++level) {
      for (uint64_t number : state_.levels[level]) {
        std::shared_ptr<const Table> table;
        s = Table::Open(Path(TableFileName(number)), number, &table);
        if (!s.ok()) return s;
        version->files[level].push_back(std::move(table));
      }
      if (level > 0) SortLevel(&version->files[level]);
    }

    // Replay the current log into the fresh memtable. Its writes are newer
    // than anything in the table files.
    last_sequence_ = state_.last_sequence;
    const std::string log_path = Path(LogFileName(state_.log_number));
    MemTable* mem = version->mem.get();
    WalReadResult result;
    s = ReadWal(
        log_path,
        [this, mem](std::string_view payload) {
          SequenceNumber seq;
          ValueType type;
          std::string_view key, value;
          if (!DecodeWrite(payload, &seq, &type, &key, &value)) {
            return Status::Corruption("bad WAL payload");
          }
          if (seq <= last_sequence_) return Status::Corruption("WAL sequence went backwards");
          mem->Add(seq, type, key, value);
          last_sequence_ = seq;
          return Status::OK();
        },
        &result);
    if (!s.ok()) return s;
    if (result.dropped_bytes > 0) {
      // A crash cut the last record short: remove it so new records follow
      // the last good one.
      s = TruncateFile(log_path, result.valid_bytes);
      if (!s.ok()) return s;
    }

    wal_ = std::make_unique<WalWriter>();
    s = wal_->Open(log_path);
    if (s.ok()) s = SyncDir(dir_);
    if (!s.ok()) return s;

    InstallVersion(std::move(version));
    RemoveObsoleteFiles();
    return Status::OK();
  }

  // Deletes table and log files the MANIFEST does not mention: leftovers of
  // a flush or compaction that crashed before its MANIFEST update.
  // REQUIRES: mu_ held, no compaction running (only called during Open).
  void RemoveObsoleteFiles() {
    std::vector<std::string> names;
    if (!ListDir(dir_, &names).ok()) return;
    std::set<uint64_t> live;
    for (const auto& level : state_.levels) live.insert(level.begin(), level.end());
    for (const std::string& name : names) {
      uint64_t number = 0;
      FileType type = ParseFileName(name, &number);
      bool obsolete = (type == FileType::kTable && live.count(number) == 0) ||
                      (type == FileType::kLog && number != state_.log_number);
      if (obsolete || name == std::string(kManifestName) + ".tmp") {
        RemoveFile(Path(name));  // best effort: a leftover file is harmless
      }
    }
  }

  // Writes the memtable to a new level-0 file and switches to a new log.
  //
  // Crash safety, step by step:
  //   1. Write the table file and fsync it.
  //   2. Create the new (empty) log file.
  //   3. Atomically replace the MANIFEST: it now lists the new table and the
  //      new log. THIS is the commit point.
  //   4. Switch writers to the new log, readers to the new version.
  //   5. Delete the old log.
  // A crash before step 3 leaves the old MANIFEST, which still points at the
  // old log: replaying it recovers everything, and the half-made table is
  // deleted as an orphan. A crash after step 3 finds the data in the table.
  //
  // REQUIRES: write_mu_ held (so the memtable cannot change underneath).
  Status FlushMemTable() {
    std::shared_ptr<const Version> cur = CurrentVersion();
    if (cur->mem->NumEntries() == 0) return Status::OK();

    uint64_t table_number, log_number;
    {
      std::lock_guard<std::mutex> guard(mu_);
      table_number = NewFileNumber();
      log_number = NewFileNumber();
    }

    // 1-2: the slow part, without mu_, so compaction can keep going.
    Status s = WriteTableFromMemTable(*cur->mem, Path(TableFileName(table_number)));
    std::shared_ptr<const Table> table;
    if (s.ok()) s = Table::Open(Path(TableFileName(table_number)), table_number, &table);
    auto new_wal = std::make_unique<WalWriter>();
    if (s.ok()) s = new_wal->Open(Path(LogFileName(log_number)));

    std::lock_guard<std::mutex> guard(mu_);
    if (!s.ok()) {
      bg_error_ = s;
      return s;  // leftovers are cleaned up on the next open
    }

    // 3. Commit. Build on the *current* version: a compaction may have
    // changed the deeper levels while the table was being written.
    std::shared_ptr<const Version> latest = CurrentVersion();
    auto v = std::make_shared<Version>();
    v->mem = std::make_shared<MemTable>();
    v->files = latest->files;
    const uint64_t table_size = table->file_size();
    v->files[0].insert(v->files[0].begin(), table);

    ManifestState next = state_;
    v->SaveTo(&next);
    next.last_sequence = last_sequence_;
    next.log_number = log_number;
    s = WriteManifest(dir_, next);
    if (!s.ok()) {
      bg_error_ = s;
      return s;
    }

    // 4. Switch over.
    const uint64_t old_log = state_.log_number;
    state_ = std::move(next);
    wal_->Close();
    wal_ = std::move(new_wal);
    InstallVersion(std::move(v));

    // 5. The old log's contents are now safely in the table.
    RemoveFile(Path(LogFileName(old_log)));
    flushes_.fetch_add(1, std::memory_order_relaxed);
    flush_bytes_.fetch_add(table_size, std::memory_order_relaxed);
    bg_cv_.notify_all();  // level 0 grew: maybe time to compact
    return Status::OK();
  }

  Status WriteTableFromMemTable(const MemTable& mem, const std::string& path) {
    WritableFile file;
    Status s = file.Create(path);
    if (!s.ok()) return s;

    TableOptions topts;
    topts.block_size = options_.block_size;
    topts.bloom_bits_per_key = options_.bloom_bits_per_key;
    TableBuilder builder(topts, &file);

    std::string ikey;
    auto it = mem.NewIterator();
    for (it.SeekToFirst(); it.Valid(); it.Next()) {
      const MemEntry& e = it.key();
      ikey.clear();
      AppendInternalKey(&ikey, e.user_key, e.seq, e.type);
      builder.Add(ikey, e.value);
    }
    s = builder.Finish();
    if (s.ok()) s = file.Sync();  // the table must be durable before the MANIFEST names it
    Status c = file.Close();
    if (s.ok()) s = c;
    if (!s.ok()) RemoveFile(path);
    return s;
  }

  // ---------------- background compaction ----------------

  void BackgroundLoop() {
    std::unique_lock<std::mutex> lock(mu_);
    while (true) {
      Compaction c;
      bg_cv_.wait(lock, [&] {
        if (shutting_down_.load()) return true;
        if (!bg_error_.ok()) return false;
        return PickCompaction(current_, options_, &compact_pointer_, &c);
      });
      if (shutting_down_.load()) return;

      compacting_ = true;
      lock.unlock();
      CompactionResult result;
      Status s = RunCompaction(
          c, options_, dir_,
          [this] {
            std::lock_guard<std::mutex> guard(mu_);
            return NewFileNumber();
          },
          ReadCtx(/*fill_cache=*/false), &shutting_down_, &result);
      lock.lock();

      if (s.ok()) s = InstallCompaction(c, result);
      if (!s.ok()) {
        for (const auto& t : result.outputs) RemoveFile(Path(TableFileName(t->file_number())));
        if (!shutting_down_.load()) bg_error_ = s;  // stop writes until reopen
      }
      compacting_ = false;
      bg_cv_.notify_all();  // wake stalled writers and WaitForCompactions
    }
  }

  // Swaps the compaction's inputs for its outputs, commits the MANIFEST and
  // deletes the inputs. REQUIRES: mu_ held.
  Status InstallCompaction(const Compaction& c, const CompactionResult& result) {
    std::set<uint64_t> removed;
    for (const auto& list : c.inputs) {
      for (const auto& t : list) removed.insert(t->file_number());
    }

    // Start from the CURRENT version: flushes may have added level-0 files
    // while the compaction ran. Those are newer than the inputs and stay.
    std::shared_ptr<const Version> latest = CurrentVersion();
    auto v = std::make_shared<Version>();
    v->mem = latest->mem;
    for (int level = 0; level < kNumLevels; ++level) {
      for (const auto& t : latest->files[level]) {
        if (removed.count(t->file_number()) == 0) v->files[level].push_back(t);
      }
    }
    TableList& out_level = v->files[c.output_level()];
    out_level.insert(out_level.end(), result.outputs.begin(), result.outputs.end());
    SortLevel(&out_level);

    ManifestState next = state_;
    v->SaveTo(&next);
    Status s = WriteManifest(dir_, next);  // the commit point
    if (!s.ok()) return s;
    state_ = std::move(next);
    InstallVersion(std::move(v));

    // Inputs are no longer listed. Readers that still hold the old version
    // keep their open file descriptors, so deleting now is safe on POSIX.
    for (uint64_t number : removed) RemoveFile(Path(TableFileName(number)));

    compaction_stats_.compactions++;
    compaction_stats_.bytes_read += result.bytes_read;
    compaction_stats_.bytes_written += result.bytes_written;
    compaction_stats_.entries_dropped += result.entries_dropped;
    return Status::OK();
  }

  // ---------------- writes ----------------

  Status Write(const WriteOptions& options, ValueType type, std::string_view key,
               std::string_view value) {
    if (key.size() > UINT32_MAX / 2 || value.size() > UINT32_MAX / 2) {
      return Status::InvalidArgument("key or value too large");
    }

    std::lock_guard<std::mutex> guard(write_mu_);  // one writer at a time

    // Write stall: if level 0 has piled up, wait for compaction to catch up
    // instead of letting every read check ever more files.
    {
      std::unique_lock<std::mutex> lock(mu_);
      while (bg_error_.ok() && !shutting_down_.load() &&
             current_->files[0].size() >= static_cast<size_t>(options_.l0_stop_writes_trigger)) {
        compaction_stats_.write_stalls++;
        bg_cv_.wait(lock);
      }
      if (!bg_error_.ok()) return bg_error_;
    }

    // Make room first: if the memtable is full, flush it before this write.
    // Doing it here (not after the write) means a flush failure is reported
    // for a write that has NOT happened, which keeps the contract simple.
    std::shared_ptr<const Version> cur = CurrentVersion();
    if (cur->mem->ApproximateMemoryUsage() >= options_.write_buffer_size) {
      Status s = FlushMemTable();
      if (!s.ok()) return s;
      cur = CurrentVersion();
    }

    SequenceNumber seq = last_sequence_ + 1;
    if (seq > kMaxSequenceNumber) return Status::InvalidArgument("sequence numbers exhausted");

    // 1) Log first. If this fails, nothing in memory has changed.
    Status s = wal_->AddRecord(EncodeWrite(seq, type, key, value), options.sync);
    if (!s.ok()) {
      // The log may now end with a partial record; appending more after it
      // would hide them from recovery. Refuse further writes until reopen.
      std::lock_guard<std::mutex> g(mu_);
      bg_error_ = s;
      return s;
    }
    // 2) Then apply in memory and make it visible to readers.
    cur->mem->Add(seq, type, key, value);
    last_sequence_.store(seq, std::memory_order_release);  // now visible to new iterators
    return Status::OK();
  }

  struct CompactionCounters {
    uint64_t compactions = 0;
    uint64_t bytes_read = 0;
    uint64_t bytes_written = 0;
    uint64_t entries_dropped = 0;
    uint64_t write_stalls = 0;
  };

  const Options options_;
  const std::string dir_;
  int lock_fd_ = -1;
  std::unique_ptr<BlockCache> cache_;
  TableReadStats table_stats_;
  std::atomic<uint64_t> flushes_{0};
  std::atomic<uint64_t> flush_bytes_{0};

  // Writer state: guarded by write_mu_. last_sequence_ is atomic so that
  // NewIterator can read it without taking the lock.
  std::mutex write_mu_;
  std::atomic<SequenceNumber> last_sequence_{0};
  std::unique_ptr<WalWriter> wal_;

  // Shared bookkeeping: guarded by mu_.
  std::mutex mu_;
  std::condition_variable bg_cv_;
  ManifestState state_;
  Status bg_error_;
  bool compacting_ = false;
  std::vector<std::string> compact_pointer_ = std::vector<std::string>(kNumLevels);
  CompactionCounters compaction_stats_;
  std::atomic<bool> shutting_down_{false};
  std::thread bg_thread_;

  // The current Version pointer: guarded by version_mu_ (and changed only
  // while also holding mu_).
  std::mutex version_mu_;
  std::shared_ptr<const Version> current_;
};

}  // namespace

Status DB::Open(const Options& options, const std::string& path, std::unique_ptr<DB>* db) {
  db->reset();
  if (options.block_size == 0) return Status::InvalidArgument("block_size must be > 0");
  if (options.l0_compaction_trigger < 1 || options.l0_stop_writes_trigger <= options.l0_compaction_trigger) {
    return Status::InvalidArgument("need 1 <= l0_compaction_trigger < l0_stop_writes_trigger");
  }
  if (options.level_size_multiplier < 2 || options.max_bytes_for_level_base == 0 ||
      options.target_file_size == 0) {
    return Status::InvalidArgument("bad compaction size options");
  }
  auto impl = std::make_unique<DBImpl>(options, path);
  Status s = impl->Init();
  if (!s.ok()) return s;
  *db = std::move(impl);
  return Status::OK();
}

}  // namespace stratakv
