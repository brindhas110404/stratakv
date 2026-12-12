#include "crc32c.h"

#include <array>
#include <cstring>

#if defined(__x86_64__) || defined(_M_X64)
#include <nmmintrin.h>
#define STRATAKV_CRC_X86 1
#elif defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#define STRATAKV_CRC_ARM 1
#endif

namespace stratakv::crc32c {
namespace {

// ---------------- portable: one table lookup per byte ----------------

// Reflected polynomial for CRC-32C.
constexpr uint32_t kPoly = 0x82F63B78u;

constexpr std::array<uint32_t, 256> MakeTable() {
  std::array<uint32_t, 256> table{};
  for (uint32_t i = 0; i < 256; ++i) {
    uint32_t c = i;
    for (int k = 0; k < 8; ++k) c = (c & 1) ? (c >> 1) ^ kPoly : (c >> 1);
    table[i] = c;
  }
  return table;
}

constexpr std::array<uint32_t, 256> kTable = MakeTable();

// ---------------- hardware: 8 bytes per instruction ----------------
//
// The CRC instructions work on the "raw" CRC register; the standard
// CRC-32C also inverts it before and after, exactly as the portable version
// does, so both give identical results.

#if defined(STRATAKV_CRC_X86)

// Compiled for SSE4.2 even if the rest of the program is not; only called
// after a runtime check that the CPU supports it.
__attribute__((target("sse4.2"))) uint32_t ExtendHardware(uint32_t crc, const char* data,
                                                           size_t n) {
  uint64_t c = crc ^ 0xFFFFFFFFu;
  while (n >= 8) {
    uint64_t word;
    std::memcpy(&word, data, 8);  // safe for unaligned data
    c = _mm_crc32_u64(c, word);
    data += 8;
    n -= 8;
  }
  uint32_t c32 = static_cast<uint32_t>(c);
  while (n > 0) {
    c32 = _mm_crc32_u8(c32, static_cast<unsigned char>(*data));
    ++data;
    --n;
  }
  return c32 ^ 0xFFFFFFFFu;
}

bool CpuHasCrcInstruction() { return __builtin_cpu_supports("sse4.2"); }

#elif defined(STRATAKV_CRC_ARM)

// __ARM_FEATURE_CRC32 means the compiler targets CPUs that all have it
// (true for every Apple Silicon Mac), so no runtime check is needed.
uint32_t ExtendHardware(uint32_t crc, const char* data, size_t n) {
  uint32_t c = crc ^ 0xFFFFFFFFu;
  while (n >= 8) {
    uint64_t word;
    std::memcpy(&word, data, 8);
    c = __crc32cd(c, word);
    data += 8;
    n -= 8;
  }
  while (n > 0) {
    c = __crc32cb(c, static_cast<uint8_t>(*data));
    ++data;
    --n;
  }
  return c ^ 0xFFFFFFFFu;
}

bool CpuHasCrcInstruction() { return true; }

#else

uint32_t ExtendHardware(uint32_t crc, const char* data, size_t n) {
  return ExtendPortable(crc, data, n);
}

bool CpuHasCrcInstruction() { return false; }

#endif

using ExtendFn = uint32_t (*)(uint32_t, const char*, size_t);

// Decided once, the first time a checksum is computed.
ExtendFn ChooseImplementation() {
  return CpuHasCrcInstruction() ? &ExtendHardware : &ExtendPortable;
}

}  // namespace

uint32_t ExtendPortable(uint32_t crc, const char* data, size_t n) {
  uint32_t c = crc ^ 0xFFFFFFFFu;
  for (size_t i = 0; i < n; ++i) {
    c = kTable[(c ^ static_cast<unsigned char>(data[i])) & 0xFFu] ^ (c >> 8);
  }
  return c ^ 0xFFFFFFFFu;
}

uint32_t Extend(uint32_t crc, const char* data, size_t n) {
  static const ExtendFn impl = ChooseImplementation();  // thread-safe init
  return impl(crc, data, n);
}

bool IsHardwareAccelerated() { return CpuHasCrcInstruction(); }

}  // namespace stratakv::crc32c
