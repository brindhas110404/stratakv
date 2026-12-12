// StrataKV vs LevelDB: the same workloads, same settings, same machine.
//
// Build (downloads LevelDB 1.23 from GitHub):
//   cmake -S . -B build -DSTRATAKV_COMPARE_LEVELDB=ON
//   cmake --build build -j --target compare_leveldb
//   ./build/compare_leveldb [num_entries]          (default 500000)
//
// Settings shared by both engines (LevelDB's defaults where it has one):
//   16-byte keys, 100-byte values, no compression, 4 MB write buffer,
//   4 KB blocks, 2 MB files, Bloom filter 10 bits per key, 8 MB block cache,
//   level 0 compaction at 4 files, writes stop at 12.
//
// Differences that remain, and favour LevelDB:
//   * LevelDB prefix-compresses keys inside blocks and uses varint lengths,
//     so its files are smaller and more keys fit in each cached block.
//   * LevelDB's software CRC-32C handles several bytes per step (it uses
//     the hardware instruction only if built with Google's crc32c library,
//     which the build above does not include).
//   * LevelDB slows writes down (1 ms each) at 8 level-0 files before
//     stopping them at 12; StrataKV only stops at 12.
// Each workload runs on a fresh database, except reads, which use the
// database written by fillrandom after both engines' background compactions
// have finished on their own (neither is forced into a fully compacted
// layout, and neither flushes its memtable early).
#include <leveldb/cache.h>
#include <leveldb/db.h>
#include <leveldb/filter_policy.h>
#include <leveldb/options.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "stratakv/db.h"

namespace {

constexpr size_t kValueSize = 100;

std::string Key(uint64_t i) {
  char buf[17];
  std::snprintf(buf, sizeof(buf), "%016llu", static_cast<unsigned long long>(i));
  return std::string(buf, 16);
}

std::string TempDir(const char* tag) {
  std::string tmpl = (std::filesystem::temp_directory_path() / (std::string("cmp-") + tag + "-XXXXXX")).string();
  return ::mkdtemp(tmpl.data());
}

uint64_t DirBytes(const std::string& dir) {
  uint64_t total = 0;
  for (const auto& e : std::filesystem::directory_iterator(dir)) {
    if (e.is_regular_file()) total += e.file_size();
  }
  return total;
}

// A small common interface over the two engines.
class Engine {
 public:
  virtual ~Engine() = default;
  virtual const char* name() const = 0;
  virtual void Put(const std::string& k, const std::string& v) = 0;
  virtual bool Get(const std::string& k, std::string* v) = 0;
  // Seek to k and read up to n entries; returns how many were read.
  virtual int Scan(const std::string& k, int n) = 0;
  // Waits until background compaction has finished.
  virtual void Settle() = 0;
  virtual std::string Describe() = 0;  // file layout, for the report
};

class StrataEngine final : public Engine {
 public:
  explicit StrataEngine(const std::string& dir) {
    stratakv::Options o;
    o.write_buffer_size = 4 << 20;
    o.block_size = 4096;
    o.bloom_bits_per_key = 10;
    o.block_cache_size = 8 << 20;
    o.target_file_size = 2 << 20;
    if (!stratakv::DB::Open(o, dir, &db_).ok()) std::abort();
  }
  const char* name() const override { return "StrataKV"; }
  void Put(const std::string& k, const std::string& v) override {
    if (!db_->Put({}, k, v).ok()) std::abort();
  }
  bool Get(const std::string& k, std::string* v) override { return db_->Get(k, v).ok(); }
  int Scan(const std::string& k, int n) override {
    if (!it_) it_ = db_->NewIterator();
    int got = 0;
    for (it_->Seek(k); got < n && it_->Valid(); it_->Next()) ++got;
    return got;
  }
  void Settle() override {
    db_->WaitForCompactions();
    it_.reset();
  }
  std::string Describe() override {
    auto st = db_->GetStats();
    std::string s = "files per level:";
    for (auto n : st.files_per_level) s += " " + std::to_string(n);
    return s;
  }

 private:
  std::unique_ptr<stratakv::DB> db_;
  std::unique_ptr<stratakv::Iterator> it_;
};

class LevelEngine final : public Engine {
 public:
  explicit LevelEngine(const std::string& dir) {
    filter_.reset(leveldb::NewBloomFilterPolicy(10));
    cache_.reset(leveldb::NewLRUCache(8 << 20));
    leveldb::Options o;
    o.create_if_missing = true;
    o.write_buffer_size = 4 << 20;
    o.block_size = 4096;
    o.max_file_size = 2 << 20;
    o.compression = leveldb::kNoCompression;
    o.filter_policy = filter_.get();
    o.block_cache = cache_.get();
    leveldb::DB* raw = nullptr;
    if (!leveldb::DB::Open(o, dir, &raw).ok()) std::abort();
    db_.reset(raw);
  }
  ~LevelEngine() override {
    it_.reset();
    db_.reset();  // before the cache and filter it uses
  }
  const char* name() const override { return "LevelDB"; }
  void Put(const std::string& k, const std::string& v) override {
    if (!db_->Put(leveldb::WriteOptions(), k, v).ok()) std::abort();
  }
  bool Get(const std::string& k, std::string* v) override {
    return db_->Get(leveldb::ReadOptions(), k, v).ok();
  }
  int Scan(const std::string& k, int n) override {
    if (!it_) it_.reset(db_->NewIterator(leveldb::ReadOptions()));
    int got = 0;
    for (it_->Seek(k); got < n && it_->Valid(); it_->Next()) ++got;
    return got;
  }
  void Settle() override {
    // LevelDB has no "wait for compactions" call, so poll its compaction
    // stats until they stop changing for a full second. (CompactRange would
    // be simpler but compacts everything into one level, a better layout
    // than either engine reaches on its own, so the comparison would no
    // longer be like for like.)
    std::string last, now;
    int stable = 0;
    while (stable < 5) {
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
      db_->GetProperty("leveldb.stats", &now);
      stable = (now == last) ? stable + 1 : 0;
      last = now;
    }
    it_.reset();
  }
  std::string Describe() override {
    std::string s = "files per level:";
    for (int level = 0; level < 7; ++level) {
      std::string v;
      db_->GetProperty("leveldb.num-files-at-level" + std::to_string(level), &v);
      s += " " + v;
    }
    return s;
  }

 private:
  std::unique_ptr<const leveldb::FilterPolicy> filter_;
  std::unique_ptr<leveldb::Cache> cache_;
  std::unique_ptr<leveldb::DB> db_;
  std::unique_ptr<leveldb::Iterator> it_;
};

double Seconds(const std::function<void()>& fn) {
  auto start = std::chrono::steady_clock::now();
  fn();
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

struct Row {
  std::string workload;
  double ops[2];  // StrataKV, LevelDB
};

std::unique_ptr<Engine> Make(int which, const std::string& dir) {
  if (which == 0) return std::make_unique<StrataEngine>(dir);
  return std::make_unique<LevelEngine>(dir);
}

}  // namespace

int main(int argc, char** argv) {
  const uint64_t n = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 500000;
  const std::string value(kValueSize, 'v');
  std::vector<uint64_t> random_order(n);
  for (uint64_t i = 0; i < n; ++i) random_order[i] = i;
  std::shuffle(random_order.begin(), random_order.end(), std::mt19937_64(42));

  std::vector<Row> rows = {{"fillseq", {}}, {"fillrandom", {}}, {"readrandom (hits)", {}},
                           {"readmissing", {}}, {"readhot (1% of keys)", {}},
                           {"seek + scan 100 (entries/s)", {}}};
  std::string layout[2];
  uint64_t disk[2] = {0, 0};

  for (int which = 0; which < 2; ++which) {
    // fillseq on its own database.
    {
      std::string dir = TempDir("seq");
      auto db = Make(which, dir);
      double t = Seconds([&] {
        for (uint64_t i = 0; i < n; ++i) db->Put(Key(i), value);
      });
      rows[0].ops[which] = static_cast<double>(n) / t;
      db.reset();
      std::filesystem::remove_all(dir);
    }

    // fillrandom, then all the reads on that database.
    std::string dir = TempDir("rnd");
    auto db = Make(which, dir);
    double t = Seconds([&] {
      for (uint64_t i : random_order) db->Put(Key(2 * i), value);  // even keys
    });
    rows[1].ops[which] = static_cast<double>(n) / t;
    db->Settle();
    layout[which] = db->Describe();
    disk[which] = DirBytes(dir);

    std::mt19937_64 rng(7);
    std::string v;
    const uint64_t reads = std::min<uint64_t>(n, 200000);

    t = Seconds([&] {
      for (uint64_t i = 0; i < reads; ++i) {
        if (!db->Get(Key(2 * (rng() % n)), &v)) std::abort();
      }
    });
    rows[2].ops[which] = static_cast<double>(reads) / t;

    t = Seconds([&] {
      for (uint64_t i = 0; i < reads; ++i) {
        if (db->Get(Key(2 * (rng() % n) + 1), &v)) std::abort();
      }
    });
    rows[3].ops[which] = static_cast<double>(reads) / t;

    const uint64_t hot = std::max<uint64_t>(1, n / 100);
    t = Seconds([&] {
      for (uint64_t i = 0; i < reads; ++i) {
        if (!db->Get(Key(2 * (rng() % hot)), &v)) std::abort();
      }
    });
    rows[4].ops[which] = static_cast<double>(reads) / t;

    uint64_t scanned = 0;
    const uint64_t seeks = std::min<uint64_t>(n / 10, 20000);
    t = Seconds([&] {
      for (uint64_t i = 0; i < seeks; ++i) scanned += static_cast<uint64_t>(db->Scan(Key(2 * (rng() % n)), 100));
    });
    rows[5].ops[which] = static_cast<double>(scanned) / t;

    db.reset();
    std::filesystem::remove_all(dir);
  }

  std::printf("\nStrataKV vs LevelDB 1.23, %llu entries, 16 B keys, 100 B values, no compression\n\n",
              static_cast<unsigned long long>(n));
  std::printf("| Workload | StrataKV (ops/s) | LevelDB (ops/s) | StrataKV / LevelDB |\n");
  std::printf("|---|---|---|---|\n");
  for (const Row& r : rows) {
    std::printf("| %s | %.0f | %.0f | %.2fx |\n", r.workload.c_str(), r.ops[0], r.ops[1], r.ops[0] / r.ops[1]);
  }
  std::printf("\nAfter fillrandom:\n");
  for (int which = 0; which < 2; ++which) {
    std::printf("  %-9s %s, %.1f MB on disk\n", which == 0 ? "StrataKV" : "LevelDB", layout[which].c_str(),
                static_cast<double>(disk[which]) / (1 << 20));
  }
  return 0;
}
