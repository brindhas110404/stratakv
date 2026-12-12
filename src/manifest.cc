#include "manifest.h"

#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <filesystem>
#include <sstream>

#include "crc32c.h"
#include "file_util.h"

namespace stratakv {
namespace {

constexpr char kHeader[] = "stratakv-manifest 2";
constexpr char kHeaderV1[] = "stratakv-manifest 1";

bool ParseU64(const std::string& s, uint64_t* out) {
  if (s.empty() || s.size() > 20) return false;
  uint64_t v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
    uint64_t d = static_cast<uint64_t>(c - '0');
    if (v > (UINT64_MAX - d) / 10) return false;
    v = v * 10 + d;
  }
  *out = v;
  return true;
}

std::string NumberedName(uint64_t number, const char* suffix) {
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%06" PRIu64 ".%s", number, suffix);
  return buf;
}

}  // namespace

std::string LogFileName(uint64_t number) { return NumberedName(number, "log"); }
std::string TableFileName(uint64_t number) { return NumberedName(number, "sst"); }

FileType ParseFileName(const std::string& name, uint64_t* number) {
  auto dot = name.rfind('.');
  if (dot == std::string::npos) return FileType::kOther;
  std::string stem = name.substr(0, dot), ext = name.substr(dot + 1);
  if (!ParseU64(stem, number)) return FileType::kOther;
  if (ext == "log") return FileType::kLog;
  if (ext == "sst") return FileType::kTable;
  return FileType::kOther;
}

std::string EncodeManifest(const ManifestState& st) {
  std::string body;
  body += kHeader;
  body += "\nnext_file " + std::to_string(st.next_file_number);
  body += "\nlast_sequence " + std::to_string(st.last_sequence);
  body += "\nlog " + std::to_string(st.log_number);
  for (int level = 0; level < kNumLevels; ++level) {
    if (st.levels[level].empty()) continue;
    body += "\nlevel " + std::to_string(level);
    for (uint64_t t : st.levels[level]) body += " " + std::to_string(t);
  }
  body += "\n";
  char crc[32];
  std::snprintf(crc, sizeof(crc), "crc %08x\n",
                static_cast<unsigned>(crc32c::Value(body.data(), body.size())));
  return body + crc;
}

Status DecodeManifest(const std::string& text, ManifestState* st) {
  // Split off and check the final "crc" line first.
  auto crc_pos = text.rfind("crc ");
  if (crc_pos == std::string::npos || (crc_pos != 0 && text[crc_pos - 1] != '\n')) {
    return Status::Corruption("MANIFEST has no checksum");
  }
  std::string body = text.substr(0, crc_pos);
  // The last line must be exactly what EncodeManifest writes for this body.
  char expected[32];
  std::snprintf(expected, sizeof(expected), "crc %08x\n",
                static_cast<unsigned>(crc32c::Value(body.data(), body.size())));
  if (text.compare(crc_pos, std::string::npos, expected) != 0) {
    return Status::Corruption("MANIFEST checksum mismatch");
  }

  ManifestState out;
  std::istringstream lines(body);
  std::string line;
  if (!std::getline(lines, line) || (line != kHeader && line != kHeaderV1)) {
    return Status::Corruption("MANIFEST has an unknown header");
  }
  const bool v1 = (line == kHeaderV1);
  bool seen_next = false, seen_seq = false, seen_log = false, seen_tables = v1 ? false : true;
  std::vector<bool> seen_level(kNumLevels, false);
  while (std::getline(lines, line)) {
    std::istringstream words(line);
    std::string field, value;
    words >> field;
    if (field == "tables" && v1) {  // Stage 2 format: everything is level 0
      seen_tables = true;
      while (words >> value) {
        uint64_t n;
        if (!ParseU64(value, &n)) return Status::Corruption("MANIFEST: bad table number");
        out.levels[0].push_back(n);
      }
      continue;
    }
    if (field == "level" && !v1) {
      uint64_t level;
      if (!(words >> value) || !ParseU64(value, &level) || level >= kNumLevels ||
          seen_level[level]) {
        return Status::Corruption("MANIFEST: bad level line");
      }
      seen_level[level] = true;
      while (words >> value) {
        uint64_t n;
        if (!ParseU64(value, &n)) return Status::Corruption("MANIFEST: bad table number");
        out.levels[level].push_back(n);
      }
      continue;
    }
    if (!(words >> value)) return Status::Corruption("MANIFEST: missing value for " + field);
    uint64_t n;
    if (!ParseU64(value, &n)) return Status::Corruption("MANIFEST: bad number for " + field);
    if (field == "next_file") { out.next_file_number = n; seen_next = true; }
    else if (field == "last_sequence") { out.last_sequence = n; seen_seq = true; }
    else if (field == "log") { out.log_number = n; seen_log = true; }
    else return Status::Corruption("MANIFEST: unknown field " + field);
  }
  if (!seen_next || !seen_seq || !seen_log || !seen_tables) {
    return Status::Corruption("MANIFEST is missing a field");
  }
  *st = std::move(out);
  return Status::OK();
}

Status WriteManifest(const std::string& dir, const ManifestState& state) {
  return WriteFileAtomically(dir, kManifestName, EncodeManifest(state));
}

Status ReadManifest(const std::string& dir, ManifestState* state, bool* exists) {
  const std::string path = dir + "/" + kManifestName;
  std::error_code ec;
  *exists = std::filesystem::exists(path, ec);
  if (!*exists) return Status::OK();
  std::string text;
  Status s = ReadFileToString(path, &text);
  if (!s.ok()) return s;
  return DecodeManifest(text, state);
}

}  // namespace stratakv
