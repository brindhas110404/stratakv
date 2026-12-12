// Internal keys: how a versioned entry is stored inside table files.
//
// The user sees plain keys. Inside the engine every entry also carries the
// sequence number of the write that made it and whether it is a value or a
// deletion. On disk they are packed into one byte string:
//
//     internal_key = user_key | tag (8 bytes, little-endian)
//     tag          = (sequence_number << 8) | type
//
// Internal keys sort by user key ascending, then by tag DESCENDING, so the
// newest version of a key always comes first. This is the same order the
// memtable uses, so a memtable can be written out to a file in one pass.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "coding.h"

namespace stratakv {

using SequenceNumber = uint64_t;

// 8 bits of the tag hold the type, leaving 56 bits for the sequence number:
// enough for one write per nanosecond for over two years.
constexpr SequenceNumber kMaxSequenceNumber = (uint64_t{1} << 56) - 1;

enum class ValueType : uint8_t { kDeletion = 0, kValue = 1 };

inline uint64_t PackTag(SequenceNumber seq, ValueType type) {
  return (seq << 8) | static_cast<uint64_t>(type);
}

inline void AppendInternalKey(std::string* dst, std::string_view user_key, SequenceNumber seq,
                              ValueType type) {
  dst->append(user_key.data(), user_key.size());
  PutFixed64(dst, PackTag(seq, type));
}

inline std::string MakeInternalKey(std::string_view user_key, SequenceNumber seq,
                                   ValueType type) {
  std::string out;
  out.reserve(user_key.size() + 8);
  AppendInternalKey(&out, user_key, seq, type);
  return out;
}

struct ParsedInternalKey {
  std::string_view user_key;
  SequenceNumber seq = 0;
  ValueType type = ValueType::kValue;
};

// Returns false if ikey is too short or has an unknown type.
inline bool ParseInternalKey(std::string_view ikey, ParsedInternalKey* out) {
  if (ikey.size() < 8) return false;
  uint64_t tag = DecodeFixed64(ikey.data() + ikey.size() - 8);
  auto type = static_cast<uint8_t>(tag & 0xff);
  if (type > static_cast<uint8_t>(ValueType::kValue)) return false;
  out->user_key = ikey.substr(0, ikey.size() - 8);
  out->seq = tag >> 8;
  out->type = static_cast<ValueType>(type);
  return true;
}

inline std::string_view ExtractUserKey(std::string_view ikey) {
  return ikey.substr(0, ikey.size() - 8);
}

// REQUIRES: a and b are valid internal keys (at least 8 bytes).
inline int CompareInternalKeys(std::string_view a, std::string_view b) {
  int r = ExtractUserKey(a).compare(ExtractUserKey(b));
  if (r != 0) return r < 0 ? -1 : 1;
  uint64_t ta = DecodeFixed64(a.data() + a.size() - 8);
  uint64_t tb = DecodeFixed64(b.data() + b.size() - 8);
  if (ta > tb) return -1;  // larger tag = newer = sorts first
  if (ta < tb) return +1;
  return 0;
}

}  // namespace stratakv
