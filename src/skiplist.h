// SkipList: a sorted, concurrent-read data structure used by the memtable.
//
// Why a skip list? It keeps keys sorted (needed later to flush the memtable
// as a sorted file), gives O(log n) expected insert and lookup, and, unlike a
// balanced tree, never moves existing nodes. That last property makes the
// concurrency model simple:
//
//   * Exactly ONE writer at a time (the DB serializes writes with a mutex).
//   * ANY number of readers, with no lock, running at the same time as the
//     writer.
//
// Nodes are never deleted or changed after they are linked in, so a reader
// can never see a half-built node as long as the writer fully initializes a
// node before publishing it. Publishing is done with a release store and
// readers use acquire loads, which is exactly the guarantee needed.
// (LevelDB's skip list uses the same design.)
#pragma once

#include <atomic>
#include <cassert>
#include <cstdint>
#include <memory>
#include <random>
#include <vector>

namespace stratakv {

// Comparator must provide: int operator()(const Key& a, const Key& b) const
// returning <0, 0, or >0.
template <typename Key, class Comparator>
class SkipList {
 private:
  struct Node;

 public:
  static constexpr int kMaxHeight = 12;

  explicit SkipList(Comparator cmp)
      : compare_(cmp), head_(NewNode(Key{}, kMaxHeight)), rng_(0xE3B0C442u) {}

  SkipList(const SkipList&) = delete;
  SkipList& operator=(const SkipList&) = delete;

  // Inserts key. REQUIRES: no equal key is already present, and the caller
  // holds the writer lock (single writer).
  void Insert(const Key& key) {
    Node* prev[kMaxHeight];
    Node* x = FindGreaterOrEqual(key, prev);
    assert(x == nullptr || compare_(key, x->key) != 0);
    (void)x;

    int height = RandomHeight();
    int current = max_height_.load(std::memory_order_relaxed);
    if (height > current) {
      for (int i = current; i < height; ++i) prev[i] = head_;
      // A reader that sees the new height before the new node is linked will
      // just find nullptr at the top levels from head_ and move down a level.
      max_height_.store(height, std::memory_order_relaxed);
    }

    Node* node = NewNode(key, height);
    for (int i = 0; i < height; ++i) {
      // Fill in the new node's links first (no one can see it yet)...
      node->SetNextRelaxed(i, prev[i]->NextRelaxed(i));
      // ...then publish it. The release store makes the node's contents
      // visible to any reader that acquires this pointer.
      prev[i]->SetNext(i, node);
    }
    ++size_;
  }

  bool Contains(const Key& key) const {
    Node* x = FindGreaterOrEqual(key, nullptr);
    return x != nullptr && compare_(key, x->key) == 0;
  }

  // Number of keys. Only meaningful to the writer.
  size_t size() const { return size_; }

  // Iterator over the keys in sorted order. Safe to use concurrently with
  // the writer; it sees a valid snapshot-ish view (new keys may or may not
  // appear, but the structure is always consistent).
  class Iterator {
   public:
    explicit Iterator(const SkipList* list) : list_(list) {}

    bool Valid() const { return node_ != nullptr; }
    const Key& key() const {
      assert(Valid());
      return node_->key;
    }
    void Next() {
      assert(Valid());
      node_ = node_->Next(0);
    }
    void SeekToFirst() { node_ = list_->head_->Next(0); }
    // Positions at the first key >= target.
    void Seek(const Key& target) { node_ = list_->FindGreaterOrEqual(target, nullptr); }

   private:
    const SkipList* list_;
    Node* node_ = nullptr;
  };

 private:
  struct Node {
    Node(const Key& k, int height)
        : key(k), next(std::make_unique<std::atomic<Node*>[]>(static_cast<size_t>(height))) {}

    Node* Next(int level) const { return next[level].load(std::memory_order_acquire); }
    void SetNext(int level, Node* x) { next[level].store(x, std::memory_order_release); }
    Node* NextRelaxed(int level) const { return next[level].load(std::memory_order_relaxed); }
    void SetNextRelaxed(int level, Node* x) { next[level].store(x, std::memory_order_relaxed); }

    const Key key;
    // make_unique<T[]> value-initializes, so every link starts as nullptr.
    std::unique_ptr<std::atomic<Node*>[]> next;
  };

  Node* NewNode(const Key& key, int height) {
    nodes_.push_back(std::make_unique<Node>(key, height));
    return nodes_.back().get();
  }

  // Each level is 1/4 as likely as the one below it, like LevelDB.
  int RandomHeight() {
    int height = 1;
    while (height < kMaxHeight && (rng_() & 3u) == 0) ++height;
    return height;
  }

  // Returns the first node >= key, or nullptr. If prev is not null, fills
  // prev[level] with the last node < key at each level (used by Insert).
  Node* FindGreaterOrEqual(const Key& key, Node** prev) const {
    Node* x = head_;
    int level = max_height_.load(std::memory_order_relaxed) - 1;
    while (true) {
      Node* next = x->Next(level);
      if (next != nullptr && compare_(next->key, key) < 0) {
        x = next;  // keep moving right on this level
      } else {
        if (prev != nullptr) prev[level] = x;
        if (level == 0) return next;
        --level;  // drop down a level
      }
    }
  }

  Comparator const compare_;
  // Owns every node. Only the writer touches this vector; readers reach
  // nodes only through the atomic links, so they never read the vector.
  std::vector<std::unique_ptr<Node>> nodes_;
  Node* const head_;
  std::atomic<int> max_height_{1};
  std::mt19937 rng_;  // writer-only
  size_t size_ = 0;   // writer-only
};

}  // namespace stratakv
