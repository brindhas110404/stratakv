# StrataKV build log

How StrataKV was built, one stage at a time. Each stage records the problem
being solved, the approach, what went wrong along the way, the measured
result, and what was left open for the next stage.

All numbers are single runs on an Apple Silicon MacBook Pro and a 2-core Linux
cloud VM. The README shows the current results; this log keeps each stage's.

---

## Stage 1: Make writes survive a crash

**Problem.** A key-value store has to keep every write it has acknowledged,
even if the process is killed at the worst possible moment, for example in
the middle of writing to disk.

**Approach.**
- **Write-ahead log (WAL):** every write is appended to a log file *before* it
  is applied in memory and before the caller is told it succeeded.
- **CRC-32C on every log record**, covering the length field as well, so
  recovery can tell a complete record from one cut short by a crash.
- **Recovery** replays the log on open, stops at the first incomplete or
  damaged record, and cuts that torn tail off the file so new records are not
  appended after garbage.
- **Memtable as a skip list** with one writer and lock-free readers: nodes
  are never moved or freed, so readers only need acquire loads.
- **Deletes as tombstones**, so an older value can be hidden later when data
  lives in several places.

**How it was tested.**
- A crash test that forks a writer process, kills it with `kill -9` at a random
  moment, reopens the database and checks every acknowledged write.
- The log's last record cut at *every* possible byte, plus flipped bytes and
  garbage tails.
- Random operations checked against `std::map` across reopens.
- Everything run under AddressSanitizer and ThreadSanitizer in CI, on Linux
  and macOS.

**What went wrong, and the fixes.**
- **Crash test edge case:** if the writer was killed before its first
  acknowledgement in a round, the test computed the wrong starting key. Fixed
  by starting each round's count just below its first key.
- **A misleading benchmark:** the `sync=true` write benchmark reported CPU
  time, but a synced write spends almost all its time waiting for the disk.
  Switched it to wall-clock time.
- **macOS durability surprise:** synced writes ran at about 255 per second on
  the Mac against about 11,000 on Linux. On macOS plain `fsync` does not force
  the drive to flush its own cache, so the code uses `F_FULLFSYNC`, which really
  waits. Kept on purpose: real durability over a faster but misleading number.

**Result.**
- 22 tests pass on Linux and macOS, clean under both sanitizers.
- Crash test: 200 of 200 `kill -9` rounds recovered on the Mac, twice
  (124,985 and 123,136 acknowledged writes verified), **0 lost**.
- About 2.1 M random reads/s from memory on the Mac.

**Still open.** Everything lives in memory and the log grows forever, so
memory use and restart time grow without limit.

---

## Stage 2: Move data from memory to sorted files on disk

**Problem.** Stage 1 kept all data in RAM and replayed the whole log on every
restart. Data has to move to disk, *without* opening a new window where a
crash could lose acknowledged writes.

**Approach.**
- **Flush:** when the memtable passes `write_buffer_size` (4 MB by default), it
  is written in sorted order to an immutable **SSTable** file: 4 KB data
  blocks, an index, a footer, and a CRC on every block.
- **MANIFEST:** a small text file listing the live table files and the
  current log. It is replaced atomically (write a temp file, fsync, rename,
  fsync the directory), so after a crash it is entirely old or entirely new.
- **Crash-safe flush order:** write and fsync the table, create a new log,
  *commit* by replacing the MANIFEST, then switch over and delete the old
  log. A crash before the commit replays the old log; a crash after it finds
  the data in the table. Files the MANIFEST does not list are removed on the
  next open.
- **Read path:** memtable first, then table files newest to oldest; the first
  version found wins. Each file keeps its index in memory, so a lookup costs
  at most one block read per file.
- **Reference-counted versions:** readers take a snapshot of (memtable, file
  list) and search with no lock; a flush installs a new snapshot, and the old
  one is freed when its last reader finishes.

**What the measurements showed, and the fixes.**
- **Without Bloom filters, missing keys are very slow.** Bloom filters were
  part of the Stage 2 plan, and a benchmark with them switched off shows why:
  with 35 table files, looking up a key that is not in the database reads a
  block from *every* file, 35 block reads and only about 2,500 lookups per
  second. **With a Bloom filter per table file** (10 bits per key, measured
  0.82% false positives), blocks read per missing key fall from 35 to 0.28,
  and lookups are about **84x faster** on the Mac (2.5 K to 208 K per second).
  Lookups of existing keys are about **15x faster** (4.7 K to 71 K per second).
- **AddressSanitizer caught a use-after-scope bug** in a test: a parsed key
  pointed into a temporary string that had already been destroyed. Fixed by
  keeping the string alive for as long as the parsed key is used.
- **The MANIFEST parser accepted one damaged byte.** A test flips *every*
  byte of a MANIFEST one at a time and expects each change to be detected; a
  change to the final newline was not. Harmless, but the parser now requires
  the checksum line to match exactly.
- **A wrong test expectation, not a bug:** a test expected 1,000 block reads
  for 1,000 missing keys but got 999. The last key sorted after every key in
  the file, so the in-memory index correctly ruled it out without reading.

**How it was tested.**
- The crash test now uses a 16 KB write buffer, so the database flushes every
  hundred or so writes and kills land in the *middle* of flushes.
- Deletes must hide values in older files; the newest value must win across
  10 files; random operations against `std::map` with tiny buffers and reopens;
  orphan files are cleaned up; a damaged MANIFEST or a missing table file must
  stop Open instead of silently losing data; readers run during flushes under
  ThreadSanitizer.

**Result.**
- 47 tests pass on the Mac and Linux, clean under both sanitizers.
- Crash test on Linux: 200 of 200 rounds recovered, **488,187** acknowledged
  writes verified, **0 lost**, with 3,960 table files flushed along the way.

**Still open.**
- **Reads from files are slow:** about 90 K per second against 1 to 2 M from
  memory, because every lookup does a `pread` system call and a CRC over a
  4 KB block, with no caching. Next: a block cache.
- **Table files pile up forever:** old versions and deleted keys are never
  removed, and every lookup may have to check every file. Next: compaction.

---

## Stage 3: Compaction, a block cache, and range scans

**Problem.** Stage 2 left two costs growing without limit. Table files piled
up forever, so every lookup could have to check every file, and overwritten
values and deleted keys stayed on disk. And every read from a file went to
the disk with no caching. There was also no way to read keys in order.

**Approach.**
- **Leveled compaction** (the LevelDB design) in a **background thread**.
  Files live in levels L0 to L6. Level 0 holds flushed files whose key ranges
  may overlap; from L1 down, each level is sorted with no overlaps and is about
  10x bigger than the one above. When level 0 has 4 files, or a deeper level
  is over its size target, the thread merges files into the next level,
  keeping only the newest version of each key and dropping deletion markers
  once nothing deeper could need them. The result is committed to the
  MANIFEST the same crash-safe way as a flush.
- **Write stalls:** if level 0 reaches 12 files, writes wait for compaction
  instead of letting reads get slower and slower.
- **A faster read path:** level-0 files newest first, then a binary search for
  the one file per deeper level whose key range covers the key.
- **An LRU block cache** (16 shards, each with its own lock) in front of every
  table read. Compaction reads skip the cache so one big merge cannot evict
  the blocks that lookups reuse.
- **Iterators and range scans** with snapshot isolation: a merging iterator
  over the memtable, the level-0 files and one stream per level, plus a layer
  that hides old versions, deleted keys, and writes newer than the snapshot.

**Subtle points handled in the design.**
- **Level 0 takes all its files at once.** L0 files overlap, so compacting
  only some of them could leave an older version of a key above a newer one.
- **Overlap uses the combined key range.** Two L0 inputs `[a..c]` and `[x..z]`
  must also pull in a level-1 file `[m..n]` sitting in the gap between them,
  or the merged output `[a..z]` would overlap it.
- **Files can be deleted while being read.** An open iterator keeps the old
  version alive; compaction deletes the files on disk, and the iterator keeps
  reading through its open file descriptors (allowed on POSIX).

**What went wrong, and the fixes.**
- **A lock found in review.** The first version of `NewIterator()` took the
  writer lock to read a consistent (version, sequence number) pair, so a range
  scan could get stuck behind a write that was stalled waiting for compaction.
  Fix: make the sequence number atomic and read it *before* the version. A
  write publishes its number only after its data is in the memtable, and a
  flush only moves data from the memtable into files, so every write up to
  that number is guaranteed to be in the version read next. No lock needed.
- **Two Stage 2 tests broke because the engine got better.** A Bloom filter
  test looked up keys like `missing123`, which sort after every real key, so
  the new key-range check skipped every file *before* asking the Bloom filter.
  Fixed by probing keys inside the files' ranges, and inserting in random
  order so every file spans the whole range (the range check alone still
  skipped 648 of 30,000 checks, which the test now allows). A corruption test
  damaged the first block of a file, which `Table::Open` now reads to learn
  the file's smallest key, so the damage was caught earlier, at Open. Split
  into two tests: one for a damaged middle block, one for a damaged first block.

**How it was tested.**
- The crash test now also runs compactions constantly (tiny level sizes), so
  kills land in the middle of merges and MANIFEST updates as well.
- A checker reads the MANIFEST and opens every table to verify the level
  invariants on disk: in each level from L1 down, files sorted with no
  overlapping key ranges, and no table file left behind that the MANIFEST does
  not list.
- Range scans and seeks compared with `std::map`; snapshot isolation while
  writes, flushes and compactions delete the iterator's own files; closing the
  database in the middle of a compaction; a Stage 2 database (everything in
  level 0) compacted when opened with Stage 3 code.
- All concurrency tests repeated 5 times under ThreadSanitizer: no races.

**Result** (Linux VM, same 200,000 keys, about 26 MB, written in random order):

| | Stage 2 layout (35 overlapping L0 files) | After Stage 3 |
|---|---|---|
| Files | 35 | 13 |
| Read an existing key | 73 K/s | 92 K/s; **621 K/s** with a 64 MB cache (8.5x) |
| Read a missing key | 204 K/s | **3.8 M/s** (18x) |
| Range scan | 213 K entries/s | 1.8 M/s; **5.5 M/s** with the cache (26x) |

- Write amplification on random overwrites: **3.6x** (bytes written to disk
  per byte of user data).
- 68 tests pass, clean under both sanitizers. Crash test: 200 of 200 rounds
  recovered, **302,668** acknowledged writes verified, **0 lost**, with 797 of
  801 files compacted below level 0.

**Still open.**
- How does this compare with the real thing? Next: benchmark against LevelDB
  on the same machine.
- Where does the time go? Next: profile a hot path. The table-driven CRC-32C
  (one byte at a time) is a likely target: CPUs have a CRC instruction.

---

## Stage 4: Measure against LevelDB, then profile and fix a hot spot

**Problem.** Every number so far compared StrataKV only with itself. How does
it compare with a real engine, and where does its time actually go?

**Approach.**
- **A head-to-head benchmark** (`bench/compare_leveldb.cc`): CMake downloads
  and builds Google's LevelDB 1.23 next to StrataKV, and one program runs the
  same six workloads on both: sequential and random writes, random reads,
  missing-key reads, hot reads, and seek-plus-scan. Same keys in the same
  order, same settings (no compression, 4 MB write buffer, 4 KB blocks, 2 MB
  files, 10-bit Bloom filters, 8 MB cache). Each result is the median of 3 runs.
- **Profile, don't guess:** Valgrind's callgrind on 20,000 random reads,
  counting the CPU instructions spent in each function.

**What the measurements showed.**
- **LevelDB was much faster at most things:** about 4x on random reads, 6x
  on scans, 2.3x on writes. StrataKV was faster only on missing keys (1.45x)
  and hot keys (1.28x).
- **The profile was unambiguous: 58% of all CPU instructions on random reads
  were inside the CRC-32C checksum**, which verifies every 4 KB block read.
  The Stage 1 version processed one byte per step through a lookup table.

**The fix.** Use the CPU's own CRC-32C instruction, which processes 8 bytes
at a time: SSE4.2 `crc32` on x86-64 (chosen at runtime, after checking the CPU
supports it) and ARMv8 `crc32cx` on Apple Silicon. The table version stays as
a fallback. A new test checks that both versions give identical results for
every length from 0 to 4 KB at every starting alignment, since a mismatch
would make files written on one machine fail their checksums on another.

**Result.**

| | Before | After |
|---|---|---|
| CPU instructions for 20,000 reads | 352.7 M | 160.3 M (2.2x fewer) |
| ...of which CRC | 205.5 M | 9.7 M (21x fewer) |
| Random reads vs LevelDB | 0.24x | 0.60x (StrataKV itself 2.0x faster) |
| Seek + scan vs LevelDB | 0.16x | 0.42x (2.0x faster) |
| Sequential / random writes vs LevelDB | 0.44x / 0.42x | 0.69x / 0.67x |
| Missing / hot reads vs LevelDB | 1.45x / 1.28x | 1.49x / 1.25x (unchanged: those paths do little checksumming) |

- 69 tests pass, clean under both sanitizers. Crash test: 200 of 200 rounds,
  **389,903** acknowledged writes verified, **0 lost**.
- **Final snapshot on the MacBook Pro** (median of 3 runs, which agreed within
  about 1%): against LevelDB, random writes 0.90x, random reads 0.81x,
  sequential writes 0.73x, scans 0.42x, and StrataKV ahead on missing keys
  (2.03x) and hot keys (1.66x). Hardware CRC confirmed in use (ARMv8). Crash
  test 200 of 200 rounds, 31,175 acknowledged writes verified, 0 lost. All
  CI jobs (Linux and macOS, normal, ASan, TSan) green on every commit.

**Being careful with the numbers.**
- **Noise:** LevelDB's results moved 15 to 20% between runs on this 2-core
  VM although its code never changed. So every comparison uses the median of
  3 runs, and the "before" numbers come from rebuilding the exact Stage 3
  code with the same benchmark program, not from an older single run.
- **A fairness bug in the benchmark itself, caught before running it:** the
  first draft settled LevelDB with `CompactRange`, which compacts everything
  into one level, a better layout than either engine reaches on its own.
  Replaced with waiting for LevelDB's own background work to finish (polling
  its stats until they stop changing), and StrataKV likewise no longer
  flushes early.
- **Checking claims against the source:** the benchmark notes first said
  LevelDB uses the hardware CRC. Its build log showed it was built *without*
  Google's crc32c library, so it uses a multi-byte software table instead.
  A guess about LevelDB's cache using one lock was also wrong (its
  `ShardedLRUCache` has 16 shards like StrataKV's) and was removed.
- **A surprise:** with the hardware CRC, scans in the in-process benchmark
  became faster *without* the block cache (8.0 M entries/s) than with it
  (5.7 M/s). The benchmark's files sit in the operating system's page cache,
  so re-reading and re-checking a block is now cheaper than the cache's lock
  and hash lookup. On a real disk the cache would matter far more.

**Why LevelDB is still faster at reads, scans and writes** (from its design,
not profiled): its blocks prefix-compress keys and use varint lengths (56 MB
on disk against StrataKV's 64 MB, so more data per cached block), its blocks
have restart points for binary search instead of a linear scan, and it
batches concurrent writers into one log write.

**What is next, if the project continues.** The profile already shows the
next two hot spots: zero-filling read buffers before `pread` (`memset`, 16%)
and the linear key scan inside a block (`memcmp`, 13%; restart points would
fix it). Beyond that: group commit for concurrent writers, prefix
compression, a public snapshot API, and reverse iteration.
