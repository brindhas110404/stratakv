#include "stratakv/db.h"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <set>
#include <vector>

#include "coding.h"
#include "file_util.h"
#include "internal_key.h"
#include "manifest.h"
#include "memtable.h"
#include "table.h"
#include "table_builder.h"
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

// Everything a reader needs, frozen at one moment. Readers take a
// shared_ptr copy and then read without any lock; a flush builds a NEW
// Version and swaps the pointer, so readers that are mid-lookup keep using
// the old memtable and file list until they finish. The old memtable and
// any files are freed only when the last reader lets go.
struct Version {
  std::shared_ptr<MemTable> mem;
  std::vector<std::shared_ptr<const Table>> tables;  // newest first
};

class DBImpl final : public DB {
 public:
  DBImpl(const Options& options, std::string dir) : options_(options), dir_(std::move(dir)) {}

  ~DBImpl() override {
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

    std::lock_guard<std::mutex> guard(write_mu_);
    return Recover();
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
    // ...then table files from newest to oldest. Every entry in a newer file
    // was written after every entry in an older one, so the first hit wins.
    for (const auto& table : v->tables) {
      Table::LookupResult r;
      Status s = table->Get(key, &r, value, &table_stats_);
      if (!s.ok()) return s;
      if (r == Table::LookupResult::kFound) return Status::OK();
      if (r == Table::LookupResult::kDeleted) return Status::NotFound();
    }
    return Status::NotFound();
  }

  Status Flush() override {
    std::lock_guard<std::mutex> guard(write_mu_);
    if (!bg_error_.ok()) return bg_error_;
    Status s = FlushMemTable();
    if (!s.ok()) bg_error_ = s;
    return s;
  }

  DBStats GetStats() override {
    std::shared_ptr<const Version> v = CurrentVersion();
    DBStats st;
    st.num_tables = v->tables.size();
    for (const auto& t : v->tables) st.table_bytes += t->file_size();
    st.memtable_bytes = v->mem->ApproximateMemoryUsage();
    st.flushes = flushes_.load(std::memory_order_relaxed);
    st.bloom_checks = table_stats_.bloom_checks.load(std::memory_order_relaxed);
    st.bloom_skips = table_stats_.bloom_negatives.load(std::memory_order_relaxed);
    st.block_reads = table_stats_.block_reads.load(std::memory_order_relaxed);
    return st;
  }

 private:
  std::shared_ptr<const Version> CurrentVersion() {
    std::lock_guard<std::mutex> guard(version_mu_);
    return current_;
  }

  void InstallVersion(std::shared_ptr<const Version> v) {
    std::lock_guard<std::mutex> guard(version_mu_);
    current_ = std::move(v);
  }

  std::string Path(const std::string& name) const { return dir_ + "/" + name; }

  // REQUIRES: write_mu_ held.
  Status Recover() {
    bool exists = false;
    Status s = ReadManifest(dir_, &state_, &exists);
    if (!s.ok()) return s;
    if (!exists) {
      // Brand-new database: start log 1 and record it before any data.
      state_ = ManifestState{};
      state_.log_number = state_.next_file_number++;
      s = WriteManifest(dir_, state_);
      if (!s.ok()) return s;
    }

    auto version = std::make_shared<Version>();
    version->mem = std::make_shared<MemTable>();
    for (uint64_t number : state_.tables) {
      std::shared_ptr<const Table> table;
      s = Table::Open(Path(TableFileName(number)), number, &table);
      if (!s.ok()) return s;
      version->tables.push_back(std::move(table));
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

  // Deletes table and log files the MANIFEST does not mention. They are left
  // over from a flush that crashed before its MANIFEST update.
  // REQUIRES: write_mu_ held.
  void RemoveObsoleteFiles() {
    std::vector<std::string> names;
    if (!ListDir(dir_, &names).ok()) return;
    std::set<uint64_t> live(state_.tables.begin(), state_.tables.end());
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

  // Writes the memtable to a new table file and switches to a new log.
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
  // deleted as an orphan. A crash after step 3 finds the data in the table
  // and starts from the new, empty log.
  //
  // REQUIRES: write_mu_ held.
  Status FlushMemTable() {
    std::shared_ptr<const Version> cur = CurrentVersion();
    if (cur->mem->NumEntries() == 0) return Status::OK();

    ManifestState next = state_;
    const uint64_t table_number = next.next_file_number++;
    const uint64_t log_number = next.next_file_number++;
    next.last_sequence = last_sequence_;
    next.log_number = log_number;
    next.tables.insert(next.tables.begin(), table_number);

    // 1. Table file.
    Status s = WriteTableFromMemTable(*cur->mem, Path(TableFileName(table_number)));
    std::shared_ptr<const Table> table;
    if (s.ok()) s = Table::Open(Path(TableFileName(table_number)), table_number, &table);

    // 2. New log.
    auto new_wal = std::make_unique<WalWriter>();
    if (s.ok()) s = new_wal->Open(Path(LogFileName(log_number)));

    // 3. Commit.
    if (s.ok()) s = WriteManifest(dir_, next);
    if (!s.ok()) return s;  // leftovers are cleaned up on the next open

    // 4. Switch over.
    const uint64_t old_log = state_.log_number;
    state_ = std::move(next);
    wal_->Close();
    wal_ = std::move(new_wal);

    auto v = std::make_shared<Version>();
    v->mem = std::make_shared<MemTable>();
    v->tables.push_back(std::move(table));
    v->tables.insert(v->tables.end(), cur->tables.begin(), cur->tables.end());
    InstallVersion(std::move(v));

    // 5. The old log's contents are now safely in the table.
    RemoveFile(Path(LogFileName(old_log)));
    flushes_.fetch_add(1, std::memory_order_relaxed);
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

  Status Write(const WriteOptions& options, ValueType type, std::string_view key,
               std::string_view value) {
    if (key.size() > UINT32_MAX / 2 || value.size() > UINT32_MAX / 2) {
      return Status::InvalidArgument("key or value too large");
    }

    std::lock_guard<std::mutex> guard(write_mu_);  // one writer at a time
    if (!bg_error_.ok()) return bg_error_;

    // Make room first: if the memtable is full, flush it before this write.
    // Doing it here (not after the write) means a flush failure is reported
    // for a write that has NOT happened, which keeps the contract simple.
    std::shared_ptr<const Version> cur = CurrentVersion();
    if (cur->mem->ApproximateMemoryUsage() >= options_.write_buffer_size) {
      Status s = FlushMemTable();
      if (!s.ok()) {
        bg_error_ = s;
        return s;
      }
      cur = CurrentVersion();
    }

    SequenceNumber seq = last_sequence_ + 1;
    if (seq > kMaxSequenceNumber) return Status::InvalidArgument("sequence numbers exhausted");

    // 1) Log first. If this fails, nothing in memory has changed.
    Status s = wal_->AddRecord(EncodeWrite(seq, type, key, value), options.sync);
    if (!s.ok()) {
      // The log may now end with a partial record; appending more after it
      // would hide them from recovery. Refuse further writes until reopen.
      bg_error_ = s;
      return s;
    }
    // 2) Then apply in memory and make it visible to readers.
    cur->mem->Add(seq, type, key, value);
    last_sequence_ = seq;
    return Status::OK();
  }

  const Options options_;
  const std::string dir_;
  int lock_fd_ = -1;

  // Writer state: guarded by write_mu_.
  std::mutex write_mu_;
  SequenceNumber last_sequence_ = 0;
  Status bg_error_;
  std::unique_ptr<WalWriter> wal_;
  ManifestState state_;

  // The current Version: the pointer is guarded by version_mu_, which is
  // held only long enough to copy or swap it.
  std::mutex version_mu_;
  std::shared_ptr<const Version> current_;

  std::atomic<uint64_t> flushes_{0};
  TableReadStats table_stats_;
};

}  // namespace

Status DB::Open(const Options& options, const std::string& path, std::unique_ptr<DB>* db) {
  db->reset();
  if (options.block_size == 0) return Status::InvalidArgument("block_size must be > 0");
  auto impl = std::make_unique<DBImpl>(options, path);
  Status s = impl->Init();
  if (!s.ok()) return s;
  *db = std::move(impl);
  return Status::OK();
}

}  // namespace stratakv
