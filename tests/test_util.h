#pragma once

#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

namespace stratakv::test {

// A fresh, empty directory under the system temp folder, removed when the
// object goes out of scope.
class TempDir {
 public:
  TempDir() {
    std::string tmpl = (std::filesystem::temp_directory_path() / "stratakv-test-XXXXXX").string();
    char* p = ::mkdtemp(tmpl.data());
    if (p == nullptr) std::abort();
    path_ = p;
  }
  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  const std::string& path() const { return path_; }
  std::string file(const std::string& name) const { return path_ + "/" + name; }

  // Names of the files in the directory with the given extension, sorted.
  std::vector<std::string> FilesWithExtension(const std::string& ext) const {
    std::vector<std::string> out;
    for (const auto& e : std::filesystem::directory_iterator(path_)) {
      if (e.path().extension() == ext) out.push_back(e.path().filename().string());
    }
    std::sort(out.begin(), out.end());
    return out;
  }

  // Path of the current write-ahead log (there is exactly one).
  std::string LogFile() const {
    auto logs = FilesWithExtension(".log");
    return logs.size() == 1 ? file(logs[0]) : std::string();
  }

 private:
  std::string path_;
};

}  // namespace stratakv::test
