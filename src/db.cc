#include "stratakv/db.h"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <mutex>

#include "coding.h"
#include "memtable.h"
#include "wal.h"

namespace stratakv {
namespace {

constexpr char kWalFileName[] = "wal.log";
constexpr char kLockFileName[] = "LOCK";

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

// Makes a newly created file's directory entry durable.
Status SyncDir(const std::string& dir) {
  int fd = ::open(dir.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return Status::IOError("open dir " + dir + ": " + std::strerror(errno));
  int r = ::fsync(fd);
  int err = errno;
  ::close(fd);
  if (r != 0) return Status::IOError("fsync dir " + dir + ": " + std::strerror(err));
  return Status::OK();
}

class DBImpl final : public DB {
 public:
  explicit DBImpl(std::string dir) : dir_(std::move(dir)) {}

  ~DBImpl() override {
    wal_.Close();
    if (lock_fd_ >= 0) {
      ::flock(lock_fd_, LOCK_UN);
      ::close(lock_fd_);
    }
  }

  Status Init(const Options& options) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::exists(dir_, ec)) {
      if (!options.create_if_missing) return Status::InvalidArgument(dir_ + " does not exist");
      fs::create_directories(dir_, ec);
      if (ec) return Status::IOError("create " + dir_ + ": " + ec.message());
    }

    // Only one DB may use a directory at a time: two writers appending to
    // the same log would corrupt it.
    std::string lock_path = dir_ + "/" + kLockFileName;
    lock_fd_ = ::open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (lock_fd_ < 0) return Status::IOError("open " + lock_path + ": " + std::strerror(errno));
    if (::flock(lock_fd_, LOCK_EX | LOCK_NB) != 0) {
      return Status::IOError("database " + dir_ + " is already open (LOCK held)");
    }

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
    // No lock needed: the memtable supports reads concurrent with the one
    // writer. (Week 2 adds a reference-counted "current version" here.)
    switch (mem_.Get(key, value)) {
      case MemTable::LookupResult::kFound: return Status::OK();
      case MemTable::LookupResult::kDeleted:
      case MemTable::LookupResult::kNotPresent: return Status::NotFound();
    }
    return Status::NotFound();
  }

 private:
  // Rebuilds the memtable from the WAL, then cuts off any torn tail so new
  // records are appended right after the last valid one.
  Status Recover() {
    std::string wal_path = dir_ + "/" + kWalFileName;
    bool wal_existed = std::filesystem::exists(wal_path);

    WalReadResult result;
    Status s = ReadWal(
        wal_path,
        [this](std::string_view payload) {
          SequenceNumber seq;
          ValueType type;
          std::string_view key, value;
          if (!DecodeWrite(payload, &seq, &type, &key, &value)) {
            // The checksum matched, so the bytes are what we wrote: a bad
            // payload means a bug or a different format, not a torn write.
            return Status::Corruption("bad WAL payload");
          }
          if (seq <= last_sequence_) return Status::Corruption("WAL sequence went backwards");
          mem_.Add(seq, type, key, value);
          last_sequence_ = seq;
          return Status::OK();
        },
        &result);
    if (!s.ok()) return s;

    if (result.dropped_bytes > 0) {
      s = TruncateFile(wal_path, result.valid_bytes);
      if (!s.ok()) return s;
    }

    s = wal_.Open(wal_path);
    if (s.ok() && !wal_existed) s = SyncDir(dir_);
    return s;
  }

  Status Write(const WriteOptions& options, ValueType type, std::string_view key,
               std::string_view value) {
    if (key.size() > UINT32_MAX / 2 || value.size() > UINT32_MAX / 2) {
      return Status::InvalidArgument("key or value too large");
    }

    std::lock_guard<std::mutex> guard(write_mu_);  // one writer at a time
    if (!bg_error_.ok()) return bg_error_;

    SequenceNumber seq = last_sequence_ + 1;
    // 1) Log first. If this fails, nothing in memory has changed.
    Status s = wal_.AddRecord(EncodeWrite(seq, type, key, value), options.sync);
    if (!s.ok()) {
      // The log may now end with a partial record; appending more after it
      // would hide them from recovery. Refuse further writes until reopen.
      bg_error_ = s;
      return s;
    }
    // 2) Then apply in memory and make it visible to readers.
    mem_.Add(seq, type, key, value);
    last_sequence_ = seq;
    return Status::OK();
  }

  const std::string dir_;
  int lock_fd_ = -1;

  std::mutex write_mu_;
  SequenceNumber last_sequence_ = 0;  // guarded by write_mu_ after Open
  Status bg_error_;                   // guarded by write_mu_
  WalWriter wal_;                     // guarded by write_mu_
  MemTable mem_;
};

}  // namespace

Status DB::Open(const Options& options, const std::string& path, std::unique_ptr<DB>* db) {
  db->reset();
  auto impl = std::make_unique<DBImpl>(path);
  Status s = impl->Init(options);
  if (!s.ok()) return s;
  *db = std::move(impl);
  return Status::OK();
}

}  // namespace stratakv
