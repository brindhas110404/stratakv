// CRC-32C (Castagnoli) checksum, the same checksum LevelDB and RocksDB use.
//
// Every WAL record and every table block carries one, so recovery and reads
// can tell intact data from data that was cut off by a crash or damaged.
//
// Two implementations, chosen once at startup:
//   * hardware: the CPU's CRC-32C instruction, 8 bytes per instruction
//     (SSE4.2 `crc32` on x86-64, `crc32cx` on ARMv8 such as Apple Silicon);
//   * portable: a lookup table, one byte per step, for other CPUs.
// Both compute exactly the same values (checked by crc32c_test).
#pragma once

#include <cstddef>
#include <cstdint>

namespace stratakv::crc32c {

// Returns the CRC-32C of data[0, n) continuing from a previous crc value
// (pass 0 to start a new checksum). Uses the fastest implementation available.
uint32_t Extend(uint32_t crc, const char* data, size_t n);

inline uint32_t Value(const char* data, size_t n) { return Extend(0, data, n); }

// The table-driven version, always available (for tests and comparison).
uint32_t ExtendPortable(uint32_t crc, const char* data, size_t n);

// True if Extend uses the CPU's CRC instruction on this machine.
bool IsHardwareAccelerated();

}  // namespace stratakv::crc32c
