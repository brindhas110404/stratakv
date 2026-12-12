#include "table.h"

#include <gtest/gtest.h>

#include <fstream>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "internal_key.h"
#include "table_builder.h"
#include "test_util.h"

namespace stratakv {
namespace {

struct Entry {
  std::string user_key;
  SequenceNumber seq;
  ValueType type;
  std::string value;
};

// Builds a table from entries (sorted here into internal-key order).
std::shared_ptr<const Table> BuildTable(const std::string& path, std::vector<Entry> entries,
                                        TableOptions opts = {}) {
  std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
    return CompareInternalKeys(MakeInternalKey(a.user_key, a.seq, a.type),
                               MakeInternalKey(b.user_key, b.seq, b.type)) < 0;
  });
  WritableFile file;
  EXPECT_TRUE(file.Create(path).ok());
  TableBuilder builder(opts, &file);
  for (const auto& e : entries) builder.Add(MakeInternalKey(e.user_key, e.seq, e.type), e.value);
  EXPECT_TRUE(builder.Finish().ok());
  EXPECT_TRUE(file.Sync().ok());
  EXPECT_TRUE(file.Close().ok());

  std::shared_ptr<const Table> table;
  Status s = Table::Open(path, 1, &table);
  EXPECT_TRUE(s.ok()) << s.ToString();
  return table;
}

std::string Lookup(const Table& t, std::string_view key, TableReadStats* stats) {
  Table::LookupResult r;
  std::string v;
  ReadContext ctx;
  ctx.stats = stats;
  Status s = t.Get(key, &r, &v, ctx);
  EXPECT_TRUE(s.ok()) << s.ToString();
  if (r == Table::LookupResult::kDeleted) return "DELETED";
  if (r == Table::LookupResult::kNotPresent) return "NOT_PRESENT";
  return v;
}

std::string K(int i) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "k%06d", i);
  return buf;
}

TEST(InternalKeyTest, OrderIsUserKeyThenNewestFirst) {
  auto a1 = MakeInternalKey("a", 1, ValueType::kValue);
  auto a5 = MakeInternalKey("a", 5, ValueType::kValue);
  auto b1 = MakeInternalKey("b", 1, ValueType::kValue);
  EXPECT_LT(CompareInternalKeys(a5, a1), 0);  // newer first
  EXPECT_LT(CompareInternalKeys(a1, b1), 0);  // then by user key
  EXPECT_LT(CompareInternalKeys(MakeInternalKey("a", kMaxSequenceNumber, ValueType::kValue), a5), 0);

  // ParsedInternalKey points into the string, so the string must outlive it.
  const std::string ikey = MakeInternalKey("key", 42, ValueType::kDeletion);
  ParsedInternalKey p;
  ASSERT_TRUE(ParseInternalKey(ikey, &p));
  EXPECT_EQ("key", p.user_key);
  EXPECT_EQ(42u, p.seq);
  EXPECT_EQ(ValueType::kDeletion, p.type);
}

TEST(TableTest, ManyBlocksEveryKeyFound) {
  test::TempDir dir;
  std::vector<Entry> entries;
  for (int i = 0; i < 5000; ++i) entries.push_back({K(i), static_cast<SequenceNumber>(i + 1), ValueType::kValue, "value" + std::to_string(i)});
  TableOptions opts;
  opts.block_size = 512;  // force many blocks
  auto t = BuildTable(dir.file("t.sst"), entries, opts);
  ASSERT_NE(nullptr, t);
  EXPECT_EQ(5000u, t->num_entries());

  TableReadStats stats;
  for (int i = 0; i < 5000; ++i) ASSERT_EQ("value" + std::to_string(i), Lookup(*t, K(i), &stats)) << i;
  // Keys between, before and after existing ones.
  EXPECT_EQ("NOT_PRESENT", Lookup(*t, "a", &stats));
  EXPECT_EQ("NOT_PRESENT", Lookup(*t, "k000010x", &stats));
  EXPECT_EQ("NOT_PRESENT", Lookup(*t, "zzz", &stats));
}

TEST(TableTest, NewestVersionWinsAndTombstonesAreReported) {
  test::TempDir dir;
  auto t = BuildTable(dir.file("t.sst"),
                      {{"a", 1, ValueType::kValue, "old"},
                       {"a", 7, ValueType::kValue, "new"},
                       {"b", 2, ValueType::kValue, "b-value"},
                       {"b", 9, ValueType::kDeletion, ""},
                       {"c", 3, ValueType::kDeletion, ""},
                       {"c", 4, ValueType::kValue, "c-back"}});
  TableReadStats stats;
  EXPECT_EQ("new", Lookup(*t, "a", &stats));
  EXPECT_EQ("DELETED", Lookup(*t, "b", &stats));
  EXPECT_EQ("c-back", Lookup(*t, "c", &stats));
}

TEST(TableTest, BloomFilterSkipsBlockReadsForMissingKeys) {
  test::TempDir dir;
  std::vector<Entry> entries;
  for (int i = 0; i < 2000; i += 2) entries.push_back({K(i), static_cast<SequenceNumber>(i + 1), ValueType::kValue, "v"});

  for (int bits : {0, 10}) {
    TableOptions opts;
    opts.bloom_bits_per_key = bits;
    auto t = BuildTable(dir.file("t" + std::to_string(bits) + ".sst"), entries, opts);
    EXPECT_EQ(bits > 0, t->has_filter());

    TableReadStats stats;
    for (int i = 1; i < 2000; i += 2) ASSERT_EQ("NOT_PRESENT", Lookup(*t, K(i), &stats));
    if (bits == 0) {
      // Every miss reads a block, except the last probe: it sorts after every
      // key in the file, so the in-memory index rules it out without a read.
      EXPECT_EQ(999u, stats.block_reads.load());
    } else {
      EXPECT_LT(stats.block_reads.load(), 30u);   // ~1% false positives
      EXPECT_EQ(1000u, stats.bloom_checks.load());
    }
  }
}

TEST(TableTest, ForEachReturnsEverythingInOrder) {
  test::TempDir dir;
  std::vector<Entry> entries;
  for (int i = 0; i < 300; ++i) entries.push_back({K(i), static_cast<SequenceNumber>(i + 1), ValueType::kValue, std::to_string(i)});
  TableOptions opts;
  opts.block_size = 256;
  auto t = BuildTable(dir.file("t.sst"), entries, opts);
  int n = 0;
  std::string prev;
  ASSERT_TRUE(t->ForEach([&](std::string_view ikey, std::string_view value) {
                 if (n > 0) EXPECT_LT(CompareInternalKeys(prev, ikey), 0);
                 EXPECT_EQ(std::to_string(n), value);
                 prev.assign(ikey);
                 ++n;
               }).ok());
  EXPECT_EQ(300, n);
}

void FlipByteAt(const std::string& path, std::streamoff offset) {
  std::fstream f(path, std::ios::binary | std::ios::in | std::ios::out);
  f.seekg(offset);
  char c;
  f.read(&c, 1);
  c = static_cast<char>(c ^ 0x40);
  f.seekp(offset);
  f.write(&c, 1);
}

// A damaged data block must be reported, never returned as data.
TEST(TableTest, CorruptDataBlockIsDetected) {
  test::TempDir dir;
  std::vector<Entry> entries;
  for (int i = 0; i < 200; ++i) entries.push_back({K(i), static_cast<SequenceNumber>(i + 1), ValueType::kValue, "some value " + std::to_string(i)});
  TableOptions opts;
  opts.bloom_bits_per_key = 0;
  opts.block_size = 256;  // many small blocks
  BuildTable(dir.file("t.sst"), entries, opts);
  FlipByteAt(dir.file("t.sst"), 1500);  // inside a data block in the middle

  std::shared_ptr<const Table> t;
  ASSERT_TRUE(Table::Open(dir.file("t.sst"), 1, &t).ok());  // index and first block intact
  int corrupt = 0;
  for (int i = 0; i < 200; ++i) {
    Table::LookupResult r;
    std::string v;
    Status s = t->Get(K(i), &r, &v, ReadContext{});
    if (s.IsCorruption()) {
      ++corrupt;
    } else {
      ASSERT_TRUE(s.ok());
      ASSERT_EQ(Table::LookupResult::kFound, r);
      ASSERT_EQ("some value " + std::to_string(i), v) << "wrong data returned for " << K(i);
    }
  }
  EXPECT_GT(corrupt, 0);
}

// Damage in the FIRST block is caught already at Open, because Open reads
// it to learn the file's smallest key.
TEST(TableTest, CorruptFirstBlockFailsOpen) {
  test::TempDir dir;
  std::vector<Entry> entries;
  for (int i = 0; i < 100; ++i) entries.push_back({K(i), static_cast<SequenceNumber>(i + 1), ValueType::kValue, "v"});
  BuildTable(dir.file("t.sst"), entries);
  FlipByteAt(dir.file("t.sst"), 10);
  std::shared_ptr<const Table> t;
  EXPECT_TRUE(Table::Open(dir.file("t.sst"), 1, &t).IsCorruption());
}

TEST(TableTest, TruncatedOrForeignFileIsRejected) {
  test::TempDir dir;
  std::vector<Entry> entries = {{"a", 1, ValueType::kValue, "1"}};
  BuildTable(dir.file("t.sst"), entries);
  std::filesystem::resize_file(dir.file("t.sst"), std::filesystem::file_size(dir.file("t.sst")) - 1);
  std::shared_ptr<const Table> t;
  EXPECT_TRUE(Table::Open(dir.file("t.sst"), 1, &t).IsCorruption());

  { std::ofstream(dir.file("junk.sst")) << std::string(100, 'x'); }
  EXPECT_TRUE(Table::Open(dir.file("junk.sst"), 2, &t).IsCorruption());
}

}  // namespace
}  // namespace stratakv
