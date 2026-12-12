#include "block_cache.h"

#include <gtest/gtest.h>

#include "stratakv/db.h"
#include "test_util.h"

namespace stratakv {
namespace {

BlockCache::Block MakeBlock(size_t size, char c = 'b') {
  return std::make_shared<const std::string>(size, c);
}

TEST(BlockCacheTest, HitAndMiss) {
  BlockCache cache(1 << 20);
  EXPECT_EQ(nullptr, cache.Lookup(1, 0));
  cache.Insert(1, 0, MakeBlock(100, 'x'));
  auto b = cache.Lookup(1, 0);
  ASSERT_NE(nullptr, b);
  EXPECT_EQ(std::string(100, 'x'), *b);
  EXPECT_EQ(nullptr, cache.Lookup(1, 4096));  // other offset
  EXPECT_EQ(nullptr, cache.Lookup(2, 0));     // other file
  EXPECT_EQ(1u, cache.hits());
  EXPECT_EQ(3u, cache.misses());
}

TEST(BlockCacheTest, ReplacingAnEntryKeepsTheChargeRight) {
  BlockCache cache(1 << 20);
  cache.Insert(1, 0, MakeBlock(100));
  cache.Insert(1, 0, MakeBlock(300));
  EXPECT_EQ(300u, cache.TotalCharge());
  EXPECT_EQ(300u, cache.Lookup(1, 0)->size());
}

TEST(BlockCacheTest, StaysWithinCapacity) {
  BlockCache cache(64 * 1024);
  for (uint64_t i = 0; i < 1000; ++i) cache.Insert(i, 0, MakeBlock(1024));
  // Each of the 16 shards may go over its share by at most one block.
  EXPECT_LE(cache.TotalCharge(), 64u * 1024 + 16 * 1024);
  EXPECT_GT(cache.TotalCharge(), 32u * 1024);
}

// LRU: a block that keeps being used is never the one evicted.
TEST(BlockCacheTest, RecentlyUsedBlockSurvives) {
  BlockCache cache(32 * 1024);
  cache.Insert(999, 0, MakeBlock(512, 'h'));
  for (uint64_t i = 0; i < 2000; ++i) {
    cache.Insert(i, 0, MakeBlock(512));
    ASSERT_NE(nullptr, cache.Lookup(999, 0)) << "hot block evicted after " << i << " inserts";
  }
  // A block nobody touched since early on is gone.
  EXPECT_EQ(nullptr, cache.Lookup(0, 0));
}

// An evicted block that a reader still holds stays valid.
TEST(BlockCacheTest, EvictedBlockStaysAliveForItsReader) {
  BlockCache cache(16 * 1024);
  cache.Insert(1, 0, MakeBlock(1024, 'k'));
  BlockCache::Block held = cache.Lookup(1, 0);
  for (uint64_t i = 2; i < 500; ++i) cache.Insert(i, 0, MakeBlock(1024));
  EXPECT_EQ(nullptr, cache.Lookup(1, 0));
  EXPECT_EQ(std::string(1024, 'k'), *held);
}

TEST(BlockCacheTest, RepeatedReadsHitTheCacheNotTheDisk) {
  test::TempDir dir;
  Options o;
  o.write_buffer_size = 64 * 1024;
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(o, dir.path(), &db).ok());
  for (int i = 0; i < 2000; ++i) {
    ASSERT_TRUE(db->Put({}, "key" + std::to_string(i), std::string(100, 'v')).ok());
  }
  ASSERT_TRUE(db->Flush().ok());
  ASSERT_TRUE(db->WaitForCompactions().ok());

  std::string v;
  for (int i = 0; i < 2000; ++i) ASSERT_TRUE(db->Get("key" + std::to_string(i), &v).ok());
  DBStats first = db->GetStats();
  for (int i = 0; i < 2000; ++i) ASSERT_TRUE(db->Get("key" + std::to_string(i), &v).ok());
  DBStats second = db->GetStats();

  EXPECT_EQ(first.block_reads, second.block_reads) << "second pass should not touch the disk";
  EXPECT_GE(second.cache_hits - first.cache_hits, 2000u);
}

}  // namespace
}  // namespace stratakv
