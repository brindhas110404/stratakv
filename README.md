# StrataKV

A persistent key-value storage engine in C++20, built as a log-structured
merge tree (LSM tree), the design behind Google's LevelDB and Meta's RocksDB.
The name comes from the layers (strata) an LSM tree keeps its data in: memory
first, then levels of sorted files on disk.

**Status: complete (Stage 4 of 4).**
- Crash-safe **write-ahead log** with checksums; concurrent in-memory **skip list**.
- Memory flushed to immutable sorted files (**SSTables**) with **Bloom filters**,
  tracked by an atomically updated **MANIFEST**.
- **Leveled compaction** in a background thread: files are merged down
  through levels L0 to L6, keeping only the newest version of each key and
  dropping deletions. Writes stall if compaction falls behind.
- An **LRU block cache** and **range scans** with snapshot isolation.
- **Benchmarked against Google's LevelDB** on the same machine, then
  **profiled**: checksums took 58% of read CPU time, so they now use the CPU's
  CRC-32C instruction (2x faster random reads and scans).

Every acknowledged write survives the process being killed with `kill -9`,
including in the middle of a flush or a compaction. The test suite checks this
with hundreds of real crashes.

How it was built, stage by stage, including what went wrong and how it was
fixed: **[docs/BUILD_LOG.md](docs/BUILD_LOG.md)**.

## Quick start

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -j
./build/stratakv_tests          # all tests, including the crash test
./build/stratakv_bench          # benchmarks

# optional: download LevelDB and compare (takes a few minutes)
cmake -S . -B build -DSTRATAKV_COMPARE_LEVELDB=ON
cmake --build build -j --target compare_leveldb
./build/compare_leveldb
```

Requires CMake 3.20+ and a C++20 compiler (Clang or GCC) on macOS or Linux.
GoogleTest and Google Benchmark are downloaded automatically by CMake.

```cpp
#include "stratakv/db.h"

stratakv::Options options;                 // see db.h for every knob
std::unique_ptr<stratakv::DB> db;
stratakv::Status s = stratakv::DB::Open(options, "/tmp/mydb", &db);

s = db->Put(stratakv::WriteOptions{}, "user:42", "hello");
std::string value;
s = db->Get("user:42", &value);          // OK, value == "hello"
s = db->Delete(stratakv::WriteOptions{}, "user:42");

// Range scan: every key from "user:100" onwards, in order.
auto it = db->NewIterator();
for (it->Seek("user:100"); it->Valid(); it->Next()) {
  // it->key(), it->value()
}
```

## Architecture

```
   Put / Delete                                Get / NewIterator
        |                                             |
        v                                             v
  1. write-ahead log (CRC-checked)        +--------------------------+
        |                                 | memtable (skip list)     |  newest
        v                                 +--------------------------+
  2. memtable                             | L0: [f41] [f40] [f38]    |  flushed files,
        |  full?                          |     ranges may overlap   |  newest first
        v                                 +--------------------------+
  3. flush to a level-0 file              | L1: [a..f][g..p][q..z]   |  sorted, no overlap,
                                          +--------------------------+  ~10 MB
     background thread:                   | L2: [..][..][..][..][..] |  ~100 MB
  4. compact L0 -> L1 -> L2 -> ...        | ...                      |  each level ~10x
                                          +--------------------------+
         block cache (LRU) in front of every file read
```

For any key, data in a lower-numbered level is always newer than data in a
deeper one. So a lookup checks the memtable, then the level-0 files newest
first, then **at most one file per deeper level**, found by binary search on key
ranges. The first version it finds is the answer.

A database directory:

```
MANIFEST      which .sst files are in which level, and which .log is current (plain text)
000013.log    the current write-ahead log
000012.sst    sorted table files
LOCK          stops a second process from opening the same directory
```

### Writes

1. Take the writer lock; assign the next **sequence number**.
2. Append a checksummed record to the **write-ahead log** (optionally fsync).
3. Insert into the **memtable**, then publish the new sequence number.
4. Return OK. This is the acknowledgement.

If the memtable has reached `write_buffer_size`, the write first **flushes** it.
If level 0 has piled up to `l0_stop_writes_trigger` files, the write first
**waits for compaction** (a write stall), rather than letting every read check
ever more files.

### A flush, and why it is crash safe

1. Write the memtable to a new level-0 **table file** in sorted order; fsync it.
2. Create a new, empty **log** file.
3. **Commit:** atomically replace the MANIFEST (write `MANIFEST.tmp`, fsync,
   rename, fsync the directory). It now lists the new table and the new log.
4. Point writers at the new log and readers at the new file list.
5. Delete the old log.

A crash before step 3 leaves the old MANIFEST, whose log still holds every
write; the half-made table is deleted as an orphan on the next open. A crash
after step 3 finds the data in the table.

### Compaction

A background thread repeatedly picks the level that most needs work:
- **Level 0** when it has `l0_compaction_trigger` (4) or more files. It takes
  *all* of them, because their key ranges overlap: taking only some could leave
  an older version of a key above a newer one.
- **Level L >= 1** when it holds more bytes than its target (10 MB for L1,
  then 10x per level). It takes one file, rotating through the key space.

It adds every file of the next level whose key range overlaps the inputs'
**combined** range, merges them in sorted order and writes new files to the
next level, cut at about `target_file_size` (2 MB). While merging:
- for each key only the **newest version** is kept;
- a **deletion marker** is dropped once no deeper level could still hold an
  older value it needs to hide.

Then it commits the swap of inputs for outputs to the MANIFEST and deletes
the inputs. The same commit-point rule as a flush makes it crash safe.

### Reads, the block cache, and iterators

- **Get:** memtable, then level-0 files whose key range covers the key, then one
  file per deeper level. Per file: **Bloom filter** first, then the in-memory
  **index** to find the one block, then the **block cache**, then the disk.
- **Block cache:** recently read blocks, already checksum-verified, kept in
  memory with LRU eviction (16 shards, each with its own lock). Compaction reads
  do not fill the cache, so a big merge cannot push out the blocks lookups reuse.
- **NewIterator:** merges the memtable, every level-0 file and one concatenated
  stream per deeper level, then hides old versions and deleted keys. It sees a
  **snapshot**: only writes with a sequence number up to the one current at
  creation. It keeps its memtable and files alive, so compaction can delete
  those files on disk while the iterator keeps reading them.

### Table file (SSTable) format

```
+----------------------+
| data block 0         |  sorted entries, about block_size (4 KB) each
| data block 1 ...     |
+----------------------+
| filter block         |  Bloom filter over every key in the file
+----------------------+
| index block          |  last key + offset + size of each data block
+----------------------+
| footer (48 bytes)    |  where the index and filter are; magic "STRATAKV"
+----------------------+
```

Every block ends with a CRC-32C, so a damaged block is reported as
`Corruption`, never returned as data. Entries are stored with an **internal
key**: the user key plus 8 bytes holding the sequence number and type, sorted
by user key and then newest first.

## Design decisions (and why)

| Decision | Why |
|---|---|
| **Log before memory** | A write is only acknowledged once it is in the log, so a crash can never lose an acknowledged write. |
| **CRC-32C on every log record and every table block** | Tells intact data from torn or damaged data. Same checksum as LevelDB and RocksDB. |
| **Deletes are tombstones**, not removals | An older value may sit in a deeper level; the newer tombstone hides it until compaction can drop both. |
| **Table files are immutable** | Written once, never edited: readers need no locks, and a crash can never leave a file half-changed. |
| **MANIFEST rewritten atomically (temp file + rename)** | Rename is atomic, so after a crash the MANIFEST is entirely old or entirely new. Plain text with its own checksum line, so you can `cat` it. |
| **Leveled compaction (LevelDB-style)** rather than size-tiered | Keeps one file per level per lookup and little wasted space (measured: about 4x write amplification on random overwrites). Tiered compaction writes less but reads and stores more. |
| **Level 0 compacts all its files at once; overlap uses the combined range** | L0 files overlap each other, and gaps between them can hide a level-1 file that must also be merged, or the output would overlap it. |
| **One background compaction thread** | Simple and deterministic. Flushes stay on the writer's thread; slow work (merging, writing files) never holds a lock. |
| **Write stalls at 12 level-0 files** | Back-pressure: without it, a fast writer would make reads slower and slower. |
| **Reference-counted versions** | Readers grab a snapshot pointer and read with no lock, while flushes and compactions swap in new versions. Checked with ThreadSanitizer. |
| **Iterator snapshot = sequence number read *before* the version** | A write publishes its sequence number only after it is in the memtable, so every write up to that number is in the version read next. No lock needed, so a scan never waits behind a stalled writer. |
| **Sharded LRU block cache; compaction does not fill it** | 16 locks instead of one for concurrent readers; one big merge cannot evict the working set. |
| **Bloom filter + key range check per file** | Missing keys skip almost every file without any disk read (measured 0.82% false positives at 10 bits per key). |
| **`sync` is a per-write option** | `sync=false` survives a process crash; `sync=true` also survives power loss. On macOS it uses `F_FULLFSYNC`, because plain `fsync` there does not flush the drive's cache. |
| **Any write, flush or compaction error stops further writes** | After a partial write, carrying on could hide later data from recovery. The DB returns the error until it is reopened. |

## Testing

69 tests in 15 suites, all also run under **AddressSanitizer + UndefinedBehaviorSanitizer** and
**ThreadSanitizer** in CI on Linux and macOS.

| Test suite | What it checks |
|---|---|
| `crash_test` | Forks a writer with tiny buffers and level sizes, so flushes **and** background compactions run constantly; kills it with `SIGKILL` at a random moment; reopens; checks every acknowledged write. Repeated for many rounds on the same database. |
| `compaction_test` | Data moves to deeper levels and survives reopen; **level invariants** checked on disk (files in L1+ sorted and non-overlapping, no leaked files); overwrites and deletes reclaim space; random operations against `std::map`; a Stage 2 database (all level 0) gets compacted; concurrent readers during compactions; closing mid-compaction. |
| `iterator_test` | Merging iterator order; scans and seeks match `std::map` with data spread over memtable, L0 and deeper levels; **snapshot isolation** while writes, flushes and compactions (deleting the iterator's own files) happen. |
| `block_cache_test` | Hits and misses, capacity, LRU keeps a hot block, evicted blocks stay valid for their reader, repeated DB reads never touch the disk. |
| `flush_test` | Stage 2 behaviour with compaction turned off: data across memory and files, deletes hiding older values, orphan cleanup, damaged MANIFEST or missing table fails Open, Bloom skip rate, concurrent readers during flushes. |
| `table_test` | Many blocks; versions and tombstones; Bloom vs no Bloom; damaged blocks detected (first block already at Open); truncated and foreign files. |
| `crc32c_test` | Known answers from RFC 3720; the hardware CRC instruction and the portable table version agree for every length 0 to 4 KB and every starting alignment. Prints which one is in use. |
| `bloom_test`, `manifest_test`, `wal_test`, `db_test`, `skiplist_test` | No false negatives; every changed MANIFEST byte detected; Stage 2 MANIFEST still readable; torn log tails at every cut point; basics and concurrency. |

```bash
# ThreadSanitizer build
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DSTRATAKV_SANITIZER=thread -DSTRATAKV_BUILD_BENCH=OFF
cmake --build build-tsan -j && ./build-tsan/stratakv_tests

# a longer crash run
STRATAKV_CRASH_ROUNDS=500 ./build/stratakv_tests --gtest_filter='Crash*'
```

## Results

Measured on two machines: an **Apple Silicon MacBook Pro** (8 cores, macOS,
Apple Clang 17) and a **2-core Linux cloud VM** (GCC 13). Numbers vary a lot
between machines; earlier stages' numbers are in the
[build log](docs/BUILD_LOG.md).

| Check | MacBook Pro | Linux VM |
|---|---|---|
| Tests | 69 / 69 pass | 69 / 69 pass, also clean under ASan+UBSan and TSan |
| CI (GitHub Actions) | macOS: normal, ASan, TSan all pass | Linux: normal, ASan, TSan all pass |
| Crash test, 200 rounds, with compaction | 200 / 200 `kill -9` rounds recovered, **31,175** acknowledged writes verified, **0 lost** | 200 / 200 rounds recovered, **389,903** acknowledged writes verified, **0 lost** |
| CRC-32C | hardware (ARMv8 CRC instruction) | hardware (SSE4.2) |

(The Mac verifies fewer writes in the same 200 rounds because every flush
waits for `F_FULLFSYNC`, a real flush of the drive's cache, about 4 ms.)

### Against LevelDB

Google's LevelDB 1.23, built from source next to StrataKV
(`-DSTRATAKV_COMPARE_LEVELDB=ON`, then `./build/compare_leveldb`). Same
machine, same keys in the same order, same settings for both: 500,000 entries,
16 B keys, 100 B values, no compression, 4 MB write buffer, 4 KB blocks, 2 MB
files, 10-bit Bloom filters, 8 MB block cache. Reads run after each engine's
own background compactions have finished. Median of 3 runs on each machine.

| Workload | StrataKV (Mac) | LevelDB (Mac) | **StrataKV / LevelDB, Mac** | StrataKV / LevelDB, Linux |
|---|---|---|---|---|
| Sequential writes | 272 K/s | 374 K/s | 0.73x | 0.69x |
| Random writes | 233 K/s | 259 K/s | **0.90x** | 0.67x |
| Random reads (keys exist) | 370 K/s | 455 K/s | **0.81x** | 0.60x |
| Reads of missing keys | **1.87 M/s** | 920 K/s | **2.03x** | 1.49x |
| Hot reads (1% of keys) | **1.84 M/s** | 1.11 M/s | **1.66x** | 1.25x |
| Seek + scan 100 (entries/s) | 6.3 M/s | 15.0 M/s | 0.42x | 0.42x |

On the Mac, the three runs agreed within about 1%; the Linux VM was noisier
(15 to 20% between runs).

**Reading this honestly.** LevelDB is faster at writes, random reads and,
clearly, scans. Its blocks are smaller (keys are prefix-compressed, lengths
are varints: 56 MB on disk against StrataKV's 64 MB), so more of the data fits
in each cached block, and its block format supports binary search inside a
block. StrataKV is faster when a key is missing and on hot keys, on both
machines; LevelDB was not profiled, so the exact reason is not known. These
are measurements on two machines, not universal truths.

### Profiling: one hot spot, found and fixed

Callgrind on 20,000 random reads (Linux VM) showed **58% of all CPU
instructions** inside the CRC-32C checksum (verifying every 4 KB block read).
The original version processed one byte per step through a lookup table. It
now uses the CPU's CRC-32C instruction (SSE4.2 on x86-64, ARMv8 CRC on Apple
Silicon), 8 bytes per instruction, with the table version kept as a fallback
and tested against it.

| Same 20,000 reads | Before | After |
|---|---|---|
| CPU instructions, total | 352.7 M | 160.3 M (2.2x fewer) |
| CPU instructions in CRC | 205.5 M | 9.7 M (21x fewer) |

| Against LevelDB, Linux VM (median of 3) | Before | After | StrataKV speedup |
|---|---|---|---|
| Random reads | 0.24x | 0.60x | 2.0x |
| Seek + scan 100 | 0.16x | 0.42x | 2.0x |
| Sequential writes | 0.44x | 0.69x | 1.4x |
| Random writes | 0.42x | 0.67x | 1.3x |
| Missing / hot reads | 1.45x / 1.28x | 1.49x / 1.25x | no change (no CRC on those paths) |

The next hot spots in the same profile: zero-filling read buffers before
`pread` (`memset`, 16%) and the linear key scan inside a block (`memcmp`, 13%).

### Compaction and the block cache

The same 200,000 keys (about 26 MB, written in random order), read in
different layouts (`./build/stratakv_bench`):

| Layout | Read existing key (Mac / Linux) | Read missing key (Mac / Linux) | Seek + scan 100, entries/s (Mac / Linux) |
|---|---|---|---|
| Level 0 only (no compaction), no cache: 35 overlapping files | 374 K / 338 K | 463 K / 439 K | 1.29 M / 983 K |
| Compacted into levels, no cache: about 15 files | 554 K / 550 K | **3.07 M / 4.8 M** | 6.3 M / **8.0 M** |
| Levels + 64 MB cache (all data fits) | **1.39 M / 706 K** | | **11.4 M** / 5.7 M |

Compaction makes missing-key reads 6 to 11x faster and scans 5 to 8x faster
on both machines. The block cache behaves differently on the two: on the Mac
it nearly doubles scan speed, while on the Linux VM, scans were faster
**without** it. There the files sit in the operating system's page cache and
the hardware CRC is cheap, so re-reading and re-checking a block costs less
than the cache's lock and hash lookup. On a real disk, or with data that does
not fit in the page cache, the block cache would matter far more.

**Write amplification.** Writing 200,000 random keys (100,000 distinct,
22 MB of user data) with compaction on: about **4 bytes written to disk per
byte of user data** (3.96x on both machines), 13 MB live on disk at the end.

**Other benchmarks** (16 B keys, 100 B values, default options):

| Benchmark | MacBook Pro | Linux VM |
|---|---|---|
| Sequential writes | ~407 K ops/s | ~977 K ops/s |
| Random writes | ~373 K ops/s | ~657 K ops/s |
| Writes with `sync=true` | ~256 ops/s (`F_FULLFSYNC`) | ~16 K ops/s |
| Random reads, 100 K keys | ~1.05 M ops/s | ~522 K ops/s |
| Random reads, 1 M keys | ~410 K ops/s | ~314 K ops/s |
| Reads of missing keys | ~6.3 M ops/s | ~4.8 M ops/s |

## Limitations (what production engines do that StrataKV does not)

- **No write batching or group commit.** Each write is its own log append;
  LevelDB merges concurrent writers into one log write.
- **No compression, no prefix compression, no restart points in blocks.**
  Files are larger than LevelDB's and a block is scanned linearly.
- **One compaction thread**, no subcompactions, no rate limiting, and no
  slowdown before the hard write stop.
- **Iterators are forward only**, and there is no public snapshot API (an
  iterator is the only way to read a point in time).
- **The MANIFEST is rewritten in full** on every change, instead of appending
  edits to a log. Fine for hundreds of files, not for millions.
- **Tested on Linux and macOS only**, on local file systems.

## Project layout

```
include/stratakv/   public API: db.h (DB, Options, Iterator, DBStats), status.h
src/
  db.cc             DB: open/recovery, write path, flush, background compaction thread, stalls
  version.*         a consistent view: memtable + files per level; lookups, overlaps, scores
  compaction.*      picking compaction inputs; the merge that writes the next level
  db_iter.*         user-facing iterator: snapshot, newest version, hides deletions
  iterator.*        internal iterator interface and the merging iterator
  block_cache.*     sharded LRU cache of table blocks
  table_format.h    SSTable layout: blocks, footer, checksums
  table_builder.*   writes a table file
  table.*           reads a table file: lookups and iteration
  bloom.*           Bloom filter
  manifest.*        MANIFEST encoding (levels), atomic replace, file names
  memtable.*        versioned entries on top of the skip list
  skiplist.h        concurrent skip list (one writer, lock-free readers)
  wal.*             write-ahead log writer and reader
  internal_key.h    user key + sequence number + type, and their order
  file_util.*       POSIX file helpers: fsync, atomic write, pread
  crc32c.*          CRC-32C: CPU instruction (x86-64 SSE4.2, ARMv8) with a table fallback
  coding.h          little-endian encoding helpers
tests/              GoogleTest suites, including the crash test
bench/db_bench.cc   Google Benchmark suite
bench/compare_leveldb.cc   StrataKV vs LevelDB (optional, -DSTRATAKV_COMPARE_LEVELDB=ON)
docs/BUILD_LOG.md   stage-by-stage build log
```

## Roadmap

- [x] **Stage 1:** skip list memtable, write-ahead log with checksums, crash recovery, Put/Get/Delete, crash test, sanitizers, CI
- [x] **Stage 2:** flush memtables to SSTable files with a block index and Bloom filters; atomic MANIFEST; log rotation; orphan cleanup
- [x] **Stage 3:** leveled compaction in a background thread with write stalls; LRU block cache; iterators and range scans with snapshot isolation
- [x] **Stage 4:** head-to-head benchmark against LevelDB on the same machine; profiled reads with callgrind and replaced the table CRC with the CPU's CRC-32C instruction (2x faster reads and scans); limitations written up

**Possible next steps:** group commit for concurrent writers; restart points
and prefix compression in blocks; avoiding the buffer zero-fill on reads;
a public snapshot API; reverse iteration.
