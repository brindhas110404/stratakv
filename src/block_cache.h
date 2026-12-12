// BlockCache: keeps recently used table blocks in memory.
//
// Without a cache, every lookup that reaches a table file does a pread()
// system call and a CRC over a 4 KB block. With it, a block that was read
// recently is served straight from memory, already checksum-verified.
//
// Eviction is LRU (least recently used): when the cache is over capacity,
// the block that has gone longest without being used is dropped. The
// classic implementation is a hash map for lookup plus a doubly linked list
// kept in recency order, both O(1).
//
// Blocks are handed out as shared_ptr, so a block that is evicted while a
// reader is still scanning it stays alive until that reader is done.
//
// Keys are (table file number, block offset). File numbers are never reused,
// so blocks of a deleted file can never be confused with a newer file's;
// they simply age out.
//
// Thread safety: one mutex per shard, and keys are spread over 16 shards, so
// concurrent readers rarely wait for each other.
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>

namespace stratakv {

class BlockCache {
 public:
  using Block = std::shared_ptr<const std::string>;

  explicit BlockCache(size_t capacity_bytes);

  // Returns the cached block, or nullptr on a miss.
  Block Lookup(uint64_t file_number, uint64_t offset);

  // Adds a block (replacing any existing entry for the same key) and evicts
  // least recently used blocks until the shard is within its capacity.
  void Insert(uint64_t file_number, uint64_t offset, Block block);

  size_t capacity() const { return capacity_; }
  size_t TotalCharge() const;  // bytes currently cached
  uint64_t hits() const { return hits_.load(std::memory_order_relaxed); }
  uint64_t misses() const { return misses_.load(std::memory_order_relaxed); }

 private:
  struct Key {
    uint64_t file;
    uint64_t offset;
    bool operator==(const Key& o) const { return file == o.file && offset == o.offset; }
  };
  struct KeyHash {
    size_t operator()(const Key& k) const {
      uint64_t h = k.file * 0x9E3779B97F4A7C15ull ^ (k.offset + 0x632BE59BD9B4E019ull);
      h ^= h >> 29;
      return static_cast<size_t>(h * 0xBF58476D1CE4E5B9ull);
    }
  };
  struct Entry {
    Key key;
    Block block;
  };

  // One shard: an LRU list (front = most recently used) and an index into it.
  struct Shard {
    mutable std::mutex mu;
    std::list<Entry> lru;
    std::unordered_map<Key, std::list<Entry>::iterator, KeyHash> index;
    size_t charge = 0;
  };

  static constexpr size_t kNumShards = 16;
  Shard& ShardFor(const Key& k) { return shards_[KeyHash{}(k) % kNumShards]; }

  const size_t capacity_;
  const size_t shard_capacity_;
  std::array<Shard, kNumShards> shards_;
  std::atomic<uint64_t> hits_{0};
  std::atomic<uint64_t> misses_{0};
};

}  // namespace stratakv
