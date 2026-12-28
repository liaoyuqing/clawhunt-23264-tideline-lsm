// Tideline engine: group-commit WAL, background memtable flushing, non-blocking indexed
// scans and merge-based compaction. A short mutex protects only metadata and the active
// memtable; WAL fsyncs, table writes and merges happen outside it.
#include "tideline/tideline.h"

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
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

bool IsSstName(std::string_view name) {
  if (name.size() <= 8 || name.substr(0, 4) != kSstPrefix ||
      name.substr(name.size() - 4) != kSstSuffix) {
    return false;
  }
  for (size_t i = 4; i + 4 < name.size(); ++i) {
    if (name[i] < '0' || name[i] > '9')
      return false;
  }
  return true;
}

uint64_t ParseSstId(std::string_view name) {
  return static_cast<uint64_t>(std::strtoull(std::string(name.substr(4)).c_str(), nullptr, 10));
}

std::string SstPath(const std::string& dir, uint64_t id) {
  char buffer[64];
  std::snprintf(buffer, sizeof(buffer), "sst-%010llu.sst", static_cast<unsigned long long>(id));
  return dir + "/" + buffer;
}

bool HasPrefix(std::string_view key, std::string_view prefix) {
  return key.size() >= prefix.size() && key.compare(0, prefix.size(), prefix) == 0;
}

Status ClosedStatus() {
  return Status(StatusCode::kClosed, "engine is closed");
}

// K-way merge of an in-memory view (newest) and SST iterators (newest first).
Status ScanMerged(const MemMap& mem_view, const std::vector<std::shared_ptr<Sst>>& ssts,
                  std::string_view prefix, size_t limit,
                  std::vector<std::pair<std::string, std::string>>* out) {
  out->clear();
  std::vector<SstIterator> iters;
  iters.reserve(ssts.size());
  for (auto sst = ssts.rbegin(); sst != ssts.rend(); ++sst) {
    SstIterator it;
    Status status = (*sst)->MakeIterator(prefix, &it);
    if (!status.ok())
      return status;
    if (it.Valid())
      iters.push_back(std::move(it));
  }
  auto mem_it = mem_view.lower_bound(prefix);
  const auto mem_end = mem_view.end();
  while (out->size() < limit) {
    const std::string* min_key = nullptr;
    if (mem_it != mem_end && HasPrefix(mem_it->first, prefix))
      min_key = &mem_it->first;
    for (const SstIterator& it : iters) {
      if (it.Valid() && (min_key == nullptr || it.key() < *min_key))
        min_key = &it.key();
    }
    if (min_key == nullptr)
      break;
    if (!HasPrefix(*min_key, prefix))
      break;
    std::string key = *min_key;
    bool have = false;
    MemEntry winner;
    if (mem_it != mem_end && mem_it->first == key) {
      winner = mem_it->second;
      have = true;
      ++mem_it;
    }
    for (SstIterator& it : iters) {
      if (it.Valid() && it.key() == key) {
        if (!have) {
          winner = it.entry();
          have = true;
        }
        it.Next();
      }
    }
    if (have && !winner.deleted) {
      out->emplace_back(std::move(key), std::move(winner.value));
    }
  }
  return Status::OK();
}

class EngineSnapshot : public Snapshot {
 public:
  EngineSnapshot(std::shared_ptr<const MemMap> mem, std::vector<std::shared_ptr<Sst>> ssts)
      : mem_(std::move(mem)), ssts_(std::move(ssts)) {}

  Status Get(std::string_view key, std::string* value, bool* found) const override {
    if (key.empty() || key.size() > kMaxKeyBytes || found == nullptr) {
      return Status::InvalidArgument("invalid key or output pointer");
    }
    *found = false;
    auto it = mem_->find(key);
    if (it != mem_->end()) {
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
      Status status = (*sst)->Get(key, &entry, &hit);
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
    out->clear();
    if (limit == 0)
      return Status::OK();
    return ScanMerged(*mem_, ssts_, prefix, limit, out);
  }

 private:
  std::shared_ptr<const MemMap> mem_;
  std::vector<std::shared_ptr<Sst>> ssts_;
};

class TidelineEngine : public Engine {
 public:
  explicit TidelineEngine(std::string dir) : dir_(std::move(dir)) {}
  ~TidelineEngine() override {
    Close();
  }

  Status Init() {
    struct stat st {};
    if (::stat(dir_.c_str(), &st) != 0) {
      std::error_code ec;
      std::filesystem::create_directories(dir_, ec);
      if (ec || ::stat(dir_.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        return Status::IOError("cannot create or open database directory " + dir_);
      }
    } else if (!S_ISDIR(st.st_mode)) {
      return Status::IOError("database path is not a directory " + dir_);
    }
    DIR* dir = ::opendir(dir_.c_str());
    if (dir == nullptr)
      return ErrnoStatus("opendir " + dir_, errno);
    std::vector<uint64_t> ids;
    bool wal_exists = false;
    while (struct dirent* entry = ::readdir(dir)) {
      const std::string_view name(entry->d_name);
      if (IsSstName(name)) {
        ids.push_back(ParseSstId(name));
      } else if (name == kWalFileName) {
        wal_exists = true;
      }
    }
    ::closedir(dir);
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    for (uint64_t id : ids) {
      auto sst = Sst::Open(SstPath(dir_, id));
      if (!sst)
        return Status::Corruption("unreadable table in " + dir_);
      ssts_.push_back(std::move(sst));
      next_file_id_ = std::max(next_file_id_, id + 1);
    }
    mem_ = std::make_shared<MemMap>();
    next_seq_ = 1;
    if (wal_exists) {
      const std::string wal_path = dir_ + "/" + kWalFileName;
      struct stat wst {};
      const bool non_empty = ::stat(wal_path.c_str(), &wst) == 0 && wst.st_size > 0;
      if (non_empty) {
        Status status = Wal::Replay(
            wal_path,
            [this](uint64_t, const WriteBatch& batch) {
              for (const WriteBatch::Op& op : batch.ops()) {
                InsertMemLocked(op.key, MemEntry{op.value, op.deleted});
              }
            },
            &next_seq_);
        if (!status.ok())
          return status;
      }
    }
    wal_ = std::make_unique<Wal>();
    return wal_->Open(dir_);
  }

  Status Write(const WriteBatch& batch, bool sync) override {
    Status valid = ValidateBatch(batch);
    if (!valid.ok())
      return valid;
    std::string record;
    if (!batch.empty())
      record = Wal::EncodeRecord(batch);
    std::unique_lock<std::mutex> lock(mu_);
    if (closed_)
      return ClosedStatus();
    if (batch.empty())
      return Status::OK();
    const uint64_t seq = next_seq_;
    next_seq_ += batch.Count();
    Wal::SetSequence(&record, seq);
    uint64_t ticket = 0;
    Status status = wal_->Append(std::move(record), sync, &ticket);
    if (!status.ok())
      return status;
    for (const WriteBatch::Op& op : batch.ops()) {
      InsertMemLocked(op.key, MemEntry{op.value, op.deleted});
    }
    if (mem_bytes_ >= kMemtableLimitBytes)
      RotateMemtableLocked();
    lock.unlock();
    return wal_->Wait(ticket, sync);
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
    std::vector<std::shared_ptr<Sst>> ssts;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (closed_)
        return ClosedStatus();
      *found = false;
      auto it = mem_->find(key);
      if (it != mem_->end()) {
        if (it->second.deleted)
          return Status::OK();
        if (value != nullptr)
          *value = it->second.value;
        *found = true;
        return Status::OK();
      }
      for (auto rit = imm_.rbegin(); rit != imm_.rend(); ++rit) {
        auto jt = rit->map->find(key);
        if (jt != rit->map->end()) {
          if (jt->second.deleted)
            return Status::OK();
          if (value != nullptr)
            *value = jt->second.value;
          *found = true;
          return Status::OK();
        }
      }
      ssts = ssts_;
    }
    for (auto sst = ssts.rbegin(); sst != ssts.rend(); ++sst) {
      MemEntry entry;
      bool hit = false;
      Status status = (*sst)->Get(key, &entry, &hit);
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
    MemMap view;
    std::vector<std::shared_ptr<Sst>> ssts;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (closed_)
        return ClosedStatus();
      out->clear();
      if (limit == 0)
        return Status::OK();
      auto add_range = [&view, prefix](const MemMap& map) {
        auto it = map.lower_bound(prefix);
        while (it != map.end() && HasPrefix(it->first, prefix)) {
          view.insert_or_assign(it->first, it->second);
          ++it;
        }
      };
      for (const Imm& imm : imm_)
        add_range(*imm.map);
      add_range(*mem_);
      ssts = ssts_;
    }
    return ScanMerged(view, ssts, prefix, limit, out);
  }

  std::unique_ptr<Snapshot> CreateSnapshot() const override {
    std::lock_guard<std::mutex> lock(mu_);
    if (closed_)
      return nullptr;
    auto view = std::make_shared<MemMap>();
    for (const Imm& imm : imm_) {
      for (const auto& [key, entry] : *imm.map)
        view->insert_or_assign(key, entry);
    }
    for (const auto& [key, entry] : *mem_)
      view->insert_or_assign(key, entry);
    return std::make_unique<EngineSnapshot>(std::move(view), ssts_);
  }

  Status Flush() override {
    std::unique_lock<std::mutex> lock(mu_);
    if (closed_)
      return ClosedStatus();
    uint64_t target = imm_.empty() ? 0 : imm_.back().id;
    if (mem_ && !mem_->empty()) {
      target = ++imm_id_;
      imm_.push_back(Imm{mem_, target, next_file_id_++});
      mem_ = std::make_shared<MemMap>();
      mem_bytes_ = 0;
      StartFlushThreadLocked();
      flush_cv_.notify_all();
    }
    flush_cv_.wait(lock, [this, target] { return imm_.empty() || imm_.front().id > target; });
    if (!flush_error_.ok())
      return flush_error_;
    if (imm_.empty() && mem_->empty()) {
      Status status = wal_->Reset();
      if (!status.ok())
        return status;
    }
    return Status::OK();
  }

  Status Compact() override {
    std::lock_guard<std::mutex> compact_lock(compact_mu_);
    std::vector<std::shared_ptr<Sst>> sources;
    uint64_t file_id = 0;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (closed_)
        return ClosedStatus();
      if (ssts_.size() < 2)
        return Status::OK();
      sources = ssts_;
      file_id = next_file_id_++;
    }
    const std::string final_path = SstPath(dir_, file_id);
    Status status = Sst::MergeFiles(final_path, final_path + ".tmp", sources);
    if (!status.ok())
      return status;
    auto merged = Sst::Open(final_path);
    if (!merged)
      return Status::Corruption("cannot reopen compacted table");
    bool installed = false;
    {
      std::lock_guard<std::mutex> lock(mu_);
      const bool is_prefix =
          ssts_.size() >= sources.size() &&
          std::equal(sources.begin(), sources.end(), ssts_.begin(),
                     [](const std::shared_ptr<Sst>& a, const std::shared_ptr<Sst>& b) {
                       return a.get() == b.get();
                     });
      if (is_prefix) {
        std::vector<std::shared_ptr<Sst>> updated;
        updated.reserve(1 + ssts_.size() - sources.size());
        updated.push_back(std::move(merged));
        for (size_t i = sources.size(); i < ssts_.size(); ++i)
          updated.push_back(ssts_[i]);
        ssts_ = std::move(updated);
        installed = true;
      }
    }
    if (!installed) {
      ::unlink(final_path.c_str());
      return Status::OK();
    }
    for (const auto& old : sources)
      ::unlink(old->path().c_str());
    return Status::OK();
  }

  Status Close() override {
    std::lock_guard<std::mutex> compact_lock(compact_mu_);
    std::unique_lock<std::mutex> lock(mu_);
    if (closed_)
      return Status::OK();
    closed_ = true;
    return CloseLocked(&lock);
  }

 private:
  struct Imm {
    std::shared_ptr<MemMap> map;
    uint64_t id = 0;
    uint64_t file_id = 0;
  };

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

  void InsertMemLocked(const std::string& key, MemEntry entry) {
    auto it = mem_->find(key);
    if (it != mem_->end()) {
      mem_bytes_ -= it->second.value.size();
      it->second = std::move(entry);
      mem_bytes_ += it->second.value.size();
    } else {
      mem_bytes_ += key.size() + entry.value.size() + 16;
      mem_->emplace(key, std::move(entry));
    }
  }

  void StartFlushThreadLocked() {
    if (flush_thread_started_)
      return;
    flush_thread_started_ = true;
    flush_stop_ = false;
    flush_thread_ = std::thread([this] { FlushLoop(); });
  }

  void RotateMemtableLocked() {
    if (!mem_ || mem_->empty())
      return;
    imm_.push_back(Imm{mem_, ++imm_id_, next_file_id_++});
    mem_ = std::make_shared<MemMap>();
    mem_bytes_ = 0;
    StartFlushThreadLocked();
    flush_cv_.notify_all();
  }

  void FlushLoop() {
    std::unique_lock<std::mutex> lock(mu_);
    while (true) {
      flush_cv_.wait(lock, [this] { return !imm_.empty() || flush_stop_; });
      if (imm_.empty()) {
        if (flush_stop_)
          break;
        continue;
      }
      Imm job = imm_.front();
      lock.unlock();
      const std::string final_path = SstPath(dir_, job.file_id);
      Status status = Sst::WriteFile(final_path, final_path + ".tmp", *job.map);
      std::shared_ptr<Sst> sst;
      if (status.ok()) {
        sst = Sst::Open(final_path);
        if (!sst)
          status = Status::Corruption("cannot reopen freshly written table");
      }
      lock.lock();
      if (status.ok()) {
        ssts_.push_back(std::move(sst));
      } else if (flush_error_.ok()) {
        flush_error_ = status;
      }
      auto it = std::find_if(imm_.begin(), imm_.end(),
                             [&job](const Imm& candidate) { return candidate.id == job.id; });
      if (it != imm_.end())
        imm_.erase(it);
      flush_cv_.notify_all();
      if (flush_stop_ && imm_.empty())
        break;
    }
  }

  Status CloseLocked(std::unique_lock<std::mutex>* lock) {
    if (mem_ && !mem_->empty()) {
      imm_.push_back(Imm{mem_, ++imm_id_, next_file_id_++});
      mem_ = std::make_shared<MemMap>();
      mem_bytes_ = 0;
      StartFlushThreadLocked();
      flush_cv_.notify_all();
    }
    if (flush_thread_started_) {
      flush_cv_.wait(*lock, [this] { return imm_.empty(); });
      flush_stop_ = true;
      flush_cv_.notify_all();
      lock->unlock();
      if (flush_thread_.joinable())
        flush_thread_.join();
      lock->lock();
    }
    Status status = flush_error_;
    if (status.ok() && imm_.empty() && mem_->empty()) {
      Status reset = wal_->Reset();
      if (!reset.ok())
        status = reset;
    }
    wal_->Close();
    return status;
  }

  std::string dir_;
  mutable std::mutex mu_;
  std::mutex compact_mu_;
  std::condition_variable flush_cv_;
  std::shared_ptr<MemMap> mem_;
  size_t mem_bytes_ = 0;
  std::deque<Imm> imm_;
  std::vector<std::shared_ptr<Sst>> ssts_;
  std::unique_ptr<Wal> wal_;
  uint64_t next_file_id_ = 1;
  uint64_t next_seq_ = 1;
  uint64_t imm_id_ = 0;
  bool closed_ = false;
  bool flush_thread_started_ = false;
  bool flush_stop_ = false;
  std::thread flush_thread_;
  Status flush_error_;
};

}  // namespace

Status Engine::Open(const std::string& dir, std::unique_ptr<Engine>* out) {
  if (out == nullptr)
    return Status::InvalidArgument("out is null");
  auto engine = std::make_unique<TidelineEngine>(dir);
  Status status = engine->Init();
  if (!status.ok()) {
    out->reset();
    return status;
  }
  *out = std::move(engine);
  return Status::OK();
}

}  // namespace tideline
