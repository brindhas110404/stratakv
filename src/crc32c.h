// CRC-32C (Castagnoli) checksum, the same checksum LevelDB and RocksDB use.
//
// Every WAL record carries a CRC so recovery can tell a complete record from
// one that was cut off by a crash or damaged on disk.
#pragma once

#include <cstddef>
#include <cstdint>

namespace stratakv::crc32c {

// Returns the CRC-32C of data[0, n) continuing from a previous crc value
// (pass 0 to start a new checksum).
uint32_t Extend(uint32_t crc, const char* data, size_t n);

inline uint32_t Value(const char* data, size_t n) { return Extend(0, data, n); }

}  // namespace stratakv::crc32c
