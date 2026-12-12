// Stage 3: leveled compaction in a background thread.
#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <map>
#include <random>
#include <set>
#include <thread>
#include <vector>

#include "manifest.h"
#include "stratakv/db.h"
#include "table.h"
#include "test_util.h"

namespace stratakv {
namespace {

// Tiny sizes so a few thousand writes produce many flushes and compactions
// across several levels.
Options Tiny() {
  Options o;
  o.write_buffer_size = 8 * 1024;
  o.block_size = 1024;
  o.l0_compaction_trigger = 4;
  o.l0_stop_writes_trigger = 12;
  o.target_file_size = 16 * 1024;
  o.max_bytes_for_level_base = 64 * 1024;
  return o;
}

std::unique_ptr<DB> OpenOrDie(const std::string& path, const Options& o = Tiny()) {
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

std::string K(uint64_t i) {
  char buf[24];
  std::snprintf(buf, sizeof(buf), "key%08llu", static_cast<unsigned long long>(i));
  return buf;
}

uint64_t FilesBelowLevel0(const DBStats& st) {
  uint64_t n = 0;
  for (size_t l = 1; l < st.files_per_level.size(); ++l) n += st.files_per_level[l];
  return n;
}

// Checks the on-disk structure against the rules of a leveled LSM tree:
//   * every file the MANIFEST lists exists, and no unlisted .sst is left behind
//   * in every level >= 1, files are sorted and their key ranges do not overlap
void CheckLevelInvariants(const test::TempDir& dir) {
  ManifestState st;
  bool exists = false;
  ASSERT_TRUE(ReadManifest(dir.path(), &st, &exists).ok());
  ASSERT_TRUE(exists);

  std::set<std::string> listed;
  for (int level = 0; level < kNumLevels; ++level) {
    std::vector<std::shared_ptr<const Table>> tables;
    for (uint64_t n : st.levels[level]) {
      listed.insert(TableFileName(n));
      std::shared_ptr<const Table> t;
      ASSERT_TRUE(Table::Open(dir.file(TableFileName(n)), n, &t).ok()) << TableFileName(n);
      tables.push_back(t);
    }
    if (level == 0) continue;
    std::sort(tables.begin(), tables.end(), [](const auto& a, const auto& b) {
      return a->smallest_user_key() < b->smallest_user_key();
    });
    for (size_t i = 1; i < tables.size(); ++i) {
      ASSERT_LT(tables[i - 1]->largest_user_key(), tables[i]->smallest_user_key())
          << "overlapping files in level " << level;
    }
  }
  for (const auto& f : dir.FilesWithExtension(".sst")) {
    EXPECT_TRUE(listed.count(f)) << "leaked file not in MANIFEST: " << f;
  }
}

TEST(CompactionTest, DataSurvivesAndMovesToDeeperLevels) {
  test::TempDir dir;
  std::map<std::string, std::string> model;
  std::mt19937_64 rng(11);
  {
    auto db = OpenOrDie(dir.path());
    for (int i = 0; i < 20000; ++i) {
      std::string k = K(rng() % 5000), v = "v" + std::to_string(i) + std::string(30, 'x');
      ASSERT_TRUE(db->Put({}, k, v).ok());
      model[k] = v;
    }
    ASSERT_TRUE(db->WaitForCompactions().ok());
    DBStats st = db->GetStats();
    EXPECT_GT(st.compactions, 5u);
    EXPECT_LT(st.files_per_level[0], 4u);  // level 0 was drained
    EXPECT_GT(FilesBelowLevel0(st), 0u);
    for (const auto& [k, v] : model) ASSERT_EQ(v, Get(db.get(), k)) << k;
  }
  CheckLevelInvariants(dir);

  auto db = OpenOrDie(dir.path());
  for (const auto& [k, v] : model) ASSERT_EQ(v, Get(db.get(), k)) << k;
}

// Overwritten values and deleted keys must not stay on disk forever.
TEST(CompactionTest, OverwritesAndDeletesReclaimSpace) {
  test::TempDir dir;
  auto db = OpenOrDie(dir.path());
  const std::string value(1000, 'v');
  constexpr int kKeys = 500;
  uint64_t bytes_written = 0;
  for (int round = 0; round < 5; ++round) {
    for (int i = 0; i < kKeys; ++i) {
      ASSERT_TRUE(db->Put({}, K(i), value + std::to_string(round)).ok());
      bytes_written += 1000;
    }
  }
  for (int i = 0; i < kKeys; i += 2) ASSERT_TRUE(db->Delete({}, K(i)).ok());
  ASSERT_TRUE(db->Flush().ok());
  ASSERT_TRUE(db->WaitForCompactions().ok());

  DBStats st = db->GetStats();
  // 2.5 MB written, 250 KB still live. Without compaction all of it would
  // still be on disk.
  EXPECT_GT(st.compaction_entries_dropped, 0u);
  EXPECT_LT(st.table_bytes, bytes_written / 2)
      << "table bytes " << st.table_bytes << " of " << bytes_written << " written";
  for (int i = 0; i < kKeys; ++i) {
    ASSERT_EQ(i % 2 == 0 ? "NOT_FOUND" : value + "4", Get(db.get(), K(i))) << i;
  }
}

TEST(CompactionTest, RandomOpsMatchModelAcrossReopens) {
  test::TempDir dir;
  std::map<std::string, std::string> model;
  std::mt19937 rng(3);
  for (int round = 0; round < 5; ++round) {
    auto db = OpenOrDie(dir.path());
    for (const auto& [k, v] : model) ASSERT_EQ(v, Get(db.get(), k)) << "round " << round;
    for (int i = 0; i < 5000; ++i) {
      std::string key = K(rng() % 1500);
      if (rng() % 4 == 0) {
        ASSERT_TRUE(db->Delete({}, key).ok());
        model.erase(key);
      } else {
        std::string value = std::to_string(rng()) + std::string(rng() % 80, 'v');
        ASSERT_TRUE(db->Put({}, key, value).ok());
        model[key] = value;
      }
    }
    if (round % 2 == 0) ASSERT_TRUE(db->WaitForCompactions().ok());
    for (uint64_t k = 0; k < 1500; ++k) {
      auto it = model.find(K(k));
      ASSERT_EQ(it == model.end() ? "NOT_FOUND" : it->second, Get(db.get(), K(k))) << K(k);
    }
  }
  CheckLevelInvariants(dir);
}

// A database written by Stage 2 code (everything in level 0) is compacted
// into levels when opened by Stage 3 code.
TEST(CompactionTest, OldLevelZeroOnlyDatabaseGetsCompacted) {
  test::TempDir dir;
  Options no_compaction = Tiny();
  no_compaction.l0_compaction_trigger = 1000000;
  no_compaction.l0_stop_writes_trigger = 1000001;
  {
    auto db = OpenOrDie(dir.path(), no_compaction);
    for (int i = 0; i < 6000; ++i) ASSERT_TRUE(db->Put({}, K(i), "value" + std::to_string(i)).ok());
    ASSERT_GT(db->GetStats().files_per_level[0], 10u);
  }
  auto db = OpenOrDie(dir.path());
  ASSERT_TRUE(db->WaitForCompactions().ok());
  EXPECT_LT(db->GetStats().files_per_level[0], 4u);
  for (int i = 0; i < 6000; ++i) ASSERT_EQ("value" + std::to_string(i), Get(db.get(), K(i)));
}

// Readers and the writer run while the background thread compacts and
// deletes files. Run under ThreadSanitizer to check the hand-offs.
TEST(CompactionTest, ConcurrentReadsDuringCompactions) {
  test::TempDir dir;
  auto db = OpenOrDie(dir.path());
  constexpr int kKeys = 6000;
  std::atomic<bool> done{false};
  std::atomic<int> errors{0};

  std::vector<std::thread> readers;
  for (int t = 0; t < 3; ++t) {
    readers.emplace_back([&, t] {
      std::string v;
      while (!done.load()) {
        for (int i = t; i < kKeys; i += 17) {
          Status s = db->Get(K(i), &v);
          // Each key is written once with value "v<i>", so a reader may see
          // NotFound (not yet written) or exactly that value.
          if (s.ok() ? v != "v" + std::to_string(i) : !s.IsNotFound()) errors.fetch_add(1);
        }
      }
    });
  }
  for (int i = 0; i < kKeys; ++i) ASSERT_TRUE(db->Put({}, K(i), "v" + std::to_string(i)).ok());
  ASSERT_TRUE(db->WaitForCompactions().ok());
  done.store(true);
  for (auto& th : readers) th.join();
  EXPECT_EQ(0, errors.load());
  EXPECT_GT(db->GetStats().compactions, 3u);
}

// Closing the database while a compaction is in progress must be quick and
// leave a database that opens cleanly with all data.
TEST(CompactionTest, CloseDuringCompactionIsSafe) {
  test::TempDir dir;
  for (int round = 0; round < 5; ++round) {
    auto db = OpenOrDie(dir.path());
    for (int i = 0; i < 3000; ++i) {
      ASSERT_TRUE(db->Put({}, K(round * 3000 + i), "r" + std::to_string(round)).ok());
    }
    // No WaitForCompactions: destroy while the background thread is busy.
  }
  auto db = OpenOrDie(dir.path());
  for (int round = 0; round < 5; ++round) {
    for (int i = 0; i < 3000; i += 7) {
      ASSERT_EQ("r" + std::to_string(round), Get(db.get(), K(round * 3000 + i)));
    }
  }
  ASSERT_TRUE(db->WaitForCompactions().ok());
  db.reset();
  CheckLevelInvariants(dir);
}

TEST(CompactionTest, InvalidOptionsAreRejected) {
  test::TempDir dir;
  std::unique_ptr<DB> db;
  Options o;
  o.l0_stop_writes_trigger = o.l0_compaction_trigger;
  EXPECT_TRUE(DB::Open(o, dir.path(), &db).IsInvalidArgument());
  o = Options{};
  o.level_size_multiplier = 1;
  EXPECT_TRUE(DB::Open(o, dir.path(), &db).IsInvalidArgument());
}

}  // namespace
}  // namespace stratakv
