#include "block_cache.h"

namespace stratakv {

BlockCache::BlockCache(size_t capacity_bytes)
    : capacity_(capacity_bytes), shard_capacity_((capacity_bytes + kNumShards - 1) / kNumShards) {}

BlockCache::Block BlockCache::Lookup(uint64_t file_number, uint64_t offset) {
  Key key{file_number, offset};
  Shard& s = ShardFor(key);
  std::lock_guard<std::mutex> guard(s.mu);
  auto it = s.index.find(key);
  if (it == s.index.end()) {
    misses_.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }
  // Move to the front: it is now the most recently used.
  s.lru.splice(s.lru.begin(), s.lru, it->second);
  hits_.fetch_add(1, std::memory_order_relaxed);
  return it->second->block;
}

void BlockCache::Insert(uint64_t file_number, uint64_t offset, Block block) {
  if (capacity_ == 0 || block == nullptr) return;
  Key key{file_number, offset};
  Shard& s = ShardFor(key);
  std::lock_guard<std::mutex> guard(s.mu);

  auto it = s.index.find(key);
  if (it != s.index.end()) {
    s.charge -= it->second->block->size();
    s.lru.erase(it->second);
    s.index.erase(it);
  }
  s.charge += block->size();
  s.lru.push_front(Entry{key, std::move(block)});
  s.index[key] = s.lru.begin();

  // Evict from the back (least recently used), but never the block just added.
  while (s.charge > shard_capacity_ && s.lru.size() > 1) {
    Entry& victim = s.lru.back();
    s.charge -= victim.block->size();
    s.index.erase(victim.key);
    s.lru.pop_back();
  }
}

size_t BlockCache::TotalCharge() const {
  size_t total = 0;
  for (const Shard& s : shards_) {
    std::lock_guard<std::mutex> guard(s.mu);
    total += s.charge;
  }
  return total;
}

}  // namespace stratakv
