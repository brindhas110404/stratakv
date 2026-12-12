# StrataKV

A persistent key-value storage engine in C++20, built step by step toward a
log-structured merge tree (LSM tree), the design behind Google's LevelDB and
Meta's RocksDB.

**Status: Week 1 of 4 done.** Writes are logged to a crash-safe write-ahead log
and kept in a concurrent in-memory skip list. Every acknowledged write survives
the process being killed with `kill -9`, which the test suite checks with real
crashes.

## Quick start

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -j
./build/stratakv_tests          # all tests, including the crash test
./build/stratakv_bench          # benchmarks
```

Requires CMake 3.20+ and a C++20 compiler (Clang or GCC) on macOS or Linux.
GoogleTest and Google Benchmark are downloaded automatically by CMake.

```cpp
#include "stratakv/db.h"

std::unique_ptr<stratakv::DB> db;
stratakv::Status s = stratakv::DB::Open(stratakv::Options{}, "/tmp/mydb", &db);
s = db->Put(stratakv::WriteOptions{}, "user:42", "hello");
std::string value;
s = db->Get("user:42", &value);          // OK, value == "hello"
s = db->Delete(stratakv::WriteOptions{}, "user:42");
s = db->Get("user:42", &value);          // NotFound
```

## How a write works

```
Put(key, value)
   |
   |  1. take the writer lock, assign the next sequence number
   v
+-------------------+      2. append a checksummed record      +-----------+
|   write-ahead     | ---------------------------------------> |  wal.log  |
|   log (WAL)       |         (optionally fsync)               |  on disk  |
+-------------------+                                          +-----------+
   |
   |  3. only after the log write succeeds:
   v
+-------------------+
| memtable          |  sorted skip list in memory; readers use it with no lock
| (key, seq, value) |
+-------------------+
   |
   |  4. return OK  <- this is the "acknowledgement"
```

On `Open`, the log is replayed into a fresh memtable. If the process died in
the middle of a write, the last record is incomplete or fails its checksum.
Recovery stops there, cuts the broken bytes off the file, and appends new
records after the last good one.

## Design decisions (and why)

| Decision | Why |
|---|---|
| **Log before memory** | A write is only acknowledged once it is in the log, so a crash can never lose an acknowledged write. |
| **CRC-32C on every log record**, covering the length field too | Tells a complete record from a torn or damaged one. A damaged length is caught, not trusted. Same checksum as LevelDB and RocksDB. |
| **Torn tail is cut off on recovery** | Without this, new records would be appended after garbage and be unreadable on the next recovery. A test checks exactly this. |
| **Deletes are tombstones**, not removals | Once data lives in files on disk (Week 2), an old value may sit in an older file. The newer tombstone is what hides it. |
| **Entries sorted by key, then newest first** | A lookup seeks to `(key, newest)` and the first match is the current value. This is also the order needed to write sorted files. |
| **Skip list with one writer and lock-free readers** | Nodes are never moved or freed, so readers only need acquire loads to see fully built nodes. Writers publish with release stores. Checked with ThreadSanitizer. |
| **`sync` is a per-write option** | `sync=false` survives a process crash (the data is already in the OS). `sync=true` also survives power loss, at the cost of waiting for the disk. Same trade-off as LevelDB. On macOS it uses `F_FULLFSYNC`, because plain `fsync` there does not flush the drive's cache. |
| **A `LOCK` file with `flock`** | Two processes appending to one log would corrupt it, so a second `Open` of the same directory fails. |
| **A failed log write stops all further writes** | After a partial write, appending more would hide later records from recovery. The DB returns the error until it is reopened. |

## Testing

| Test | What it checks |
|---|---|
| `crash_test` | Forks a writer process, kills it with `SIGKILL` at a random moment, reopens, and checks every acknowledged write. Repeats for many rounds on the same database. |
| `wal_test` | Torn tail at **every** possible cut point of the last record, flipped bytes in payload and length, garbage tails, round trips. |
| `db_test` | Put/Get/Delete/overwrite, binary and empty keys, random operations against `std::map` across reopens, concurrent readers during writes, locking. |
| `skiplist_test` | Random inserts against `std::set`, ordering, `Seek`, and 3 reader threads scanning while a writer inserts. |
| `crc32c_test` | Known answers from RFC 3720. |

All tests also run under **AddressSanitizer + UndefinedBehaviorSanitizer** and
**ThreadSanitizer** in CI, on Linux and macOS:

```bash
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DSTRATAKV_SANITIZER=thread -DSTRATAKV_BUILD_BENCH=OFF
cmake --build build-tsan -j && ./build-tsan/stratakv_tests
```

Run more crash rounds with `STRATAKV_CRASH_ROUNDS=500 ./build/stratakv_tests --gtest_filter='Crash*'`.

### Results so far

Measured on two machines: an Apple Silicon MacBook Pro (8 cores, macOS, Apple
Clang 17) and a 2-core Linux cloud VM (GCC 13). Single runs, not tuned; treat
them as rough.

| Check | MacBook Pro | Linux VM |
|---|---|---|
| Unit tests | 22 / 22 pass | 22 / 22 pass, also clean under ASan+UBSan and TSan |
| Crash test (`STRATAKV_CRASH_ROUNDS=200`) | 200 / 200 rounds, twice: 124,985 and 123,136 acknowledged writes verified, 0 lost | 200 / 200 rounds, 101,254 acknowledged writes verified, 0 lost |

| Benchmark (16 B keys, 100 B values) | MacBook Pro | Linux VM |
|---|---|---|
| Random reads, 100 K keys | ~2.13 M ops/s | ~1.12 M ops/s |
| Random reads, 1 M keys | ~959 K ops/s | ~478 K ops/s |
| Reads of missing keys | ~7.0 M ops/s | ~6.9 M ops/s |
| Random writes | ~333 K ops/s | ~358 K ops/s |
| Sequential writes | ~411 K ops/s | ~1.05 M ops/s |
| Writes with `sync=true` | ~255 ops/s | ~11 K ops/s |

Why synced writes are so much slower on the Mac: plain `fsync` on macOS does not
force the drive to flush its own cache, so StrataKV uses `F_FULLFSYNC`, which
waits until the data is really on stable storage (about 4 ms per write). That
is the honest cost of real durability on this hardware.

Week 1 keeps everything in memory and the log grows forever, so these numbers
are not comparable with LevelDB yet. That comparison is planned for Week 4.

## Project layout

```
include/stratakv/   public API: db.h, status.h
src/
  db.cc            DB: open, recovery, write path, read path
  memtable.*       versioned entries on top of the skip list
  skiplist.h       concurrent skip list (one writer, lock-free readers)
  wal.*            write-ahead log writer and reader
  crc32c.*         CRC-32C checksum
  coding.h         little-endian encoding helpers
tests/             GoogleTest suites, including the crash test
bench/             Google Benchmark suite
```

## Roadmap

- [x] **Week 1:** skip list memtable, write-ahead log with checksums, crash recovery, Put/Get/Delete, crash test, sanitizers, CI
- [ ] **Week 2:** flush full memtables to sorted string table (SSTable) files with a block index; read path across memtable + files; Bloom filters; log rotation
- [ ] **Week 3:** background compaction (merging files, dropping old versions and tombstones); block cache with LRU eviction; iterators and range scans
- [ ] **Week 4:** benchmarks against LevelDB on the same machine; profile and speed up one hot path; design write-up
