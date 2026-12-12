#include "stratakv/db.h"

#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <thread>
#include <vector>

#include "test_util.h"

namespace stratakv {
namespace {

std::unique_ptr<DB> OpenOrDie(const std::string& path) {
  std::unique_ptr<DB> db;
  Status s = DB::Open(Options{}, path, &db);
  EXPECT_TRUE(s.ok()) << s.ToString();
  return db;
}

std::string GetOrNotFound(DB* db, std::string_view key) {
  std::string v;
  Status s = db->Get(key, &v);
  if (s.IsNotFound()) return "NOT_FOUND";
  EXPECT_TRUE(s.ok()) << s.ToString();
  return v;
}

TEST(DBTest, PutGetDeleteOverwrite) {
  test::TempDir dir;
  auto db = OpenOrDie(dir.path());
  WriteOptions wo;

  EXPECT_EQ("NOT_FOUND", GetOrNotFound(db.get(), "k"));
  ASSERT_TRUE(db->Put(wo, "k", "v1").ok());
  EXPECT_EQ("v1", GetOrNotFound(db.get(), "k"));
  ASSERT_TRUE(db->Put(wo, "k", "v2").ok());
  EXPECT_EQ("v2", GetOrNotFound(db.get(), "k"));
  ASSERT_TRUE(db->Delete(wo, "k").ok());
  EXPECT_EQ("NOT_FOUND", GetOrNotFound(db.get(), "k"));
  ASSERT_TRUE(db->Delete(wo, "never-existed").ok());
  ASSERT_TRUE(db->Put(wo, "k", "v3").ok());
  EXPECT_EQ("v3", GetOrNotFound(db.get(), "k"));
}

TEST(DBTest, EmptyAndBinaryKeysAndValues) {
  test::TempDir dir;
  std::string bin_key("a\0b", 3), bin_val("\0\xff\0", 3);
  {
    auto db = OpenOrDie(dir.path());
    ASSERT_TRUE(db->Put({}, "", "empty key").ok());
    ASSERT_TRUE(db->Put({}, "empty value", "").ok());
    ASSERT_TRUE(db->Put({}, bin_key, bin_val).ok());
  }
  auto db = OpenOrDie(dir.path());
  EXPECT_EQ("empty key", GetOrNotFound(db.get(), ""));
  EXPECT_EQ("", GetOrNotFound(db.get(), "empty value"));
  EXPECT_EQ(bin_val, GetOrNotFound(db.get(), bin_key));
  EXPECT_EQ("NOT_FOUND", GetOrNotFound(db.get(), "a"));  // prefix of bin_key
}

// Random operations checked against std::map, with reopens in between, so
// recovery is exercised many times.
TEST(DBTest, RandomOpsMatchModelAcrossReopens) {
  test::TempDir dir;
  std::map<std::string, std::string> model;
  std::mt19937 rng(42);

  for (int round = 0; round < 5; ++round) {
    auto db = OpenOrDie(dir.path());
    for (const auto& [k, v] : model) ASSERT_EQ(v, GetOrNotFound(db.get(), k)) << "round " << round;

    for (int i = 0; i < 2000; ++i) {
      std::string key = "key" + std::to_string(rng() % 500);
      if (rng() % 4 == 0) {
        ASSERT_TRUE(db->Delete({}, key).ok());
        model.erase(key);
      } else {
        std::string value = "v" + std::to_string(rng()) + std::string(rng() % 50, 'z');
        ASSERT_TRUE(db->Put({}, key, value).ok());
        model[key] = value;
      }
    }
    for (int k = 0; k < 500; ++k) {
      std::string key = "key" + std::to_string(k);
      auto it = model.find(key);
      ASSERT_EQ(it == model.end() ? "NOT_FOUND" : it->second, GetOrNotFound(db.get(), key));
    }
  }
}

TEST(DBTest, SyncWritesWork) {
  test::TempDir dir;
  {
    auto db = OpenOrDie(dir.path());
    WriteOptions wo;
    wo.sync = true;
    for (int i = 0; i < 20; ++i) ASSERT_TRUE(db->Put(wo, "k" + std::to_string(i), "v").ok());
  }
  auto db = OpenOrDie(dir.path());
  EXPECT_EQ("v", GetOrNotFound(db.get(), "k19"));
}

TEST(DBTest, SecondOpenOfSameDirectoryFails) {
  test::TempDir dir;
  auto db = OpenOrDie(dir.path());
  std::unique_ptr<DB> second;
  Status s = DB::Open(Options{}, dir.path(), &second);
  EXPECT_TRUE(s.IsIOError()) << s.ToString();
  EXPECT_EQ(nullptr, second);

  db.reset();  // closing releases the lock
  EXPECT_TRUE(DB::Open(Options{}, dir.path(), &second).ok());
}

TEST(DBTest, CreateIfMissingFalse) {
  test::TempDir dir;
  Options opts;
  opts.create_if_missing = false;
  std::unique_ptr<DB> db;
  EXPECT_TRUE(DB::Open(opts, dir.path() + "/missing", &db).IsInvalidArgument());
}

// A torn tail (crash mid-write) is cut off on open, and writes made after
// recovery must survive the next reopen, not get stuck behind the garbage.
TEST(DBTest, RecoversFromTornTailAndKeepsLaterWrites) {
  test::TempDir dir;
  {
    auto db = OpenOrDie(dir.path());
    ASSERT_TRUE(db->Put({}, "a", "1").ok());
    ASSERT_TRUE(db->Put({}, "b", "2").ok());
  }
  {
    std::string log = dir.LogFile();
    ASSERT_FALSE(log.empty());
    std::ofstream f(log, std::ios::binary | std::ios::app);
    f << "half a record";
  }
  {
    auto db = OpenOrDie(dir.path());
    EXPECT_EQ("1", GetOrNotFound(db.get(), "a"));
    EXPECT_EQ("2", GetOrNotFound(db.get(), "b"));
    ASSERT_TRUE(db->Put({}, "c", "3").ok());
  }
  auto db = OpenOrDie(dir.path());
  EXPECT_EQ("3", GetOrNotFound(db.get(), "c"));
}

// Readers run with no lock while one thread writes.
TEST(DBTest, ConcurrentReadsDuringWrites) {
  test::TempDir dir;
  auto db = OpenOrDie(dir.path());
  constexpr int kKeys = 3000;
  std::atomic<bool> done{false};
  std::atomic<int> errors{0};

  std::vector<std::thread> readers;
  for (int t = 0; t < 3; ++t) {
    readers.emplace_back([&] {
      std::string v;
      while (!done.load()) {
        for (int i = 0; i < kKeys; i += 17) {
          std::string key = "k" + std::to_string(i);
          Status s = db->Get(key, &v);
          // A key is either not written yet, or holds exactly its value.
          if (s.ok() ? v != "v" + std::to_string(i) : !s.IsNotFound()) errors.fetch_add(1);
        }
      }
    });
  }
  for (int i = 0; i < kKeys; ++i) {
    ASSERT_TRUE(db->Put({}, "k" + std::to_string(i), "v" + std::to_string(i)).ok());
  }
  done.store(true);
  for (auto& t : readers) t.join();
  EXPECT_EQ(0, errors.load());
}

}  // namespace
}  // namespace stratakv
