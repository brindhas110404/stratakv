# StrataKV build log

How StrataKV was built, one week at a time. Each week records the problem
being solved, the approach, what went wrong along the way, the measured
result, and what was left open for the next week.

All numbers are single runs on an Apple Silicon MacBook Pro and a 2-core Linux
cloud VM. See the README for full result tables.

---

## Week 1: Make writes survive a crash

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

## Week 2: Move data from memory to sorted files on disk

**Problem.** Week 1 kept all data in RAM and replayed the whole log on every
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
  part of the Week 2 plan, and a benchmark with them switched off shows why:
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

## Week 3: (next) Compaction and a block cache
