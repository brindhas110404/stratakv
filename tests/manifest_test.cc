#include "manifest.h"

#include <gtest/gtest.h>

#include <fstream>

#include "crc32c.h"
#include "file_util.h"
#include "test_util.h"

namespace stratakv {
namespace {

TEST(ManifestTest, RoundTrip) {
  ManifestState st;
  st.next_file_number = 42;
  st.last_sequence = 123456789;
  st.log_number = 41;
  st.levels[0] = {40, 38};
  st.levels[1] = {7, 9};
  st.levels[3] = {2};
  ManifestState out;
  ASSERT_TRUE(DecodeManifest(EncodeManifest(st), &out).ok());
  EXPECT_EQ(42u, out.next_file_number);
  EXPECT_EQ(123456789u, out.last_sequence);
  EXPECT_EQ(41u, out.log_number);
  EXPECT_EQ(st.levels, out.levels);

  for (auto& l : st.levels) l.clear();
  ASSERT_TRUE(DecodeManifest(EncodeManifest(st), &out).ok());
  EXPECT_EQ(0u, out.NumTables());
}

TEST(ManifestTest, AnyChangedByteIsDetected) {
  ManifestState st;
  st.levels[0] = {3, 2};
  st.levels[2] = {1};
  std::string text = EncodeManifest(st);
  for (size_t i = 0; i < text.size(); ++i) {
    std::string damaged = text;
    damaged[i] = static_cast<char>(damaged[i] ^ 0x01);
    ManifestState out;
    EXPECT_FALSE(DecodeManifest(damaged, &out).ok()) << "byte " << i;
  }
  ManifestState out;
  EXPECT_FALSE(DecodeManifest(text.substr(0, text.size() / 2), &out).ok());
}

// A Stage 2 database (MANIFEST version 1) must still open: its tables
// become level 0.
TEST(ManifestTest, ReadsStageTwoFormat) {
  std::string body = "stratakv-manifest 1\nnext_file 9\nlast_sequence 55\nlog 8\ntables 7 5 3\n";
  char crc[32];
  std::snprintf(crc, sizeof(crc), "crc %08x\n", static_cast<unsigned>(crc32c::Value(body.data(), body.size())));
  ManifestState out;
  ASSERT_TRUE(DecodeManifest(body + crc, &out).ok());
  EXPECT_EQ((std::vector<uint64_t>{7, 5, 3}), out.levels[0]);
  EXPECT_EQ(8u, out.log_number);
  EXPECT_EQ(3u, out.NumTables());
}

TEST(ManifestTest, AtomicWriteReplacesAndLeavesNoTempFile) {
  test::TempDir dir;
  ManifestState a, b, out;
  a.log_number = 1;
  b.log_number = 2;
  bool exists = true;
  ASSERT_TRUE(ReadManifest(dir.path(), &out, &exists).ok());
  EXPECT_FALSE(exists);

  ASSERT_TRUE(WriteManifest(dir.path(), a).ok());
  ASSERT_TRUE(WriteManifest(dir.path(), b).ok());
  ASSERT_TRUE(ReadManifest(dir.path(), &out, &exists).ok());
  EXPECT_TRUE(exists);
  EXPECT_EQ(2u, out.log_number);
  EXPECT_FALSE(std::filesystem::exists(dir.file("MANIFEST.tmp")));
}

TEST(ManifestTest, FileNames) {
  uint64_t n = 0;
  EXPECT_EQ("000007.log", LogFileName(7));
  EXPECT_EQ("000123.sst", TableFileName(123));
  EXPECT_EQ(FileType::kLog, ParseFileName("000007.log", &n));
  EXPECT_EQ(7u, n);
  EXPECT_EQ(FileType::kTable, ParseFileName("1234567.sst", &n));
  EXPECT_EQ(1234567u, n);
  EXPECT_EQ(FileType::kOther, ParseFileName("MANIFEST", &n));
  EXPECT_EQ(FileType::kOther, ParseFileName("LOCK", &n));
  EXPECT_EQ(FileType::kOther, ParseFileName("abc.sst", &n));
  EXPECT_EQ(FileType::kOther, ParseFileName("wal.log", &n));
}

}  // namespace
}  // namespace stratakv
