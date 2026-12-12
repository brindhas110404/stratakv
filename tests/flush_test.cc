// Stage 2: memtable flushes to table files, reads across memory and files,
// MANIFEST-driven recovery and cleanup.
#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <map>
#include <algorithm>
#include <random>
#include <thread>
#include <vector>

#include "stratakv/db.h"
#include "test_util.h"

namespace stratakv {
namespace {

// These tests check Stage 2 behaviour (flushes and level-0 files), so they
// turn compaction off by setting a trigger that is never reached.
Options NoCompaction(Options o = Options{}) {
  o.l0_compaction_trigger = 1000000;
  o.l0_stop_writes_trigger = 1000001;
  return o;
}

Options SmallBuffer(size_t bytes = 16 * 1024) {
  Options o;
  o.write_buffer_size = bytes;
  o.block_size = 1024;
  return NoCompaction(o);
}

std::unique_ptr<DB> OpenOrDie(const std::string& path, const Options& o = SmallBuffer()) {
  std::unique_ptr<DB> db;
  Status s = DB::Open(o, path, &db);
  EXPECT_TRUE(s.ok()) << s.ToString();
  return db;
}

std::string Get(DB* db, std::string_view key) {
  std::string v;
  Status s = db->Get(key, &v);
  if (s.IsNotFound()) return "NOT_FOUND";
  EXPECT_TRUE(s.ok()) << s.ToString();
  return s.ok() ? v : "ERROR:" + s.ToString();
}

std::string K(int i) { return "key" + std::to_string(i); }
std::string V(int i) { return "value-" + std::to_string(i) + std::string(40, 'x'); }

TEST(FlushTest, WritesSpillIntoTableFilesAndSurviveReopen) {
  test::TempDir dir;
  {
    auto db = OpenOrDie(dir.path());
    for (int i = 0; i < 5000; ++i) ASSERT_TRUE(db->Put({}, K(i), V(i)).ok());
    DBStats st = db->GetStats();
    EXPECT_GT(st.num_tables, 5u);
    EXPECT_EQ(st.num_tables, st.flushes);
    for (int i = 0; i < 5000; ++i) ASSERT_EQ(V(i), Get(db.get(), K(i))) << i;
  }
  // On disk: the MANIFEST, one log, and one .sst per table.
  EXPECT_TRUE(std::filesystem::exists(dir.file("MANIFEST")));
  EXPECT_EQ(1u, dir.FilesWithExtension(".log").size());

  auto db = OpenOrDie(dir.path());
  EXPECT_EQ(db->GetStats().num_tables, dir.FilesWithExtension(".sst").size());
  for (int i = 0; i < 5000; ++i) ASSERT_EQ(V(i), Get(db.get(), K(i))) << i;
}

TEST(FlushTest, ExplicitFlushAndEmptyFlush) {
  test::TempDir dir;
  auto db = OpenOrDie(dir.path(), NoCompaction());
  ASSERT_TRUE(db->Flush().ok());  // empty: no table
  EXPECT_EQ(0u, db->GetStats().num_tables);
  ASSERT_TRUE(db->Put({}, "a", "1").ok());
  ASSERT_TRUE(db->Flush().ok());
  ASSERT_TRUE(db->Flush().ok());  // memtable empty again: still one table
  EXPECT_EQ(1u, db->GetStats().num_tables);
  EXPECT_EQ("1", Get(db.get(), "a"));
}

// A deletion must hide older values whether the value and the tombstone
// are in memory, in the same file, or in different files.
TEST(FlushTest, DeletesHideValuesInOlderLayers) {
  test::TempDir dir;
  {
    auto db = OpenOrDie(dir.path(), NoCompaction());
    ASSERT_TRUE(db->Put({}, "a", "in-table-1").ok());
    ASSERT_TRUE(db->Flush().ok());

    ASSERT_TRUE(db->Delete({}, "a").ok());  // tombstone in memory, value on disk
    EXPECT_EQ("NOT_FOUND", Get(db.get(), "a"));

    ASSERT_TRUE(db->Flush().ok());          // tombstone in a newer file
    EXPECT_EQ("NOT_FOUND", Get(db.get(), "a"));
  }
  {
    auto db = OpenOrDie(dir.path(), NoCompaction());
    EXPECT_EQ("NOT_FOUND", Get(db.get(), "a"));
    ASSERT_TRUE(db->Put({}, "a", "back").ok());
    EXPECT_EQ("back", Get(db.get(), "a"));
    ASSERT_TRUE(db->Flush().ok());
  }
  auto db = OpenOrDie(dir.path(), NoCompaction());
  EXPECT_EQ("back", Get(db.get(), "a"));
  EXPECT_EQ(3u, db->GetStats().num_tables);
}

TEST(FlushTest, NewestValueWinsAcrossManyFiles) {
  test::TempDir dir;
  auto db = OpenOrDie(dir.path(), NoCompaction());
  for (int round = 0; round < 10; ++round) {
    for (int i = 0; i < 100; i += round + 1) {
      ASSERT_TRUE(db->Put({}, K(i), "round" + std::to_string(round)).ok());
    }
    ASSERT_TRUE(db->Flush().ok());
  }
  // Key i was last written in the largest round r with i % (r+1) == 0.
  for (int i = 0; i < 100; ++i) {
    int last = 0;
    for (int r = 0; r < 10; ++r) if (i % (r + 1) == 0) last = r;
    ASSERT_EQ("round" + std::to_string(last), Get(db.get(), K(i))) << i;
  }
}

// Random puts and deletes against std::map with a tiny write buffer, so data
// is spread over the memtable and many files, with reopens in between.
TEST(FlushTest, RandomOpsMatchModelAcrossFlushesAndReopens) {
  test::TempDir dir;
  std::map<std::string, std::string> model;
  std::mt19937 rng(7);
  for (int round = 0; round < 6; ++round) {
    auto db = OpenOrDie(dir.path(), SmallBuffer(8 * 1024));
    for (const auto& [k, v] : model) ASSERT_EQ(v, Get(db.get(), k)) << "round " << round;
    for (int i = 0; i < 3000; ++i) {
      std::string key = K(static_cast<int>(rng() % 800));
      if (rng() % 3 == 0) {
        ASSERT_TRUE(db->Delete({}, key).ok());
        model.erase(key);
      } else {
        std::string value = std::to_string(rng()) + std::string(rng() % 64, 'v');
        ASSERT_TRUE(db->Put({}, key, value).ok());
        model[key] = value;
      }
    }
    for (int k = 0; k < 800; ++k) {
      auto it = model.find(K(k));
      ASSERT_EQ(it == model.end() ? "NOT_FOUND" : it->second, Get(db.get(), K(k)));
    }
  }
}

// Files the MANIFEST does not list are leftovers of an interrupted flush.
TEST(FlushTest, OrphanFilesAreRemovedOnOpen) {
  test::TempDir dir;
  {
    auto db = OpenOrDie(dir.path(), NoCompaction());
    ASSERT_TRUE(db->Put({}, "keep", "me").ok());
    ASSERT_TRUE(db->Flush().ok());
    ASSERT_TRUE(db->Put({}, "and", "me too").ok());
  }
  { std::ofstream(dir.file("000999.sst")) << "half-written table"; }
  { std::ofstream(dir.file("000998.log")) << "unused log"; }
  { std::ofstream(dir.file("MANIFEST.tmp")) << "half-written manifest"; }
  { std::ofstream(dir.file("notes.txt")) << "not ours"; }

  auto db = OpenOrDie(dir.path(), NoCompaction());
  EXPECT_EQ("me", Get(db.get(), "keep"));
  EXPECT_EQ("me too", Get(db.get(), "and"));
  EXPECT_FALSE(std::filesystem::exists(dir.file("000999.sst")));
  EXPECT_FALSE(std::filesystem::exists(dir.file("000998.log")));
  EXPECT_FALSE(std::filesystem::exists(dir.file("MANIFEST.tmp")));
  EXPECT_TRUE(std::filesystem::exists(dir.file("notes.txt")));  // unknown files are left alone
}

// Missing or damaged metadata must stop Open, not silently lose data.
TEST(FlushTest, DamagedManifestOrMissingTableFailsOpen) {
  test::TempDir dir;
  {
    auto db = OpenOrDie(dir.path(), NoCompaction());
    ASSERT_TRUE(db->Put({}, "a", "1").ok());
    ASSERT_TRUE(db->Flush().ok());
  }
  auto ssts = dir.FilesWithExtension(".sst");
  ASSERT_EQ(1u, ssts.size());
  std::filesystem::rename(dir.file(ssts[0]), dir.file("moved-away"));
  std::unique_ptr<DB> db;
  EXPECT_FALSE(DB::Open(NoCompaction(), dir.path(), &db).ok());
  std::filesystem::rename(dir.file("moved-away"), dir.file(ssts[0]));

  {
    std::fstream f(dir.file("MANIFEST"), std::ios::in | std::ios::out | std::ios::binary);
    f.seekp(5);
    f.put('#');
  }
  Status s = DB::Open(NoCompaction(), dir.path(), &db);
  EXPECT_TRUE(s.IsCorruption()) << s.ToString();
}

TEST(FlushTest, BloomFiltersSkipFilesForMissingKeys) {
  test::TempDir dir;
  auto db = OpenOrDie(dir.path());
  // Random insertion order, so every file's key range spans nearly all keys.
  std::vector<int> order(4000);
  for (int i = 0; i < 4000; ++i) order[i] = i;
  std::shuffle(order.begin(), order.end(), std::mt19937(9));
  for (int i : order) ASSERT_TRUE(db->Put({}, K(i), V(i)).ok());
  ASSERT_TRUE(db->Flush().ok());
  DBStats before = db->GetStats();
  ASSERT_GT(before.num_tables, 5u);

  // Missing keys INSIDE every file's key range ("key12~" sorts between
  // "key12" and "key13"), so files cannot be skipped by range alone and the
  // Bloom filter has to decide.
  for (int i = 1000; i < 2000; ++i) ASSERT_EQ("NOT_FOUND", Get(db.get(), K(i) + "~"));
  DBStats after = db->GetStats();
  uint64_t checks = after.bloom_checks - before.bloom_checks;
  uint64_t skips = after.bloom_skips - before.bloom_skips;
  // At most one filter check per file per lookup; nearly every file is
  // asked (a few files' ranges happen to miss a given key).
  EXPECT_LE(checks, 1000u * before.num_tables);
  EXPECT_GT(checks, 1000u * before.num_tables * 9 / 10);
  EXPECT_GT(skips, checks * 95 / 100);           // and almost always skipped
}

// Readers run with no lock while the writer flushes and swaps versions.
// Run under ThreadSanitizer to check the version hand-off.
TEST(FlushTest, ConcurrentReadsDuringFlushes) {
  test::TempDir dir;
  auto db = OpenOrDie(dir.path(), SmallBuffer(4 * 1024));
  constexpr int kKeys = 4000;
  std::atomic<bool> done{false};
  std::atomic<int> errors{0};

  std::vector<std::thread> readers;
  for (int t = 0; t < 3; ++t) {
    readers.emplace_back([&, t] {
      std::string v;
      while (!done.load()) {
        for (int i = t; i < kKeys; i += 13) {
          Status s = db->Get(K(i), &v);
          if (s.ok() ? v != V(i) : !s.IsNotFound()) errors.fetch_add(1);
        }
      }
    });
  }
  for (int i = 0; i < kKeys; ++i) ASSERT_TRUE(db->Put({}, K(i), V(i)).ok());
  done.store(true);
  for (auto& th : readers) th.join();
  EXPECT_EQ(0, errors.load());
  EXPECT_GT(db->GetStats().flushes, 10u);
}

}  // namespace
}  // namespace stratakv
