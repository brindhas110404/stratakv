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

// ---------------- reads that go to table files ----------------
//
// 200,000 keys inserted in RANDOM order with a 1 MB write buffer (about
// 26 MB of data), then flushed. Four layouts of the same data:
//
//   0  "Stage 2":  no compaction, no block cache. Dozens of level-0 files
//                 whose key ranges all overlap.
//   1  leveled:   compacted into levels, no block cache.
//   2  leveled + 8 MB block cache (the default; smaller than the data).
//   3  leveled + 64 MB block cache (all of the data fits).
//
// Each database is built once and reused across benchmark runs.

constexpr uint64_t kTableKeys = 200000;

Options LayoutOptions(int layout, int bloom_bits) {
  Options o;
  o.write_buffer_size = 1 << 20;
  o.bloom_bits_per_key = bloom_bits;
  o.block_cache_size = 0;
  if (layout == 0) {
    o.l0_compaction_trigger = 1000000;
    o.l0_stop_writes_trigger = 1000001;
  }
  if (layout == 2) o.block_cache_size = 8 << 20;
  if (layout == 3) o.block_cache_size = 64 << 20;
  return o;
}

DB* TablesDB(int layout, int bloom_bits = 10) {
  static std::map<std::pair<int, int>, std::unique_ptr<BenchDB>> cache;
  auto key = std::make_pair(layout, bloom_bits);
  auto it = cache.find(key);
  if (it != cache.end()) return it->second->get();

  auto db = std::make_unique<BenchDB>(LayoutOptions(layout, bloom_bits));
  const std::string value(kValueSize, 'v');
  std::vector<uint64_t> order(kTableKeys);
  for (uint64_t i = 0; i < kTableKeys; ++i) order[i] = i;
  std::shuffle(order.begin(), order.end(), std::mt19937_64(4));
  for (uint64_t i : order) db->get()->Put(WriteOptions{}, Key(2 * i), value);  // even keys only
  db->get()->Flush();
  db->get()->WaitForCompactions();
  DB* raw = db->get();
  cache[key] = std::move(db);
  return raw;
}

void ReportTableStats(benchmark::State& state, DB* db, const DBStats& before) {
  DBStats after = db->GetStats();
  const double n = static_cast<double>(state.iterations());
  state.counters["files"] = static_cast<double>(after.num_tables);
  state.counters["L0_files"] = static_cast<double>(after.files_per_level[0]);
  state.counters["disk_blocks/op"] = static_cast<double>(after.block_reads - before.block_reads) / n;
  state.SetItemsProcessed(state.iterations());
}

// Stage 2 comparison, kept as it was: level 0 only, no cache.
// Arg = Bloom bits per key (0 = no Bloom filter).
void BM_ReadHitFromTables(benchmark::State& state) {
  DB* db = TablesDB(0, static_cast<int>(state.range(0)));
  std::mt19937_64 rng(5);
  std::string out;
  DBStats before = db->GetStats();
  for (auto _ : state) {
    if (!db->Get(Key(2 * (rng() % kTableKeys)), &out).ok()) state.SkipWithError("missing key");
  }
  ReportTableStats(state, db, before);
}
BENCHMARK(BM_ReadHitFromTables)->Arg(0)->Arg(10);

void BM_ReadMissFromTables(benchmark::State& state) {
  DB* db = TablesDB(0, static_cast<int>(state.range(0)));
  std::mt19937_64 rng(6);
  std::string out;
  DBStats before = db->GetStats();
  for (auto _ : state) {
    if (db->Get(Key(2 * (rng() % kTableKeys) + 1), &out).ok()) state.SkipWithError("unexpected hit");
  }
  ReportTableStats(state, db, before);
}
BENCHMARK(BM_ReadMissFromTables)->Arg(0)->Arg(10);

// Stage 3: the same reads for each layout (Arg = layout, see above).
void BM_ReadHitByLayout(benchmark::State& state) {
  DB* db = TablesDB(static_cast<int>(state.range(0)));
  std::mt19937_64 rng(7);
  std::string out;
  // Warm the cache with one pass of the same access pattern first.
  for (int i = 0; i < 200000; ++i) db->Get(Key(2 * (rng() % kTableKeys)), &out);
  DBStats before = db->GetStats();
  for (auto _ : state) {
    if (!db->Get(Key(2 * (rng() % kTableKeys)), &out).ok()) state.SkipWithError("missing key");
  }
  ReportTableStats(state, db, before);
}
BENCHMARK(BM_ReadHitByLayout)->Arg(0)->Arg(1)->Arg(2)->Arg(3);

void BM_ReadMissByLayout(benchmark::State& state) {
  DB* db = TablesDB(static_cast<int>(state.range(0)));
  std::mt19937_64 rng(8);
  std::string out;
  DBStats before = db->GetStats();
  for (auto _ : state) {
    if (db->Get(Key(2 * (rng() % kTableKeys) + 1), &out).ok()) state.SkipWithError("unexpected hit");
  }
  ReportTableStats(state, db, before);
}
BENCHMARK(BM_ReadMissByLayout)->Arg(0)->Arg(1);

// Range scan: Seek to a random key, then read the next 100 entries.
void BM_Scan100(benchmark::State& state) {
  DB* db = TablesDB(static_cast<int>(state.range(0)));
  std::mt19937_64 rng(9);
  auto it = db->NewIterator();
  uint64_t entries = 0;
  for (auto _ : state) {
    it->Seek(Key(2 * (rng() % kTableKeys)));
    for (int i = 0; i < 100 && it->Valid(); ++i, it->Next()) {
      benchmark::DoNotOptimize(it->value().data());
      ++entries;
    }
  }
  state.SetItemsProcessed(static_cast<int64_t>(entries));  // entries per second
}
BENCHMARK(BM_Scan100)->Arg(0)->Arg(1)->Arg(3);

// Writing 200,000 random keys with compaction on: how many bytes reach the
// disk for each byte of user data (write amplification)?
void BM_FillRandomWithCompaction(benchmark::State& state) {
  for (auto _ : state) {
    BenchDB db(LayoutOptions(1, 10));
    const std::string value(kValueSize, 'v');
    std::mt19937_64 rng(10);
    for (uint64_t i = 0; i < kTableKeys; ++i) db.get()->Put(WriteOptions{}, Key(rng() % (kTableKeys / 2)), value);
    db.get()->Flush();
    db.get()->WaitForCompactions();
    DBStats st = db.get()->GetStats();
    const double user_bytes = static_cast<double>(kTableKeys * (16 + kValueSize));
    state.counters["write_amp"] =
        static_cast<double>(st.flush_bytes_written + st.compaction_bytes_written) / user_bytes;
    state.counters["compactions"] = static_cast<double>(st.compactions);
    state.counters["live_MB"] = static_cast<double>(st.table_bytes) / (1 << 20);
    state.counters["written_MB"] = user_bytes / (1 << 20);
  }
  state.SetItemsProcessed(state.iterations() * static_cast<int64_t>(kTableKeys));
}
BENCHMARK(BM_FillRandomWithCompaction)->Iterations(1)->Unit(benchmark::kMillisecond);

}  // namespace

BENCHMARK_MAIN();
