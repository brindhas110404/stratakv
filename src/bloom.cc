#include "bloom.h"

#include <algorithm>
#include <cmath>

namespace stratakv {
namespace {

// The splitmix64 finalizer: spreads every input bit across all output bits.
inline uint64_t Mix64(uint64_t x) {
  x ^= x >> 30;
  x *= 0xbf58476d1ce4e5b9ull;
  x ^= x >> 27;
  x *= 0x94d049bb133111ebull;
  x ^= x >> 31;
  return x;
}

inline void SetBit(std::string* bits, uint64_t pos) {
  (*bits)[pos / 8] = static_cast<char>((*bits)[pos / 8] | (1 << (pos % 8)));
}

inline bool GetBit(std::string_view bits, uint64_t pos) {
  return (static_cast<unsigned char>(bits[pos / 8]) >> (pos % 8)) & 1;
}

}  // namespace

uint64_t BloomHash(std::string_view key) {
  // FNV-1a over the bytes, then a strong final mix.
  uint64_t h = 0xcbf29ce484222325ull;
  for (unsigned char c : key) {
    h ^= c;
    h *= 0x100000001b3ull;
  }
  return Mix64(h ^ key.size());
}

BloomFilterBuilder::BloomFilterBuilder(int bits_per_key)
    : bits_per_key_(std::max(1, bits_per_key)) {
  // The optimal k is bits_per_key * ln(2), about 0.69 * bits_per_key.
  k_ = std::clamp(static_cast<int>(std::lround(bits_per_key_ * 0.69)), 1, 30);
}

std::string BloomFilterBuilder::Finish() {
  // Very small filters have a high false-positive rate, so use at least 64 bits.
  uint64_t bits = std::max<uint64_t>(64, hashes_.size() * static_cast<uint64_t>(bits_per_key_));
  uint64_t bytes = (bits + 7) / 8;
  bits = bytes * 8;

  std::string filter(bytes, '\0');
  for (uint64_t h : hashes_) {
    uint64_t h1 = h & 0xffffffffull;
    uint64_t h2 = (h >> 32) | 1;  // odd, so the k probes are all different
    for (int i = 0; i < k_; ++i) SetBit(&filter, (h1 + static_cast<uint64_t>(i) * h2) % bits);
  }
  filter.push_back(static_cast<char>(k_));
  hashes_.clear();
  return filter;
}

bool BloomMayContain(std::string_view filter, std::string_view key) {
  if (filter.size() < 2) return true;
  const int k = static_cast<unsigned char>(filter.back());
  if (k < 1 || k > 30) return true;  // unknown format: be safe
  std::string_view bits_data = filter.substr(0, filter.size() - 1);
  const uint64_t bits = bits_data.size() * 8;

  uint64_t h = BloomHash(key);
  uint64_t h1 = h & 0xffffffffull;
  uint64_t h2 = (h >> 32) | 1;
  for (int i = 0; i < k; ++i) {
    if (!GetBit(bits_data, (h1 + static_cast<uint64_t>(i) * h2) % bits)) return false;
  }
  return true;
}

}  // namespace stratakv
