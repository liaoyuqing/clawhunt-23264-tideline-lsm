// Tideline embedded keyed-state engine public API.
// This header is part of the task's protected surface: keep it byte-identical.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace tideline {

// Maximum accepted key length in bytes. Keys must be non-empty.
constexpr size_t kMaxKeyBytes = 1024;
// Maximum accepted single value length in bytes.
constexpr size_t kMaxValueBytes = 16ull * 1024ull * 1024ull;
// Maximum number of operations in one WriteBatch.
constexpr size_t kMaxBatchOps = 100000;

enum class StatusCode {
  kOk = 0,
  kNotFound = 1,
  kIOError = 2,
  kInvalidArgument = 3,
  kCorruption = 4,
  kClosed = 5,
};

class Status {
 public:
  Status() = default;
  Status(StatusCode code, std::string message) : code_(code), message_(std::move(message)) {}
  static Status OK() {
    return Status();
  }
  static Status IOError(std::string message) {
    return Status(StatusCode::kIOError, std::move(message));
  }
  static Status InvalidArgument(std::string message) {
    return Status(StatusCode::kInvalidArgument, std::move(message));
  }
  static Status Corruption(std::string message) {
    return Status(StatusCode::kCorruption, std::move(message));
  }
  bool ok() const {
    return code_ == StatusCode::kOk;
  }
  StatusCode code() const {
    return code_;
  }
  const std::string& message() const {
    return message_;
  }
  std::string ToString() const {
    return ok() ? std::string("OK")
                : (message_.empty() ? std::to_string(static_cast<int>(code_)) : message_);
  }

 private:
  StatusCode code_ = StatusCode::kOk;
  std::string message_;
};

// An ordered group of writes applied atomically: either every operation in the batch is
// visible to readers or none of them is.
class WriteBatch {
 public:
  struct Op {
    std::string key;
    std::string value;
    bool deleted = false;
  };

  void Put(std::string_view key, std::string_view value) {
    ops_.push_back(Op{std::string(key), std::string(value), false});
  }
  void Delete(std::string_view key) {
    ops_.push_back(Op{std::string(key), std::string(), true});
  }
  size_t Count() const {
    return ops_.size();
  }
  bool empty() const {
    return ops_.empty();
  }
  size_t ApproximateBytes() const {
    size_t total = 0;
    for (const Op& op : ops_) {
      total += op.key.size() + op.value.size() + 32;
    }
    return total;
  }
  const std::vector<Op>& ops() const {
    return ops_;
  }

 private:
  std::vector<Op> ops_;
};

// A read-only, stable view of the engine. Keys present when the snapshot was taken keep
// their values even if the live engine later overwrites, deletes, flushes or compacts them.
class Snapshot {
 public:
  virtual ~Snapshot() = default;
  virtual Status Get(std::string_view key, std::string* value, bool* found) const = 0;
  // Returns at most "limit" live entries whose keys start with prefix, in ascending byte order.
  virtual Status ScanPrefix(std::string_view prefix, size_t limit,
                            std::vector<std::pair<std::string, std::string>>* out) const = 0;
};

class Engine {
 public:
  virtual ~Engine() = default;

  // Opens (or creates) the database rooted at dir. Recovers persisted state before returning.
  static Status Open(const std::string& dir, std::unique_ptr<Engine>* out);

  // Applies the batch atomically. When sync is true the call returns only after the batch is
  // durable (fsync complete). When sync is false the batch is applied and survives process
  // termination but may be lost on machine crash.
  virtual Status Write(const WriteBatch& batch, bool sync) = 0;
  virtual Status Put(std::string_view key, std::string_view value, bool sync) = 0;
  virtual Status Delete(std::string_view key, bool sync) = 0;

  // If found is false, *value is untouched. Deleted keys report found=false.
  virtual Status Get(std::string_view key, std::string* value, bool* found) const = 0;

  // Prefix scan in ascending byte order. limit must be greater than zero; limit == 0 returns
  // an empty result. Deleted keys are omitted.
  virtual Status ScanPrefix(std::string_view prefix, size_t limit,
                            std::vector<std::pair<std::string, std::string>>* out) const = 0;

  virtual std::unique_ptr<Snapshot> CreateSnapshot() const = 0;

  // Flushes the active memtable to an immutable on-disk table before returning. Ready for
  // crash/restart testing. Does not by itself promise to run compaction.
  virtual Status Flush() = 0;

  // Requests a compaction pass and returns after the newly compacted table is installed.
  // Reads may run concurrently and must observe a consistent state throughout.
  virtual Status Compact() = 0;

  // Flushes remaining state, stops background activity and releases resources. Idempotent.
  virtual Status Close() = 0;
};

}  // namespace tideline
