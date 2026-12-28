// Reference sorted table: data blocks, sparse key index, bloom filter and a
// footer directory.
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
  uint64_t seq = 0;
  bool deleted = false;
};

using MemMap = std::map<std::string, MemEntry>;

class Sst {
 public:
  struct IndexEntry {
    std::string first_key;
    uint64_t offset = 0;
  };

  static Status WriteFile(const std::string& final_path, const std::string& temp_path,
                          const MemMap& entries);
  static std::shared_ptr<Sst> Open(const std::string& path);
  ~Sst();
  Sst(const Sst&) = delete;
  Sst& operator=(const Sst&) = delete;

  Status Get(const std::string& key, MemEntry* out, bool* found) const;
  Status ForEach(const std::function<bool(const std::string&, const MemEntry&)>& fn) const;

  // Collects up to max_entries records in [prefix, ...) (tombstones included).
  // *truncated is set when exactly max_entries were returned, meaning more
  // matching entries may exist.
  Status ScanPrefix(const std::string& prefix, size_t max_entries,
                    std::vector<std::pair<std::string, MemEntry>>* out, bool* truncated) const;

  const std::string& path() const {
    return path_;
  }

 private:
  Sst(std::string path, int fd, uint64_t data_end, std::vector<IndexEntry> index,
      std::vector<uint8_t> bloom, uint32_t bloom_bits, uint32_t bloom_hashes)
      : path_(std::move(path)),
        fd_(fd),
        data_end_(data_end),
        index_(std::move(index)),
        bloom_(std::move(bloom)),
        bloom_bits_(bloom_bits),
        bloom_hashes_(bloom_hashes) {}

  bool BloomMayContain(const std::string& key) const;
  size_t FindBlock(const std::string& key) const;
  std::string path_;
  int fd_ = -1;
  uint64_t data_end_ = 0;
  std::vector<IndexEntry> index_;
  std::vector<uint8_t> bloom_;
  uint32_t bloom_bits_ = 0;
  uint32_t bloom_hashes_ = 0;
};

}  // namespace tideline
