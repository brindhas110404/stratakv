# StrataKV

A persistent key-value storage engine in C++20, built step by step as a
log-structured merge tree (LSM tree), the design behind Google's LevelDB and
Meta's RocksDB. The name comes from the layers (strata) an LSM tree keeps its
data in: memory first, then sorted files on disk.

**Status: Week 2 of 4 done.**
- **Week 1:** every write goes to a checksummed write-ahead log before it is
  acknowledged, then into a concurrent in-memory skip list.
- **Week 2:** when memory fills up, it is written out as an immutable sorted
  file (SSTable) with a Bloom filter. A MANIFEST, updated atomically, records
  which files are live. Reads check memory, then files from newest to oldest.

How it was built, week by week, including what went wrong and how it was
fixed: **[docs/BUILD_LOG.md](docs/BUILD_LOG.md)**.

Every acknowledged write survives the process being killed with `kill -9`,
including in the middle of writing a table file. The test suite checks this
with hundreds of real crashes.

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

stratakv::Options options;                 // write_buffer_size, block_size, bloom_bits_per_key
std::unique_ptr<stratakv::DB> db;
stratakv::Status s = stratakv::DB::Open(options, "/tmp/mydb", &db);
s = db->Put(stratakv::WriteOptions{}, "user:42", "hello");
std::string value;
s = db->Get("user:42", &value);          // OK, value == "hello"
s = db->Delete(stratakv::WriteOptions{}, "user:42");
s = db->Get("user:42", &value);          // NotFound
```

## Architecture

```
            Put / Delete                                   Get
                 |                                          |
                 v                                          v
   1. append to the log (CRC-checked)          +------------------------+
                 |                             |  memtable (newest)     |  skip list in memory
                 v                             +------------------------+
   2. insert into the memtable                              | not found
                 |                                          v
   memtable full? (write_buffer_size)          +------------------------+
                 | yes                          |  000012.sst            |  newest file
                 v                             |  000009.sst            |  Bloom filter first,
   3. flush: write it out as a sorted file     |  000006.sst  ...       |  then 1 block read
      (SSTable), switch to a new log           +------------------------+
```

A database directory looks like this:

```
MANIFEST      which .sst files are live and which .log is current (plain text)
000013.log    the current write-ahead log
000012.sst    sorted table files, newest has the highest number
000009.sst
LOCK          stops a second process from opening the same directory
```

### The write path

1. Take the writer lock and assign the next **sequence number**.
2. Append a checksummed record to the **write-ahead log** (optionally fsync).
3. Only after the log write succeeds, insert into the **memtable**.
4. Return OK. This is the acknowledgement.

If the memtable has reached `write_buffer_size`, the write first **flushes** it.

### A flush, and why it is crash safe

1. Write the memtable to a new **table file** in sorted order, and fsync it.
2. Create a new, empty **log** file.
3. **Commit:** atomically replace the MANIFEST (write `MANIFEST.tmp`, fsync,
   rename over `MANIFEST`, fsync the directory). It now lists the new table
   and the new log.
4. Point writers at the new log and readers at the new file list.
5. Delete the old log.

Crash before step 3: the old MANIFEST still names the old log, which holds
every write. Recovery replays it, and the half-made table is deleted as an
orphan. Crash after step 3: the data is in the table, and recovery starts from
the new empty log. There is no moment where an acknowledged write exists only
in memory.

### The read path

1. Look in the memtable.
2. Then in each table file, **newest first**. Every entry in a newer file was
   written after every entry in an older one, so the first version found is
   the current one. A deletion marker (tombstone) means NotFound.
3. Per file: ask the **Bloom filter**. If it says "not here", skip the file
   with no disk read. Otherwise, binary-search the in-memory **index** for the
   one data block that could hold the key, read that block and scan it.

Readers take no lock while searching. They grab a reference-counted snapshot
(a "version": memtable + list of files) and use it. A flush builds a *new*
version and swaps the pointer, so in-progress reads finish on the old one,
which is freed when its last reader is done.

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
| **CRC-32C on every log record and every table block** | Tells complete, intact data from torn or damaged data. Same checksum as LevelDB and RocksDB. |
| **Torn log tail is cut off on recovery** | Otherwise new records would be appended after garbage and be unreadable at the next recovery. |
| **Deletes are tombstones**, not removals | An older value may sit in an older file. The newer tombstone is what hides it. |
| **Table files are immutable** | Written once, never edited, so readers need no locks and a crash can never leave a file half-changed. |
| **MANIFEST rewritten atomically (temp file + rename)** | Rename is atomic, so after a crash the MANIFEST is entirely old or entirely new. Plain text, so you can `cat` it. It has its own checksum line. |
| **Unlisted files are deleted on open** | A file the MANIFEST does not name is a leftover from a crashed flush. Unknown file names are left alone. |
| **One Bloom filter per table, 10 bits per key** | About a 1% false-positive rate (measured: 0.82%). Missing keys skip almost every file without touching the disk. |
| **Index kept in memory, one block read per lookup** | Each file costs at most one disk read for a lookup, and zero if the Bloom filter rules it out. |
| **Flush happens before a write, not after** | If a flush fails, the error is returned for a write that has *not* happened, so a reported failure never hides a durable write. |
| **Reference-counted versions** | Lock-free reads that stay correct while a flush swaps the file list. Checked with ThreadSanitizer. |
| **`sync` is a per-write option** | `sync=false` survives a process crash; `sync=true` also survives power loss. On macOS it uses `F_FULLFSYNC`, because plain `fsync` there does not flush the drive's cache. |
| **A `LOCK` file with `flock`** | Two processes writing one database would corrupt it, so a second `Open` of the same directory fails. |
| **A failed write or flush stops all further writes** | After a partial write, carrying on could hide later data from recovery. The DB returns the error until it is reopened. |

## Testing

47 tests in 9 suites, all also run under **AddressSanitizer + UndefinedBehaviorSanitizer** and
**ThreadSanitizer** in CI on Linux and macOS.

| Test suite | What it checks |
|---|---|
| `crash_test` | Forks a writer with a tiny 16 KB write buffer (a flush every ~100 writes), kills it with `SIGKILL` at a random moment, reopens, and checks every acknowledged write. Kills land mid-write *and* mid-flush. |
| `flush_test` | Data spread over memory and many files; deletes hiding values in older files; newest value winning across 10 files; random operations against `std::map` with tiny buffers and reopens; orphan cleanup; damaged MANIFEST and missing tables fail Open; Bloom skip rate; concurrent readers during flushes. |
| `table_test` | Thousands of keys over many blocks; versions and tombstones; Bloom vs no-Bloom block reads; flipped bytes in a data block; truncated and foreign files. |
| `bloom_test` | No false negatives, ever; false-positive rate under 2% at 10 bits per key; more bits means fewer false positives. |
| `manifest_test` | Round trip; **every** single-byte change is detected; atomic replace leaves no temp file; file-name parsing. |
| `wal_test` | Torn tail at every possible cut point, flipped bytes, garbage tails. |
| `db_test`, `skiplist_test`, `crc32c_test` | Week 1 basics, concurrency and known answers. |

```bash
# ThreadSanitizer build
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug -DSTRATAKV_SANITIZER=thread -DSTRATAKV_BUILD_BENCH=OFF
cmake --build build-tsan -j && ./build-tsan/stratakv_tests

# a longer crash run
STRATAKV_CRASH_ROUNDS=500 ./build/stratakv_tests --gtest_filter='Crash*'
```

## Results

Measured on an Apple Silicon MacBook Pro (8 cores, macOS, Apple Clang 17) and
a 2-core Linux cloud VM (GCC 13). Single runs, not tuned; numbers vary between
machines and with whatever else is running.

| Check | MacBook Pro | Linux VM |
|---|---|---|
| Tests | 47 / 47 pass | 47 / 47 pass, also clean under ASan+UBSan and TSan |
| Crash test | 30 / 30 `kill -9` rounds recovered, 0 lost | 200 / 200 rounds recovered, **488,187** acknowledged writes verified, **0 lost**, 3,960 table files flushed along the way |
| Bloom filter, 10 bits per key | 0.82% false-positive rate | 0.82% false-positive rate |

**Bloom filters.** 200,000 keys written in random order with a 1 MB write
buffer, giving 35 table files with overlapping key ranges:

| Lookup | Without Bloom | With Bloom (10 bits/key) | Speedup |
|---|---|---|---|
| Key exists (Mac) | 4.7 K ops/s, 18.4 blocks read per lookup | **71 K ops/s**, 1.1 blocks | **~15x** |
| Key missing (Mac) | 2.5 K ops/s, 35 blocks read per lookup | **208 K ops/s**, 0.28 blocks | **~84x** |
| Key exists (Linux) | 5.1 K ops/s | 77 K ops/s | ~15x |
| Key missing (Linux) | 2.7 K ops/s | 218 K ops/s | ~80x |

**Other benchmarks** (16 B keys, 100 B values, default 4 MB write buffer):

| Benchmark | MacBook Pro | Linux VM |
|---|---|---|
| Sequential writes | ~331 K ops/s | ~668 K ops/s |
| Random writes | ~312 K ops/s | ~444 K ops/s |
| Writes with `sync=true` | ~250 ops/s | ~10 K ops/s |
| Random reads, 100 K keys (mostly from table files) | ~90 K ops/s | ~96 K ops/s |
| Random reads, 1 M keys | ~67 K ops/s | ~60 K ops/s |
| Reads of missing keys | ~3.3 M ops/s | ~3.0 M ops/s |

Synced writes are slow on the Mac on purpose: plain `fsync` on macOS does not
force the drive to flush its own cache, so StrataKV uses `F_FULLFSYNC`, which
waits until the data is really on stable storage (about 4 ms per write).

**Known costs, on purpose for now.** Every table read is a `pread` system call
plus a CRC over a 4 KB block, with no caching, which is why reads from files
are much slower than reads from memory (Week 1: about 1 to 2 M ops/s). Table
files also pile up without limit. Weeks 3 and 4 address exactly these.

## Project layout

```
include/stratakv/   public API: db.h, status.h
src/
  db.cc             DB: open, recovery, write path, flush, read path
  memtable.*        versioned entries on top of the skip list
  skiplist.h        concurrent skip list (one writer, lock-free readers)
  wal.*             write-ahead log writer and reader
  table_format.h    SSTable layout: blocks, footer, checksums
  table_builder.*   writes a table file
  table.*           reads a table file (index + Bloom filter in memory)
  bloom.*           Bloom filter
  manifest.*        MANIFEST encoding, atomic replace, file names
  internal_key.h    user key + sequence number + type, and their order
  file_util.*       POSIX file helpers: fsync, atomic write, pread
  crc32c.*          CRC-32C checksum
  coding.h          little-endian encoding helpers
tests/              GoogleTest suites, including the crash test
bench/              Google Benchmark suite
```

## Roadmap

- [x] **Week 1:** skip list memtable, write-ahead log with checksums, crash recovery, Put/Get/Delete, crash test, sanitizers, CI
- [x] **Week 2:** flush memtables to SSTable files with a block index and Bloom filters; read path across memory and files; atomic MANIFEST; log rotation; orphan cleanup; crash test through flushes
- [ ] **Week 3:** background compaction (merge files into levels, drop old versions and tombstones); block cache with LRU eviction; iterators and range scans
- [ ] **Week 4:** benchmarks against LevelDB on the same machine; profile and speed up one hot path (for example hardware CRC); design write-up
