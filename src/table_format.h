// Sorted string table (SSTable) file format.
//
// When the memtable fills up, its entries are written, in sorted order, to
// an immutable file. The file is never changed after it is written.
//
//   +----------------------+
//   | data block 0         |  sorted entries, about block_size bytes each
//   | data block 1         |
//   | ...                  |
//   +----------------------+
//   | filter block         |  Bloom filter over every user key in the file
//   +----------------------+
//   | index block          |  for each data block: its last key + location
//   +----------------------+
//   | footer (48 bytes)    |  where the index and filter are; magic number
//   +----------------------+
//
// Every block (data, filter, index) is followed by a 4-byte CRC-32C of its
// contents, so a damaged block is reported as Corruption instead of
// returning wrong data.
//
// Data block entry:   key_len (4) | internal key | value_len (4) | value
// Index block entry:  key_len (4) | last internal key of the block |
//                     block offset (8) | block size without trailer (8)
// Footer:             index offset (8) | index size (8) |
//                     filter offset (8) | filter size (8) |
//                     number of entries (8) | magic (8)
//
// To look up a key: check the Bloom filter; binary-search the index (kept in
// memory) for the first block whose last key >= the target; read that one
// block from disk and scan it.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "coding.h"
#include "crc32c.h"

namespace stratakv {

constexpr uint64_t kTableMagic = 0x564B415441525453ull;  // "STRATAKV" in little-endian bytes
constexpr size_t kBlockTrailerSize = 4;                   // CRC-32C
constexpr size_t kFooterSize = 48;

struct BlockHandle {
  uint64_t offset = 0;
  uint64_t size = 0;  // without the trailer
};

struct Footer {
  BlockHandle index;
  BlockHandle filter;
  uint64_t num_entries = 0;

  void EncodeTo(std::string* dst) const {
    PutFixed64(dst, index.offset);
    PutFixed64(dst, index.size);
    PutFixed64(dst, filter.offset);
    PutFixed64(dst, filter.size);
    PutFixed64(dst, num_entries);
    PutFixed64(dst, kTableMagic);
  }

  // Returns false if the input is not a valid footer.
  bool DecodeFrom(std::string_view in) {
    if (in.size() != kFooterSize) return false;
    const char* p = in.data();
    if (DecodeFixed64(p + 40) != kTableMagic) return false;
    index.offset = DecodeFixed64(p);
    index.size = DecodeFixed64(p + 8);
    filter.offset = DecodeFixed64(p + 16);
    filter.size = DecodeFixed64(p + 24);
    num_entries = DecodeFixed64(p + 32);
    return true;
  }
};

inline void AppendBlockTrailer(std::string* block) {
  PutFixed32(block, crc32c::Value(block->data(), block->size()));
}

// Checks the trailer of raw (contents + trailer). On success *contents
// points at the block contents inside raw.
inline bool CheckBlockTrailer(std::string_view raw, std::string_view* contents) {
  if (raw.size() < kBlockTrailerSize) return false;
  size_t n = raw.size() - kBlockTrailerSize;
  if (DecodeFixed32(raw.data() + n) != crc32c::Value(raw.data(), n)) return false;
  *contents = raw.substr(0, n);
  return true;
}

}  // namespace stratakv
