// Baseline write-ahead log. One append-only file, one record per WriteBatch.
#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "tideline/tideline.h"

namespace tideline {

class Wal {
 public:
  Wal() = default;
  ~Wal();
  Wal(const Wal&) = delete;
  Wal& operator=(const Wal&) = delete;

  Status Open(const std::string& dir);
  Status AppendBatch(const WriteBatch& batch, uint64_t seq, bool sync);
  Status Truncate();
  void Close();

  // Replays complete, checksum-valid batch records from path. Stops cleanly at the first torn
  // or corrupt tail record. max_seq receives the highest sequence number observed.
  static Status Replay(const std::string& path,
                       const std::function<void(uint64_t, const WriteBatch&)>& apply,
                       uint64_t* max_seq);

 private:
  int fd_ = -1;
  std::string path_;
};

}  // namespace tideline
