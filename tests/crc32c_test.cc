#include "crc32c.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <random>
#include <string>

namespace stratakv {

// Known answers from RFC 3720 (iSCSI), which defines CRC-32C.
TEST(Crc32cTest, StandardResults) {
  std::string zeros(32, '\0');
  EXPECT_EQ(0x8a9136aau, crc32c::Value(zeros.data(), zeros.size()));

  std::string ones(32, '\xff');
  EXPECT_EQ(0x62a8ab43u, crc32c::Value(ones.data(), ones.size()));

  std::string ascending(32, '\0');
  for (int i = 0; i < 32; ++i) ascending[i] = static_cast<char>(i);
  EXPECT_EQ(0x46dd794eu, crc32c::Value(ascending.data(), ascending.size()));

  EXPECT_EQ(0xe3069283u, crc32c::Value("123456789", 9));
}

TEST(Crc32cTest, ExtendMatchesOneShot) {
  std::string s = "hello, write-ahead log";
  uint32_t one_shot = crc32c::Value(s.data(), s.size());
  uint32_t split = crc32c::Extend(crc32c::Value(s.data(), 7), s.data() + 7, s.size() - 7);
  EXPECT_EQ(one_shot, split);
}

// The fast (hardware) and portable versions must agree exactly, for every
// length and every starting alignment, or files written on one machine
// would fail their checksums on another.
TEST(Crc32cTest, HardwareMatchesPortable) {
  std::printf("[ crc32c   ] using %s implementation\n",
              crc32c::IsHardwareAccelerated() ? "HARDWARE (CPU instruction)" : "portable (table)");
  std::mt19937 rng(5);
  std::string buf(4096 + 16, '\0');
  for (char& c : buf) c = static_cast<char>(rng());
  for (size_t offset = 0; offset < 16; ++offset) {
    for (size_t len : {0, 1, 7, 8, 9, 15, 16, 17, 63, 64, 65, 1000, 4096}) {
      ASSERT_EQ(crc32c::ExtendPortable(0, buf.data() + offset, len),
                crc32c::Extend(0, buf.data() + offset, len))
          << "offset " << offset << " len " << len;
      ASSERT_EQ(crc32c::ExtendPortable(0x12345678u, buf.data() + offset, len),
                crc32c::Extend(0x12345678u, buf.data() + offset, len));
    }
  }
}

}  // namespace stratakv
