// Compaction: merge files from one level into the next.
//
// Why it is needed. Without it, every flush adds another level-0 file:
//   * reads get slower (each lookup may check every file),
//   * space is wasted (overwritten values and deleted keys stay on disk
//     forever, in older files).
//
// What it does. Take some files from level L and every file in level L+1
// whose key range overlaps them, merge them in sorted order, and write the
// result as new files in level L+1:
//   * for each key, keep only the NEWEST version (older ones are dead),
//   * drop a deletion marker (tombstone) once no deeper level could still
//     hold an older value it needs to hide,
//   * cut the output into files of about target_file_size.
// Then atomically swap inputs for outputs in the MANIFEST and delete the
// inputs.
//
// Choosing what to compact (same policy as LevelDB):
//   * level 0 when it has l0_compaction_trigger or more files: take ALL of
//     them (their ranges overlap each other, so taking a subset could leave
//     an older version of a key above a newer one);
//   * level L >= 1 when it holds more bytes than its target: take one file,
//     rotating through the key space so every part gets compacted in turn.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "stratakv/db.h"
#include "version.h"

namespace stratakv {

struct Compaction {
  int level = 0;          // inputs[0] come from here; outputs go to level + 1
  TableList inputs[2];    // [0] = level, [1] = level + 1
  std::shared_ptr<const Version> base;  // the version the inputs were picked from

  int output_level() const { return level + 1; }
  uint64_t InputBytes() const;
};

// Picks the next compaction from v, or returns false if none is needed.
// compact_pointer[level] remembers where the last compaction of each level
// ended (a user key), so the next one continues after it.
bool PickCompaction(std::shared_ptr<const Version> v, const Options& options,
                    std::vector<std::string>* compact_pointer, Compaction* c);

struct CompactionResult {
  TableList outputs;            // sorted by key, ready for output_level
  uint64_t bytes_read = 0;
  uint64_t bytes_written = 0;
  uint64_t entries_in = 0;
  uint64_t entries_dropped = 0;  // old versions and tombstones removed
};

// Runs the merge and writes output files. Does not touch the MANIFEST; the
// caller installs the result. new_file_number() must return unused numbers.
// Stops early (returning a non-OK status) if *stop becomes true.
Status RunCompaction(const Compaction& c, const Options& options, const std::string& dir,
                     const std::function<uint64_t()>& new_file_number, const ReadContext& ctx,
                     const std::atomic<bool>* stop, CompactionResult* result);

}  // namespace stratakv
