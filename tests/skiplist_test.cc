#include "skiplist.h"

#include <gtest/gtest.h>

#include <atomic>
#include <random>
#include <set>
#include <thread>
#include <vector>

#include "memtable.h"

namespace stratakv {
namespace {

struct IntCmp {
  int operator()(uint64_t a, uint64_t b) const { return a < b ? -1 : (a > b ? 1 : 0); }
};
using IntList = SkipList<uint64_t, IntCmp>;

TEST(SkipListTest, Empty) {
  IntList list(IntCmp{});
  EXPECT_FALSE(list.Contains(10));
  IntList::Iterator it(&list);
  it.SeekToFirst();
  EXPECT_FALSE(it.Valid());
  it.Seek(100);
  EXPECT_FALSE(it.Valid());
}

TEST(SkipListTest, MatchesStdSetOnRandomInserts) {
  IntList list(IntCmp{});
  std::set<uint64_t> model;
  std::mt19937_64 rng(301);
  for (int i = 0; i < 5000; ++i) {
    uint64_t k = rng() % 20000;
    if (model.insert(k).second) list.Insert(k);
  }
  ASSERT_EQ(model.size(), list.size());

  for (uint64_t k = 0; k < 20000; ++k) {
    ASSERT_EQ(model.count(k) == 1, list.Contains(k)) << k;
  }

  // Full scan comes out sorted and complete.
  IntList::Iterator it(&list);
  it.SeekToFirst();
  for (uint64_t expected : model) {
    ASSERT_TRUE(it.Valid());
    ASSERT_EQ(expected, it.key());
    it.Next();
  }
  EXPECT_FALSE(it.Valid());

  // Seek lands on the first key >= target.
  for (uint64_t target = 0; target < 20000; target += 37) {
    it.Seek(target);
    auto m = model.lower_bound(target);
    if (m == model.end()) {
      EXPECT_FALSE(it.Valid());
    } else {
      ASSERT_TRUE(it.Valid());
      EXPECT_EQ(*m, it.key());
    }
  }
}

// One writer inserts increasing keys while readers scan continuously.
// Readers must always see a sorted list, and every key they see must be one
// that was fully inserted. Run under ThreadSanitizer to check the memory
// ordering (see the README).
TEST(SkipListTest, ConcurrentReadersWithOneWriter) {
  IntList list(IntCmp{});
  constexpr uint64_t kKeys = 20000;
  std::atomic<bool> done{false};
  std::atomic<uint64_t> bad{0};

  auto reader = [&] {
    while (!done.load(std::memory_order_acquire)) {
      IntList::Iterator it(&list);
      it.SeekToFirst();
      uint64_t prev = 0;
      bool first = true;
      while (it.Valid()) {
        uint64_t k = it.key();
        if ((!first && k <= prev) || k % 2 != 0 || k >= 2 * kKeys) bad.fetch_add(1);
        prev = k;
        first = false;
        it.Next();
      }
    }
  };

  std::vector<std::thread> readers;
  for (int i = 0; i < 3; ++i) readers.emplace_back(reader);
  for (uint64_t i = 0; i < kKeys; ++i) list.Insert(2 * ((i * 7919) % kKeys));  // shuffled even keys
  done.store(true, std::memory_order_release);
  for (auto& t : readers) t.join();

  EXPECT_EQ(0u, bad.load());
  EXPECT_EQ(kKeys, list.size());
}

TEST(MemTableTest, NewestVersionWinsAndTombstonesHide) {
  MemTable mem;
  std::string v;
  EXPECT_EQ(MemTable::LookupResult::kNotPresent, mem.Get("a", &v));

  mem.Add(1, ValueType::kValue, "a", "v1");
  mem.Add(2, ValueType::kValue, "a", "v2");
  mem.Add(3, ValueType::kValue, "b", "x");
  ASSERT_EQ(MemTable::LookupResult::kFound, mem.Get("a", &v));
  EXPECT_EQ("v2", v);

  mem.Add(4, ValueType::kDeletion, "a", "");
  EXPECT_EQ(MemTable::LookupResult::kDeleted, mem.Get("a", &v));

  mem.Add(5, ValueType::kValue, "a", "v3");
  ASSERT_EQ(MemTable::LookupResult::kFound, mem.Get("a", &v));
  EXPECT_EQ("v3", v);

  // "a" is a prefix of "ab" but a different key.
  EXPECT_EQ(MemTable::LookupResult::kNotPresent, mem.Get("ab", &v));
  EXPECT_EQ(5u, mem.NumEntries());
}

}  // namespace
}  // namespace stratakv
