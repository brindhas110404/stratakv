// MANIFEST: the single source of truth for which files make up the database.
//
// A database directory holds:
//   MANIFEST       which table files are live, which log is current
//   000007.log     the current write-ahead log
//   000005.sst     table files (immutable, sorted)
//   LOCK           prevents two processes from opening the directory
//
// The MANIFEST is small and is rewritten in full on every change using
// WriteFileAtomically (write temp file, fsync, rename). Rename is atomic, so
// after a crash the MANIFEST is always either the old version or the new
// one, never half-written. Any .sst or .log file the MANIFEST does not list
// is left over from an interrupted flush and is deleted on the next open.
//
// Format (plain text, so it is easy to inspect with `cat`):
//
//   stratakv-manifest 2
//   next_file 19
//   last_sequence 120345
//   log 18
//   level 0 17 15         <- level 0: newest first, key ranges may overlap
//   level 1 9 12 4        <- level 1+: sorted by key, no overlaps
//   level 2 3
//   crc 1a2b3c4d          <- CRC-32C of all the lines above
//
// Version 1 (Stage 2) had a single "tables" line instead of "level" lines;
// it is still read, as level 0.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "stratakv/status.h"

namespace stratakv {

// Number of levels in the LSM tree (L0 to L6), as in LevelDB.
constexpr int kNumLevels = 7;

struct ManifestState {
  uint64_t next_file_number = 1;
  uint64_t last_sequence = 0;
  uint64_t log_number = 0;
  // Table file numbers per level. Level 0 newest first.
  std::vector<std::vector<uint64_t>> levels = std::vector<std::vector<uint64_t>>(kNumLevels);

  size_t NumTables() const {
    size_t n = 0;
    for (const auto& l : levels) n += l.size();
    return n;
  }
};

std::string EncodeManifest(const ManifestState& state);
Status DecodeManifest(const std::string& text, ManifestState* state);

Status WriteManifest(const std::string& dir, const ManifestState& state);
// Sets *exists to false (and returns OK) if there is no MANIFEST yet.
Status ReadManifest(const std::string& dir, ManifestState* state, bool* exists);

// ---- file names ----
constexpr char kManifestName[] = "MANIFEST";
constexpr char kLockName[] = "LOCK";

enum class FileType { kLog, kTable, kOther };

std::string LogFileName(uint64_t number);    // "000007.log"
std::string TableFileName(uint64_t number);  // "000005.sst"

// Recognizes "NNNNNN.log" and "NNNNNN.sst".
FileType ParseFileName(const std::string& name, uint64_t* number);

}  // namespace stratakv
