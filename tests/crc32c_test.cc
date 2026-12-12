#include "crc32c.h"

#include <gtest/gtest.h>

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

}  // namespace stratakv
