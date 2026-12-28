// Baseline sorted table format: plain sequence of records, no index and no filters.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "tideline/tideline.h"

namespace tideline {

struct MemEntry {
  std::string value;
  bool deleted = false;
};

using MemMap = std::map<std::string, MemEntry>;

// An Sst keeps its file descriptor open for its whole lifetime, so readers that still hold a
// shared_ptr (for example snapshots) keep working even after the file is unlinked.
class Sst {
 public:
  static Status WriteFile(const std::string& final_path, const std::string& temp_path,
                          const MemMap& entries);
  static std::shared_ptr<Sst> Open(const std::string& path);
  ~Sst();
  Sst(const Sst&) = delete;
  Sst& operator=(const Sst&) = delete;

  Status Get(const std::string& key, MemEntry* out, bool* found) const;
  Status ForEach(const std::function<bool(const std::string&, const MemEntry&)>& fn) const;
  // Writes one table holding the record sections of sources in the given order. Used by the
  // baseline compaction, which simply concatenates tables instead of merging them.
  static Status ConcatFiles(const std::string& final_path, const std::string& temp_path,
                            const std::vector<std::shared_ptr<Sst>>& sources);
  const std::string& path() const {
    return path_;
  }
  int fd() const {
    return fd_;
  }

 private:
  Sst(std::string path, int fd) : path_(std::move(path)), fd_(fd) {}
  std::string path_;
  int fd_ = -1;
};

}  // namespace tideline
