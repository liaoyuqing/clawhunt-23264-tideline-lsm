// Write-ahead log with group commit: records are queued in memory and written together so
// concurrent synchronous writers share fsync calls.
#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>

#include "tideline/tideline.h"

namespace tideline {

class Wal {
 public:
  Wal() = default;
  ~Wal();
  Wal(const Wal&) = delete;
  Wal& operator=(const Wal&) = delete;

  // Remembers the directory; the log file is opened lazily on the first append.
  Status Open(const std::string& dir);
  // Queues one framed record. The file descriptor is opened here when needed.
  Status Append(std::string record, bool sync, uint64_t* ticket);
  // Blocks until the record with "ticket" reached the OS, and the device when sync is true.
  Status Wait(uint64_t ticket, bool sync);
  // Discards every queued record. Only valid when all of them are already durable elsewhere.
  Status Reset();
  void Close();

  // Builds a framed record for the batch with a zero sequence field.
  static std::string EncodeRecord(const WriteBatch& batch);
  // Patches the sequence number into a record built by EncodeRecord.
  static void SetSequence(std::string* record, uint64_t seq);

  // Replays complete, checksum-valid batch records from path. Stops cleanly at the first torn
  // or corrupt tail record. max_seq receives the highest sequence number observed.
  static Status Replay(const std::string& path,
                       const std::function<void(uint64_t, const WriteBatch&)>& apply,
                       uint64_t* max_seq);

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<std::string> pending_;
  uint64_t last_ticket_ = 0;
  uint64_t written_ticket_ = 0;
  uint64_t durable_ticket_ = 0;
  uint64_t max_sync_ticket_ = 0;
  bool io_busy_ = false;
  bool has_error_ = false;
  Status error_;
  int fd_ = -1;
  std::string path_;
};

}  // namespace tideline
