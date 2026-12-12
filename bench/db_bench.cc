// Benchmarks for StrataKV, using Google Benchmark.
//
// Run from the build folder:
//   ./stratakv_bench
//   ./stratakv_bench --benchmark_filter=Get     (only the read benchmarks)
//
// Keys are 16 bytes and values 100 bytes, the same sizes LevelDB's db_bench
// uses by default, so numbers can be compared side by side later.
#include <benchmark/benchmark.h>
#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <memory>
#include <random>
#include <string>

#include "stratakv/db.h"

namespace {

using stratakv::DB;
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
  BenchDB() {
    std::string tmpl =
        (std::filesystem::temp_directory_path() / "stratakv-bench-XXXXXX").string();
    path_ = ::mkdtemp(tmpl.data());
    if (!DB::Open(Options{}, path_, &db_).ok()) std::abort();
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

}  // namespace

BENCHMARK_MAIN();
