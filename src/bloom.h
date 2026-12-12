// Bloom filter: a compact "is this key possibly in the file?" check.
//
// Each table file stores one filter built from all its user keys. A lookup
// asks the filter first:
//   * "definitely not here"  -> skip the file without reading any data block
//   * "maybe here"           -> read the block (and possibly find nothing,
//                               which is a false positive)
//
// A Bloom filter never says "not here" for a key that is present (no false
// negatives). With 10 bits per key the false-positive rate is about 1%.
//
// How it works: the filter is an array of m bits, all 0. Adding a key sets
// k bits chosen by hashing the key. A key may be present only if all k of
// its bits are 1. We get the k bit positions from one 64-bit hash using
// "double hashing" (h1 + i*h2), which is as good as k independent hashes in
// practice (Kirsch and Mitzenmacher, 2006).
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace stratakv {

uint64_t BloomHash(std::string_view key);

class BloomFilterBuilder {
 public:
  explicit BloomFilterBuilder(int bits_per_key);

  void AddKey(std::string_view key) { hashes_.push_back(BloomHash(key)); }
  size_t NumKeys() const { return hashes_.size(); }

  // Returns the filter bytes: the bit array followed by one byte holding k.
  std::string Finish();

 private:
  int bits_per_key_;
  int k_;  // number of bits set per key
  std::vector<uint64_t> hashes_;
};

// Returns false only if key was definitely not added to the filter.
// An empty or malformed filter returns true (it cannot rule anything out).
bool BloomMayContain(std::string_view filter, std::string_view key);

}  // namespace stratakv
