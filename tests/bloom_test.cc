#include "bloom.h"

#include <gtest/gtest.h>

#include <string>

namespace stratakv {
namespace {

std::string Key(int i) { return "key-" + std::to_string(i); }

TEST(BloomTest, EmptyFilterRejectsNothingItWasNotGiven) {
  BloomFilterBuilder b(10);
  std::string f = b.Finish();
  // An empty key set: almost every lookup should be rejected.
  int hits = 0;
  for (int i = 0; i < 1000; ++i) hits += BloomMayContain(f, Key(i));
  EXPECT_LT(hits, 10);
}

TEST(BloomTest, MalformedFilterSaysMaybe) {
  EXPECT_TRUE(BloomMayContain("", "x"));
  EXPECT_TRUE(BloomMayContain(std::string(8, '\0') + std::string(1, '\x7f'), "x"));
}

// The defining property: a key that was added is ALWAYS reported as maybe
// present. A false negative would make the database lose data.
TEST(BloomTest, NoFalseNegatives) {
  for (int n : {1, 10, 100, 1000, 10000}) {
    BloomFilterBuilder b(10);
    for (int i = 0; i < n; ++i) b.AddKey(Key(i));
    std::string f = b.Finish();
    for (int i = 0; i < n; ++i) ASSERT_TRUE(BloomMayContain(f, Key(i))) << "n=" << n << " i=" << i;
  }
}

// About 1% expected at 10 bits per key; allow up to 2% for randomness.
TEST(BloomTest, FalsePositiveRateNearOnePercent) {
  constexpr int kKeys = 10000;
  BloomFilterBuilder b(10);
  for (int i = 0; i < kKeys; ++i) b.AddKey(Key(i));
  std::string f = b.Finish();

  int false_positives = 0;
  constexpr int kProbes = 100000;
  for (int i = kKeys; i < kKeys + kProbes; ++i) false_positives += BloomMayContain(f, Key(i));
  double rate = static_cast<double>(false_positives) / kProbes;
  std::printf("[ bloom    ] 10 bits/key: false-positive rate %.2f%% (%d of %d), filter %zu bytes\n",
              rate * 100, false_positives, kProbes, f.size());
  EXPECT_LT(rate, 0.02);
}

TEST(BloomTest, MoreBitsMeansFewerFalsePositives) {
  auto rate = [](int bits) {
    BloomFilterBuilder b(bits);
    for (int i = 0; i < 5000; ++i) b.AddKey(Key(i));
    std::string f = b.Finish();
    int fp = 0;
    for (int i = 5000; i < 55000; ++i) fp += BloomMayContain(f, Key(i));
    return fp;
  };
  int r4 = rate(4), r10 = rate(10), r16 = rate(16);
  EXPECT_GT(r4, r10);
  EXPECT_GT(r10, r16);
}

}  // namespace
}  // namespace stratakv
