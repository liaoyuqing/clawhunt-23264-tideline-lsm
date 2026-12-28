// Indexed sorted table format with a sparse block index and streaming merge.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "tideline/tideline.h"

namespace tideline {

struct MemEntry {
  std::string value;
  bool deleted = false;
};

using MemMap = std::map<std::string, MemEntry, std::less<>>;

class Sst;

// Forward-only iterator over the records of one table. It is positioned at the first key
// greater than or equal to the requested start key.
class SstIterator {
 public:
  SstIterator();
  ~SstIterator();
  SstIterator(SstIterator&&) noexcept;
  SstIterator& operator=(SstIterator&&) noexcept;
  SstIterator(const SstIterator&) = delete;
  SstIterator& operator=(const SstIterator&) = delete;

  bool Valid() const {
    return valid_;
  }
  const std::string& key() const {
    return key_;
  }
  const MemEntry& entry() const {
    return entry_;
  }
  // Advances to the next record. Returns false when the table is exhausted.
  bool Next();

 private:
  friend class Sst;
  class Reader;

  std::shared_ptr<const Sst> sst_;
  std::unique_ptr<Reader> reader_;
  std::string key_;
  MemEntry entry_;
  bool valid_ = false;
};

// An Sst keeps its file descriptor open for its whole lifetime, so readers that still hold a
// shared_ptr (for example snapshots) keep working even after the file is unlinked.
class Sst : public std::enable_shared_from_this<Sst> {
 public:
  struct IndexEntry {
    std::string first_key;
    uint64_t offset = 0;
  };

  // Writes sorted, unique entries as a new table.
  static Status WriteFile(const std::string& final_path, const std::string& temp_path,
                          const MemMap& entries);
  // Merges sorted tables (oldest first) into one sorted table, keeping the newest value for
  // duplicated keys and dropping tombstones.
  static Status MergeFiles(const std::string& final_path, const std::string& temp_path,
                           const std::vector<std::shared_ptr<Sst>>& sources);
  static std::shared_ptr<Sst> Open(const std::string& path);
  ~Sst();
  Sst(const Sst&) = delete;
  Sst& operator=(const Sst&) = delete;

  Status Get(std::string_view key, MemEntry* out, bool* found) const;
  // Creates an iterator positioned at the first record with key >= start.
  Status MakeIterator(std::string_view start, SstIterator* out) const;

  const std::string& path() const {
    return path_;
  }
  int fd() const {
    return fd_;
  }

 private:
  Sst(std::string path, int fd) : path_(std::move(path)), fd_(fd) {}
  Status EnsureIndex() const;

  std::string path_;
  int fd_ = -1;
  mutable std::mutex load_mu_;
  mutable bool loaded_ = false;
  mutable Status load_status_;
  mutable uint64_t records_end_ = 0;
  mutable std::vector<IndexEntry> index_;
};

}  // namespace tideline
