// Segmented write-ahead log. One file per memtable generation, one checksummed
// record per batch.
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

  static std::string SegmentPath(const std::string& dir, uint64_t seg_id);

  Status Open(const std::string& dir);
  // Appends one batch record to the segment, opening a new file when seg_id
  // changes. Never fsyncs; call Sync() once per group.
  Status AppendBatch(const WriteBatch& batch, uint64_t seq, uint64_t seg_id);
  Status Sync();
  void Close();

  static Status ReplayAll(
      const std::string& dir,
      const std::function<void(uint64_t seq, uint64_t seg_id, const WriteBatch&)>& apply,
      uint64_t* max_seq);

 private:
  std::string dir_;
  int fd_ = -1;
  uint64_t seg_id_ = 0;
};

}  // namespace tideline
