// Stage 3: range scans with DB::NewIterator, and the internal iterators.
#include <gtest/gtest.h>

#include <map>
#include <random>
#include <vector>

#include "internal_key.h"
#include "iterator.h"
#include "memtable.h"
#include "stratakv/db.h"
#include "test_util.h"

namespace stratakv {
namespace {

Options Tiny() {
  Options o;
  o.write_buffer_size = 8 * 1024;
  o.block_size = 512;
  o.l0_compaction_trigger = 4;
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

std::string K(int i) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "k%06d", i);
  return buf;
}

// Everything an iterator returns, from its current position to the end.
std::vector<std::pair<std::string, std::string>> Drain(Iterator* it) {
  std::vector<std::pair<std::string, std::string>> out;
  for (; it->Valid(); it->Next()) out.emplace_back(std::string(it->key()), std::string(it->value()));
  EXPECT_TRUE(it->status().ok()) << it->status().ToString();
  return out;
}

std::vector<std::pair<std::string, std::string>> FromMap(
    const std::map<std::string, std::string>& m,
    std::map<std::string, std::string>::const_iterator from) {
  return {from, m.end()};
}

TEST(MergingIteratorTest, MergesSortedChildren) {
  MemTable a, b, c;
  a.Add(1, ValueType::kValue, "apple", "1");
  a.Add(4, ValueType::kValue, "melon", "4");
  b.Add(2, ValueType::kValue, "banana", "2");
  b.Add(5, ValueType::kValue, "apple", "5");  // newer version of apple
  c.Add(3, ValueType::kDeletion, "cherry", "");

  std::vector<std::unique_ptr<InternalIterator>> kids;
  kids.push_back(a.NewInternalIterator());
  kids.push_back(b.NewInternalIterator());
  kids.push_back(c.NewInternalIterator());
  auto it = NewMergingIterator(std::move(kids));

  std::vector<std::string> seen;
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    ParsedInternalKey p;
    ASSERT_TRUE(ParseInternalKey(it->key(), &p));
    seen.push_back(std::string(p.user_key) + "@" + std::to_string(p.seq));
  }
  // Sorted by user key, and newest first within a key.
  EXPECT_EQ((std::vector<std::string>{"apple@5", "apple@1", "banana@2", "cherry@3", "melon@4"}), seen);
}

TEST(DBIteratorTest, EmptyDatabase) {
  test::TempDir dir;
  auto db = OpenOrDie(dir.path());
  auto it = db->NewIterator();
  it->SeekToFirst();
  EXPECT_FALSE(it->Valid());
  it->Seek("anything");
  EXPECT_FALSE(it->Valid());
  EXPECT_TRUE(it->status().ok());
}

TEST(DBIteratorTest, NewestValuesOnlyAndDeletesHidden) {
  test::TempDir dir;
  auto db = OpenOrDie(dir.path());
  ASSERT_TRUE(db->Put({}, "a", "1").ok());
  ASSERT_TRUE(db->Put({}, "b", "old").ok());
  ASSERT_TRUE(db->Flush().ok());
  ASSERT_TRUE(db->Put({}, "b", "new").ok());
  ASSERT_TRUE(db->Put({}, "c", "3").ok());
  ASSERT_TRUE(db->Delete({}, "a").ok());
  ASSERT_TRUE(db->Put({}, "d", "4").ok());
  ASSERT_TRUE(db->Delete({}, "d").ok());

  auto it = db->NewIterator();
  it->SeekToFirst();
  EXPECT_EQ((std::vector<std::pair<std::string, std::string>>{{"b", "new"}, {"c", "3"}}), Drain(it.get()));
}

// Range scans over data spread across the memtable, level 0 and deeper
// levels must match std::map exactly, from the start and from any Seek.
TEST(DBIteratorTest, ScansMatchModelAcrossAllLayers) {
  test::TempDir dir;
  std::map<std::string, std::string> model;
  std::mt19937 rng(21);
  auto db = OpenOrDie(dir.path());
  for (int i = 0; i < 12000; ++i) {
    std::string key = K(static_cast<int>(rng() % 3000));
    if (rng() % 5 == 0) {
      ASSERT_TRUE(db->Delete({}, key).ok());
      model.erase(key);
    } else {
      std::string value = "v" + std::to_string(i);
      ASSERT_TRUE(db->Put({}, key, value).ok());
      model[key] = value;
    }
  }
  DBStats st = db->GetStats();
  ASSERT_GT(st.compactions, 0u);  // data really is spread over levels

  auto it = db->NewIterator();
  it->SeekToFirst();
  ASSERT_EQ(FromMap(model, model.begin()), Drain(it.get()));

  for (int probe = 0; probe < 200; ++probe) {
    std::string target = K(static_cast<int>(rng() % 3100)) + (probe % 3 == 0 ? "x" : "");
    it->Seek(target);
    auto expected = FromMap(model, model.lower_bound(target));
    expected.resize(std::min<size_t>(expected.size(), 20));
    auto got = Drain(it.get());
    got.resize(std::min<size_t>(got.size(), 20));
    ASSERT_EQ(expected, got) << "seek " << target;
  }
}

// An iterator shows the database as it was when the iterator was created,
// no matter what happens afterwards: writes, deletes, flushes, compactions
// that delete the very files the iterator is reading.
TEST(DBIteratorTest, SnapshotIsolation) {
  test::TempDir dir;
  auto db = OpenOrDie(dir.path());
  std::map<std::string, std::string> before;
  for (int i = 0; i < 2000; ++i) {
    ASSERT_TRUE(db->Put({}, K(i), "before" + std::to_string(i)).ok());
    before[K(i)] = "before" + std::to_string(i);
  }
  auto it = db->NewIterator();

  // Change everything after the snapshot.
  for (int i = 0; i < 2000; ++i) {
    if (i % 2 == 0) {
      ASSERT_TRUE(db->Delete({}, K(i)).ok());
    } else {
      ASSERT_TRUE(db->Put({}, K(i), "after").ok());
    }
  }
  for (int i = 2000; i < 6000; ++i) ASSERT_TRUE(db->Put({}, K(i), "new").ok());
  ASSERT_TRUE(db->Flush().ok());
  ASSERT_TRUE(db->WaitForCompactions().ok());
  ASSERT_GT(db->GetStats().compactions, 0u);

  it->SeekToFirst();
  EXPECT_EQ(FromMap(before, before.begin()), Drain(it.get()));

  // A new iterator sees the new state.
  auto now = db->NewIterator();
  now->SeekToFirst();
  auto all = Drain(now.get());
  EXPECT_EQ(1000u + 4000u, all.size());
  EXPECT_EQ(K(1), all[0].first);
  EXPECT_EQ("after", all[0].second);
}

TEST(DBIteratorTest, ScanSurvivesReopen) {
  test::TempDir dir;
  {
    auto db = OpenOrDie(dir.path());
    for (int i = 0; i < 3000; i += 3) ASSERT_TRUE(db->Put({}, K(i), std::to_string(i)).ok());
  }
  auto db = OpenOrDie(dir.path());
  auto it = db->NewIterator();
  it->Seek(K(1500));
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(K(1500), it->key());
  it->Next();
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(K(1503), it->key());
  it->Seek(K(2999) + "z");
  EXPECT_FALSE(it->Valid());
}

}  // namespace
}  // namespace stratakv
