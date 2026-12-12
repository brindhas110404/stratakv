// Benchmarks for StrataKV, using Google Benchmark.
//
// Run from the build folder:
//   ./stratakv_bench
//   ./stratakv_bench --benchmark_filter=Get     (only the read benchmarks)
//
// Benchmarks named *FromTables read data that lives in table files; the
// others mostly hit the in-memory memtable.
//
// Keys are 16 bytes and values 100 bytes, the same sizes LevelDB's db_bench
// uses by default, so numbers can be compared side by side later.
#include <benchmark/benchmark.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <map>
#include <vector>
#include <filesystem>
#include <memory>
#include <random>
#include <string>

#include "stratakv/db.h"

namespace {

using stratakv::DB;
using stratakv::DBStats;
using stratakv::Options;
using stratakv::WriteOptions;

constexpr size_t kValueSize = 100;

std::string Key(uint64_t i) {
  char buf[17];
  std::snprintf(buf, sizeof(buf), "%016llu", static_cast<unsigned long long>(i));
  return std::string(buf, 16);
}

class BenchDB {
 public:
  explicit BenchDB(const Options& options = Options{}) {
    std::string tmpl =
        (std::filesystem::temp_directory_path() / "stratakv-bench-XXXXXX").string();
    path_ = ::mkdtemp(tmpl.data());
    if (!DB::Open(options, path_, &db_).ok()) std::abort();
  }
  ~BenchDB() {
    db_.reset();
    std::filesystem::remove_all(path_);
  }
  DB* get() { return db_.get(); }

 private:
  std::string path_;
  std::unique_ptr<DB> db_;
};

void BM_FillSequential(benchmark::State& state) {
  BenchDB db;
  const std::string value(kValueSize, 'v');
  uint64_t i = 0;
  for (auto _ : state) {
    if (!db.get()->Put(WriteOptions{}, Key(i++), value).ok()) state.SkipWithError("put failed");
  }
  state.SetItemsProcessed(state.iterations());
  state.SetBytesProcessed(state.iterations() * static_cast<int64_t>(16 + kValueSize));
}
BENCHMARK(BM_FillSequential);

void BM_FillRandom(benchmark::State& state) {
  BenchDB db;
  const std::string value(kValueSize, 'v');
  std::mt19937_64 rng(1);
  for (auto _ : state) {
    if (!db.get()->Put(WriteOptions{}, Key(rng()), value).ok()) state.SkipWithError("put failed");
  }
  state.SetItemsProcessed(state.iterations());
  state.SetBytesProcessed(state.iterations() * static_cast<int64_t>(16 + kValueSize));
}
BENCHMARK(BM_FillRandom);

// Every write waits for fsync: this measures the disk, not the code.
void BM_FillSync(benchmark::State& state) {
  BenchDB db;
  const std::string value(kValueSize, 'v');
  WriteOptions wo;
  wo.sync = true;
  uint64_t i = 0;
  for (auto _ : state) {
    if (!db.get()->Put(wo, Key(i++), value).ok()) state.SkipWithError("put failed");
  }
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_FillSync)->Iterations(2000)->UseRealTime();

void BM_ReadRandom(benchmark::State& state) {
  const uint64_t n = static_cast<uint64_t>(state.range(0));
  BenchDB db;
  const std::string value(kValueSize, 'v');
  for (uint64_t i = 0; i < n; ++i) db.get()->Put(WriteOptions{}, Key(i), value);

  std::mt19937_64 rng(2);
  std::string out;
  for (auto _ : state) {
    if (!db.get()->Get(Key(rng() % n), &out).ok()) state.SkipWithError("missing key");
  }
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_ReadRandom)->Arg(100000)->Arg(1000000);

void BM_ReadMissing(benchmark::State& state) {
  const uint64_t n = 100000;
  BenchDB db;
  const std::string value(kValueSize, 'v');
  for (uint64_t i = 0; i < n; ++i) db.get()->Put(WriteOptions{}, Key(i), value);

  std::mt19937_64 rng(3);
  std::string out;
  for (auto _ : state) {
    if (db.get()->Get(Key(n + rng() % n), &out).ok()) state.SkipWithError("unexpected hit");
  }
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_ReadMissing);

// ---------------- Week 2: reads that go to table files ----------------
//
// 200,000 keys inserted in RANDOM order with a 1 MB write buffer, then
// flushed: the data ends up in dozens of table files whose key ranges all
// overlap, so a lookup may have to look in every file. (Week 3's compaction
// will merge them.) Each database is built once per Bloom setting and reused.

constexpr uint64_t kTableKeys = 200000;

DB* TablesDB(int bloom_bits) {
  static std::map<int, std::unique_ptr<BenchDB>> cache;
  auto it = cache.find(bloom_bits);
  if (it != cache.end()) return it->second->get();

  Options o;
  o.write_buffer_size = 1 << 20;
  o.bloom_bits_per_key = bloom_bits;
  auto db = std::make_unique<BenchDB>(o);
  const std::string value(kValueSize, 'v');
  std::vector<uint64_t> order(kTableKeys);
  for (uint64_t i = 0; i < kTableKeys; ++i) order[i] = i;
  std::shuffle(order.begin(), order.end(), std::mt19937_64(4));
  for (uint64_t i : order) db->get()->Put(WriteOptions{}, Key(2 * i), value);  // even keys only
  db->get()->Flush();
  DB* raw = db->get();
  cache[bloom_bits] = std::move(db);
  return raw;
}

void ReportTableStats(benchmark::State& state, DB* db, const DBStats& before) {
  DBStats after = db->GetStats();
  const double n = static_cast<double>(state.iterations());
  state.counters["tables"] = static_cast<double>(after.num_tables);
  state.counters["blocks_read/op"] = static_cast<double>(after.block_reads - before.block_reads) / n;
  state.SetItemsProcessed(state.iterations());
}

// Existing keys, spread over all table files. Arg = Bloom bits per key.
void BM_ReadHitFromTables(benchmark::State& state) {
  DB* db = TablesDB(static_cast<int>(state.range(0)));
  std::mt19937_64 rng(5);
  std::string out;
  DBStats before = db->GetStats();
  for (auto _ : state) {
    if (!db->Get(Key(2 * (rng() % kTableKeys)), &out).ok()) state.SkipWithError("missing key");
  }
  ReportTableStats(state, db, before);
}
BENCHMARK(BM_ReadHitFromTables)->Arg(0)->Arg(10);

// Keys that are NOT in the database (odd numbers inside the key range): the
// worst case without Bloom filters, since every file must be checked.
void BM_ReadMissFromTables(benchmark::State& state) {
  DB* db = TablesDB(static_cast<int>(state.range(0)));
  std::mt19937_64 rng(6);
  std::string out;
  DBStats before = db->GetStats();
  for (auto _ : state) {
    if (db->Get(Key(2 * (rng() % kTableKeys) + 1), &out).ok()) state.SkipWithError("unexpected hit");
  }
  ReportTableStats(state, db, before);
}
BENCHMARK(BM_ReadMissFromTables)->Arg(0)->Arg(10);

}  // namespace

BENCHMARK_MAIN();
