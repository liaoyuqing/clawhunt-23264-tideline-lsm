// Baseline Tideline engine: one global mutex covers WAL fsync, memtable updates, reads,
// synchronous flushes and whole-set compactions. Correct but deliberately slow.
#include "tideline/tideline.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "fs_util.h"
#include "sst.h"
#include "wal.h"

namespace tideline {
namespace {

constexpr size_t kMemtableLimitBytes = 64ull * 1024ull * 1024ull;
constexpr const char* kWalFileName = "wal.log";
constexpr const char* kSstPrefix = "sst-";
constexpr const char* kSstSuffix = ".sst";

bool IsSstName(const std::string& name) {
  if (name.size() <= 4 || name.rfind(kSstPrefix, 0) != 0)
    return false;
  return name.compare(name.size() - 4, 4, kSstSuffix) == 0;
}

uint64_t ParseSstId(const std::string& name) {
  return static_cast<uint64_t>(std::strtoull(name.c_str() + 4, nullptr, 10));
}

std::string SstPath(const std::string& dir, uint64_t id) {
  char buffer[64];
  std::snprintf(buffer, sizeof(buffer), "sst-%010llu.sst", static_cast<unsigned long long>(id));
  return dir + "/" + buffer;
}

class BaselineSnapshot : public Snapshot {
 public:
  BaselineSnapshot(MemMap mem, std::vector<std::shared_ptr<Sst>> ssts)
      : mem_(std::move(mem)), ssts_(std::move(ssts)) {}

  Status Get(std::string_view key, std::string* value, bool* found) const override {
    *found = false;
    auto it = mem_.find(std::string(key));
    if (it != mem_.end()) {
      if (it->second.deleted)
        return Status::OK();
      *value = it->second.value;
      *found = true;
      return Status::OK();
    }
    for (auto sst = ssts_.rbegin(); sst != ssts_.rend(); ++sst) {
      MemEntry entry;
      bool hit = false;
      Status status = (*sst)->Get(std::string(key), &entry, &hit);
      if (!status.ok())
        return status;
      if (hit) {
        if (entry.deleted)
          return Status::OK();
        *value = entry.value;
        *found = true;
        return Status::OK();
      }
    }
    return Status::OK();
  }

  Status ScanPrefix(std::string_view prefix, size_t limit,
                    std::vector<std::pair<std::string, std::string>>* out) const override {
    out->clear();
    if (limit == 0)
      return Status::OK();
    MemMap merged;
    const std::string prefix_string(prefix);
    for (const auto& sst : ssts_) {
      Status status =
          sst->ForEach([&merged, &prefix_string](const std::string& key, const MemEntry& entry) {
            if (key.size() >= prefix_string.size() &&
                key.compare(0, prefix_string.size(), prefix_string) == 0) {
              merged[key] = entry;
            }
            return true;
          });
      if (!status.ok())
        return status;
    }
    auto mem_it = mem_.lower_bound(prefix_string);
    while (mem_it != mem_.end() && mem_it->first.size() >= prefix_string.size() &&
           mem_it->first.compare(0, prefix_string.size(), prefix_string) == 0) {
      merged[mem_it->first] = mem_it->second;
      ++mem_it;
    }
    auto it = merged.lower_bound(prefix_string);
    for (; it != merged.end() && out->size() < limit; ++it) {
      if (it->first.size() < prefix.size() ||
          it->first.compare(0, prefix.size(), prefix.data(), prefix.size()) != 0) {
        break;
      }
      if (!it->second.deleted)
        out->emplace_back(it->first, it->second.value);
    }
    return Status::OK();
  }

 private:
  MemMap mem_;
  std::vector<std::shared_ptr<Sst>> ssts_;
};

class BaselineEngine : public Engine {
 public:
  explicit BaselineEngine(std::string dir) : dir_(std::move(dir)) {}
  ~BaselineEngine() override {
    if (wal_)
      wal_->Close();
  }

  Status Init() {
    std::error_code ec;
    std::filesystem::create_directories(dir_, ec);
    if (ec || !std::filesystem::is_directory(dir_)) {
      return Status::IOError("cannot create or open database directory " + dir_);
    }
    std::vector<std::string> names;
    for (auto it = std::filesystem::directory_iterator(dir_, ec);
         !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
      if (it->is_regular_file(ec))
        names.push_back(it->path().filename().string());
    }
    if (ec)
      return Status::IOError("cannot list database directory " + dir_);
    std::sort(names.begin(), names.end());
    for (const std::string& name : names) {
      if (!IsSstName(name))
        continue;
      auto sst = Sst::Open(dir_ + "/" + name);
      if (!sst)
        return Status::Corruption("unreadable table " + name);
      ssts_.push_back(sst);
      next_file_id_ = std::max(next_file_id_, ParseSstId(name) + 1);
    }
    Status status = Wal::Replay(
        dir_ + "/" + kWalFileName,
        [this](uint64_t, const WriteBatch& batch) {
          for (const WriteBatch::Op& op : batch.ops()) {
            InsertMem(op.key, MemEntry{op.value, op.deleted});
          }
        },
        &next_seq_);
    if (!status.ok())
      return status;
    wal_ = std::make_unique<Wal>();
    return wal_->Open(dir_);
  }

  Status Write(const WriteBatch& batch, bool sync) override {
    if (!ValidateBatch(batch).ok())
      return ValidateBatch(batch);
    std::lock_guard<std::mutex> lock(mu_);
    if (closed_)
      return Status(StatusCode::kClosed, "engine is closed");
    if (batch.empty())
      return Status::OK();
    const uint64_t seq = next_seq_;
    next_seq_ += batch.Count();
    Status status = wal_->AppendBatch(batch, seq, sync);
    if (!status.ok())
      return status;
    for (const WriteBatch::Op& op : batch.ops())
      InsertMem(op.key, MemEntry{op.value, op.deleted});
    if (mem_bytes_ >= kMemtableLimitBytes)
      status = FlushLocked();
    return status;
  }

  Status Put(std::string_view key, std::string_view value, bool sync) override {
    WriteBatch batch;
    batch.Put(key, value);
    return Write(batch, sync);
  }

  Status Delete(std::string_view key, bool sync) override {
    WriteBatch batch;
    batch.Delete(key);
    return Write(batch, sync);
  }

  Status Get(std::string_view key, std::string* value, bool* found) const override {
    if (key.empty() || key.size() > kMaxKeyBytes || found == nullptr) {
      return Status::InvalidArgument("invalid key or output pointer");
    }
    std::lock_guard<std::mutex> lock(mu_);
    if (closed_)
      return Status(StatusCode::kClosed, "engine is closed");
    *found = false;
    const std::string owned_key(key);
    auto it = mem_.find(owned_key);
    if (it != mem_.end()) {
      if (it->second.deleted)
        return Status::OK();
      if (value != nullptr)
        *value = it->second.value;
      *found = true;
      return Status::OK();
    }
    for (auto sst = ssts_.rbegin(); sst != ssts_.rend(); ++sst) {
      MemEntry entry;
      bool hit = false;
      Status status = (*sst)->Get(owned_key, &entry, &hit);
      if (!status.ok())
        return status;
      if (hit) {
        if (entry.deleted)
          return Status::OK();
        if (value != nullptr)
          *value = entry.value;
        *found = true;
        return Status::OK();
      }
    }
    return Status::OK();
  }

  Status ScanPrefix(std::string_view prefix, size_t limit,
                    std::vector<std::pair<std::string, std::string>>* out) const override {
    if (out == nullptr)
      return Status::InvalidArgument("out is null");
    if (prefix.size() > kMaxKeyBytes)
      return Status::InvalidArgument("prefix too long");
    std::lock_guard<std::mutex> lock(mu_);
    if (closed_)
      return Status(StatusCode::kClosed, "engine is closed");
    out->clear();
    if (limit == 0)
      return Status::OK();
    MemMap merged;
    const std::string prefix_string(prefix);
    for (const auto& sst : ssts_) {
      Status status =
          sst->ForEach([&merged, &prefix_string](const std::string& key, const MemEntry& entry) {
            if (key.size() >= prefix_string.size() &&
                key.compare(0, prefix_string.size(), prefix_string) == 0) {
              merged[key] = entry;
            }
            return true;
          });
      if (!status.ok())
        return status;
    }
    auto mem_it = mem_.lower_bound(prefix_string);
    while (mem_it != mem_.end() && mem_it->first.size() >= prefix_string.size() &&
           mem_it->first.compare(0, prefix_string.size(), prefix_string) == 0) {
      merged[mem_it->first] = mem_it->second;
      ++mem_it;
    }
    auto it = merged.lower_bound(prefix_string);
    for (; it != merged.end() && out->size() < limit; ++it) {
      if (it->first.size() < prefix.size() ||
          it->first.compare(0, prefix.size(), prefix.data(), prefix.size()) != 0) {
        break;
      }
      if (!it->second.deleted)
        out->emplace_back(it->first, it->second.value);
    }
    return Status::OK();
  }

  std::unique_ptr<Snapshot> CreateSnapshot() const override {
    std::lock_guard<std::mutex> lock(mu_);
    if (closed_)
      return nullptr;
    return std::make_unique<BaselineSnapshot>(mem_, ssts_);
  }

  Status Flush() override {
    std::lock_guard<std::mutex> lock(mu_);
    if (closed_)
      return Status(StatusCode::kClosed, "engine is closed");
    return FlushLocked();
  }

  Status Compact() override {
    std::lock_guard<std::mutex> lock(mu_);
    if (closed_)
      return Status(StatusCode::kClosed, "engine is closed");
    return CompactLocked();
  }

  Status Close() override {
    std::lock_guard<std::mutex> lock(mu_);
    if (closed_)
      return Status::OK();
    // A clean shutdown leaves the memtable in the WAL; recovery rebuilds it on the next Open.
    if (wal_)
      wal_->Close();
    closed_ = true;
    return Status::OK();
  }

 private:
  static Status ValidateBatch(const WriteBatch& batch) {
    if (batch.Count() > kMaxBatchOps)
      return Status::InvalidArgument("batch too large");
    for (const WriteBatch::Op& op : batch.ops()) {
      if (op.key.empty() || op.key.size() > kMaxKeyBytes) {
        return Status::InvalidArgument("invalid key length");
      }
      if (op.value.size() > kMaxValueBytes)
        return Status::InvalidArgument("value too large");
    }
    return Status::OK();
  }

  void InsertMem(const std::string& key, MemEntry entry) {
    auto it = mem_.find(key);
    if (it != mem_.end()) {
      mem_bytes_ -= it->second.value.size();
      it->second = std::move(entry);
      mem_bytes_ += it->second.value.size();
    } else {
      mem_bytes_ += key.size() + entry.value.size() + 16;
      mem_.emplace(key, std::move(entry));
    }
  }

  Status FlushLocked() {
    if (mem_.empty())
      return Status::OK();
    const uint64_t id = next_file_id_++;
    const std::string final_path = SstPath(dir_, id);
    Status status = Sst::WriteFile(final_path, final_path + ".tmp", mem_);
    if (!status.ok())
      return status;
    auto sst = Sst::Open(final_path);
    if (!sst)
      return Status::Corruption("cannot reopen freshly written table");
    ssts_.push_back(std::move(sst));
    mem_.clear();
    mem_bytes_ = 0;
    if (ssts_.size() >= 2) {
      Status compacted = CompactLocked();
      if (!compacted.ok())
        return compacted;
    }
    // The flushed records are durable in the new table, so the single WAL file can be reused.
    return wal_->Truncate();
  }

  Status CompactLocked() {
    if (ssts_.size() < 2)
      return Status::OK();
    const uint64_t id = next_file_id_++;
    const std::string final_path = SstPath(dir_, id);
    Status status = Sst::ConcatFiles(final_path, final_path + ".tmp", ssts_);
    if (!status.ok())
      return status;
    auto sst = Sst::Open(final_path);
    if (!sst)
      return Status::Corruption("cannot reopen compacted table");
    // Tables being replaced are unlinked immediately. Readers that still hold the old Sst
    // shared_ptr (snapshots, or an in-flight reader) keep reading through the open descriptor.
    for (const auto& old : ssts_)
      ::unlink(old->path().c_str());
    ssts_.clear();
    ssts_.push_back(std::move(sst));
    return Status::OK();
  }

  std::string dir_;
  mutable std::mutex mu_;
  MemMap mem_;
  size_t mem_bytes_ = 0;
  std::vector<std::shared_ptr<Sst>> ssts_;
  std::unique_ptr<Wal> wal_;
  uint64_t next_file_id_ = 1;
  uint64_t next_seq_ = 1;
  bool closed_ = false;
};

}  // namespace

Status Engine::Open(const std::string& dir, std::unique_ptr<Engine>* out) {
  if (out == nullptr)
    return Status::InvalidArgument("out is null");
  auto engine = std::make_unique<BaselineEngine>(dir);
  Status status = engine->Init();
  if (!status.ok()) {
    out->reset();
    return status;
  }
  *out = std::move(engine);
  return Status::OK();
}

}  // namespace tideline
