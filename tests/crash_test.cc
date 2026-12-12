// Crash test: does every ACKNOWLEDGED write survive a real process crash?
//
// Each round:
//   1. fork() a child process that opens the DB and writes keys in a loop.
//      After each Put returns OK, the child reports the key's index to the
//      parent through a pipe. That report is the "acknowledgement".
//   2. The parent waits a random few milliseconds, then kills the child with
//      SIGKILL (kill -9): no destructors, no cleanup, possibly in the middle
//      of a write() to the log.
//   3. The parent reopens the DB and checks that every acknowledged key is
//      there with the right value.
//
// A key the child was writing when it died may or may not be present (it was
// never acknowledged), but nothing acknowledged may be missing.
//
// The child uses a tiny write buffer (16 KB), so the memtable is flushed to a
// table file every hundred or so writes, and tiny level sizes, so the
// background thread compacts all the time. Kills therefore also land in the
// middle of flushes and compactions: while a file is half written, between
// writing files and updating the MANIFEST, and so on.
//
// Set STRATAKV_CRASH_ROUNDS to run more rounds (default 30).
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>

#include "stratakv/db.h"
#include "test_util.h"

namespace stratakv {
namespace {

std::string KeyFor(uint64_t i) { return "key" + std::to_string(i); }
std::string ValueFor(uint64_t i) {
  return "value-" + std::to_string(i) + "-" + std::string(i % 97, static_cast<char>('a' + i % 26));
}

// Tiny sizes so that flushes AND compactions (in the background thread)
// happen constantly, and kills land in the middle of both.
Options CrashOptions() {
  Options o;
  o.write_buffer_size = 16 * 1024;
  o.block_size = 1024;
  o.l0_compaction_trigger = 4;
  o.l0_stop_writes_trigger = 12;
  o.target_file_size = 32 * 1024;
  o.max_bytes_for_level_base = 128 * 1024;
  return o;
}

[[noreturn]] void ChildWriter(const std::string& path, uint64_t start, int ack_fd) {
  std::unique_ptr<DB> db;
  if (!DB::Open(CrashOptions(), path, &db).ok()) _exit(2);
  for (uint64_t i = start;; ++i) {
    if (!db->Put(WriteOptions{}, KeyFor(i), ValueFor(i)).ok()) _exit(3);
    if (::write(ack_fd, &i, sizeof(i)) != static_cast<ssize_t>(sizeof(i))) _exit(4);
  }
}

int Rounds() {
  const char* env = std::getenv("STRATAKV_CRASH_ROUNDS");
  int n = env != nullptr ? std::atoi(env) : 30;
  return n > 0 ? n : 30;
}

TEST(CrashTest, AcknowledgedWritesSurviveKill9) {
  test::TempDir dir;
  std::mt19937 rng(std::random_device{}());
  const int rounds = Rounds();

  uint64_t next_key = 0;        // first key the next child will write
  uint64_t total_verified = 0;  // acknowledged writes checked after crashes
  int rounds_without_inflight = 0;  // rounds where the in-flight write did not land

  for (int round = 0; round < rounds; ++round) {
    int fds[2];
    ASSERT_EQ(0, ::pipe(fds));

    pid_t pid = ::fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
      ::close(fds[0]);
      ChildWriter(dir.path(), next_key, fds[1]);
    }
    ::close(fds[1]);

    // Collect acknowledgements until a random deadline, then kill.
    // Start just below this round's first key, so a child killed before its
    // first ack is handled correctly.
    int64_t max_acked = static_cast<int64_t>(next_key) - 1;
    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::milliseconds(5 + static_cast<int>(rng() % 60));
    std::string pending;  // bytes of a partially received ack
    auto drain = [&](int timeout_ms) {
      pollfd p{fds[0], POLLIN, 0};
      if (::poll(&p, 1, timeout_ms) <= 0) return false;
      char buf[4096];
      ssize_t n = ::read(fds[0], buf, sizeof(buf));
      if (n <= 0) return false;
      pending.append(buf, static_cast<size_t>(n));
      while (pending.size() >= sizeof(uint64_t)) {
        uint64_t idx;
        std::memcpy(&idx, pending.data(), sizeof(idx));
        max_acked = static_cast<int64_t>(idx);
        pending.erase(0, sizeof(uint64_t));
      }
      return true;
    };
    while (std::chrono::steady_clock::now() < deadline) drain(1);

    ASSERT_EQ(0, ::kill(pid, SIGKILL));
    int status = 0;
    ASSERT_EQ(pid, ::waitpid(pid, &status, 0));
    ASSERT_TRUE(WIFSIGNALED(status)) << "child exited early with code "
                                     << (WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    while (drain(0)) {}  // acks the child sent just before dying
    ::close(fds[0]);

    // Reopen and verify.
    std::unique_ptr<DB> db;
    Status s = DB::Open(CrashOptions(), dir.path(), &db);
    ASSERT_TRUE(s.ok()) << "round " << round << ": " << s.ToString();
    std::string v;
    for (int64_t i = static_cast<int64_t>(next_key); i <= max_acked; ++i) {
      auto k = static_cast<uint64_t>(i);
      Status g = db->Get(KeyFor(k), &v);
      ASSERT_TRUE(g.ok()) << "round " << round << ": lost acknowledged key " << k;
      ASSERT_EQ(ValueFor(k), v) << "round " << round << ": wrong value for key " << k;
      ++total_verified;
    }
    // At most one write (the one in flight) can exist beyond the last ack.
    uint64_t after = static_cast<uint64_t>(max_acked + 1);
    bool in_flight_landed = db->Get(KeyFor(after), &v).ok();
    if (!in_flight_landed) ++rounds_without_inflight;
    EXPECT_TRUE(db->Get(KeyFor(after + 1), &v).IsNotFound()) << "round " << round;

    next_key = in_flight_landed ? after + 1 : after;
  }

  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(CrashOptions(), dir.path(), &db).ok());
  const uint64_t tables = db->GetStats().num_tables;
  EXPECT_GT(tables, 0u) << "the crash test should have exercised flushes";
  // Data must have reached level 1 or deeper: compactions really ran.
  uint64_t deeper = 0;
  for (size_t level = 1; level < db->GetStats().files_per_level.size(); ++level) {
    deeper += db->GetStats().files_per_level[level];
  }
  EXPECT_GT(deeper, 0u) << "the crash test should have exercised compactions";

  RecordProperty("rounds", rounds);
  RecordProperty("acknowledged_writes_verified", static_cast<int>(total_verified));
  std::printf("[ crash    ] %d/%d kill -9 rounds recovered, %llu acknowledged writes verified, "
              "%d rounds ended without the in-flight write, %llu table files at the end "
              "(%llu below level 0)\n",
              rounds, rounds, static_cast<unsigned long long>(total_verified), rounds_without_inflight,
              static_cast<unsigned long long>(tables), static_cast<unsigned long long>(deeper));
}

}  // namespace
}  // namespace stratakv
