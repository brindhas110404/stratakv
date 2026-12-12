// Version: one consistent, immutable view of the whole database.
//
//   memtable                     newest writes, in memory
//   level 0: [f17] [f15]         files flushed from memtables; key ranges
//                                may overlap, newest file first
//   level 1: [a..f][g..m][n..z]  files sorted by key, NO overlaps
//   level 2: ...                 about 10x more data than level 1, and so on
//
// For any key, data in a lower-numbered level is always newer than data in
// a higher-numbered one, and within level 0 a newer file beats an older one.
// So a lookup checks: memtable, then level-0 files newest first, then at most
// ONE file per deeper level (found by binary search on key ranges), and the
// first version it finds is the answer.
//
// Readers hold a shared_ptr<const Version> and never lock while searching.
// Flushes and compactions build a new Version and swap it in.
#pragma once

#include <array>
#include <memory>
#include <string_view>
#include <vector>

#include "iterator.h"
#include "manifest.h"
#include "memtable.h"
#include "stratakv/db.h"
#include "table.h"

namespace stratakv {

using TableList = std::vector<std::shared_ptr<const Table>>;

struct Version {
  std::shared_ptr<MemTable> mem;
  // files[0]: newest first. files[1..]: sorted by smallest key, disjoint.
  std::array<TableList, kNumLevels> files;

  uint64_t LevelBytes(int level) const;
  size_t NumFiles() const;

  // Looks key up in the table files (not the memtable).
  // kFound / kDeleted / kNotPresent as for Table::Get.
  Status GetFromTables(std::string_view user_key, Table::LookupResult* result,
                       std::string* value, const ReadContext& ctx) const;

  // Files in `level` whose key range overlaps [smallest, largest] (user keys).
  TableList Overlapping(int level, std::string_view smallest, std::string_view largest) const;

  // Records the version's file lists in a MANIFEST state.
  void SaveTo(ManifestState* state) const;
};

// Iterator over all files of a level >= 1: one file after another, opening
// each only when the scan reaches it.
std::unique_ptr<InternalIterator> NewLevelIterator(TableList files, const ReadContext& ctx);

// Iterator over everything in the version: memtable + all files of all levels.
std::unique_ptr<InternalIterator> NewVersionIterator(std::shared_ptr<const Version> v,
                                                     const ReadContext& ctx);

// ---- compaction scoring ----

// Target size of a level >= 1: max_bytes_for_level_base * multiplier^(level-1).
uint64_t MaxBytesForLevel(const Options& options, int level);

// How urgently each level needs compaction; >= 1 means "do it".
// Level 0 is scored by file count (each L0 file adds a file to every lookup),
// deeper levels by size against their target.
double LevelScore(const Version& v, const Options& options, int level);

// The level with the highest score, and that score.
int BestLevelToCompact(const Version& v, const Options& options, double* score);

}  // namespace stratakv
