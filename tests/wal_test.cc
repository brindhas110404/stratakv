#include "wal.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "test_util.h"

namespace stratakv {
namespace {

std::vector<std::string> ReadAll(const std::string& path, WalReadResult* result) {
  std::vector<std::string> out;
  Status s = ReadWal(
      path,
      [&](std::string_view p) {
        out.emplace_back(p);
        return Status::OK();
      },
      result);
  EXPECT_TRUE(s.ok()) << s.ToString();
  return out;
}

void WriteRecords(const std::string& path, const std::vector<std::string>& records) {
  WalWriter w;
  ASSERT_TRUE(w.Open(path).ok());
  for (const auto& r : records) ASSERT_TRUE(w.AddRecord(r, /*sync=*/false).ok());
  ASSERT_TRUE(w.Close().ok());
}

void AppendRaw(const std::string& path, const std::string& bytes) {
  std::ofstream f(path, std::ios::binary | std::ios::app);
  f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

void FlipByte(const std::string& path, uint64_t offset) {
  std::fstream f(path, std::ios::binary | std::ios::in | std::ios::out);
  f.seekg(static_cast<std::streamoff>(offset));
  char c;
  f.read(&c, 1);
  c = static_cast<char>(c ^ 0x5a);
  f.seekp(static_cast<std::streamoff>(offset));
  f.write(&c, 1);
}

TEST(WalTest, MissingFileIsEmptyLog) {
  test::TempDir dir;
  WalReadResult r;
  EXPECT_TRUE(ReadAll(dir.file("nope.log"), &r).empty());
  EXPECT_EQ(0u, r.records);
}

TEST(WalTest, RoundTrip) {
  test::TempDir dir;
  std::string path = dir.file("wal.log");
  std::vector<std::string> records = {"", "a", std::string(100000, 'x'), std::string("\0bin\0", 5)};
  WriteRecords(path, records);

  WalReadResult r;
  EXPECT_EQ(records, ReadAll(path, &r));
  EXPECT_EQ(records.size(), r.records);
  EXPECT_EQ(0u, r.dropped_bytes);
  EXPECT_EQ(std::filesystem::file_size(path), r.valid_bytes);
}

TEST(WalTest, AppendsAcrossReopen) {
  test::TempDir dir;
  std::string path = dir.file("wal.log");
  WriteRecords(path, {"one", "two"});
  WriteRecords(path, {"three"});
  WalReadResult r;
  EXPECT_EQ((std::vector<std::string>{"one", "two", "three"}), ReadAll(path, &r));
}

// A crash in the middle of write() leaves a partial record at the end.
// Every way of cutting the last record must keep all earlier records.
TEST(WalTest, TornTailAtEveryCutPoint) {
  test::TempDir dir;
  std::string full = dir.file("full.log");
  WriteRecords(full, {"first", "second", "the last record, about to be torn"});
  const uint64_t size = std::filesystem::file_size(full);
  const uint64_t last_record_start = 2 * kWalHeaderSize + 5 + 6;

  for (uint64_t cut = last_record_start; cut < size; ++cut) {
    std::string path = dir.file("cut.log");
    std::filesystem::copy_file(full, path, std::filesystem::copy_options::overwrite_existing);
    ASSERT_TRUE(TruncateFile(path, cut).ok());

    WalReadResult r;
    EXPECT_EQ((std::vector<std::string>{"first", "second"}), ReadAll(path, &r)) << "cut=" << cut;
    EXPECT_EQ(last_record_start, r.valid_bytes);
    EXPECT_EQ(cut - last_record_start, r.dropped_bytes);
  }
}

TEST(WalTest, ChecksumCatchesFlippedPayloadByte) {
  test::TempDir dir;
  std::string path = dir.file("wal.log");
  WriteRecords(path, {"good", "will be damaged"});
  FlipByte(path, kWalHeaderSize + 4 + kWalHeaderSize + 3);  // inside record 2's payload

  WalReadResult r;
  EXPECT_EQ((std::vector<std::string>{"good"}), ReadAll(path, &r));
  EXPECT_GT(r.dropped_bytes, 0u);
}

TEST(WalTest, ChecksumCatchesDamagedLength) {
  test::TempDir dir;
  std::string path = dir.file("wal.log");
  WriteRecords(path, {"good", "length will be damaged"});
  FlipByte(path, kWalHeaderSize + 4 + 4);  // record 2's length field

  WalReadResult r;
  EXPECT_EQ((std::vector<std::string>{"good"}), ReadAll(path, &r));
}

TEST(WalTest, GarbageTailIsIgnored) {
  test::TempDir dir;
  std::string path = dir.file("wal.log");
  WriteRecords(path, {"keep me"});
  AppendRaw(path, std::string(37, '\x42'));

  WalReadResult r;
  EXPECT_EQ((std::vector<std::string>{"keep me"}), ReadAll(path, &r));
  EXPECT_EQ(37u, r.dropped_bytes);
}

}  // namespace
}  // namespace stratakv
