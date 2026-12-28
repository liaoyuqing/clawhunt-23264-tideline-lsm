// Reference Tideline engine. Key ideas:
//  * one checksummed WAL segment per memtable generation, written by a single
//  group-commit
//    thread so concurrent fsync requests share one fsync;
//  * four sharded memtables per generation so caller threads insert in parallel
//  after their
//    batches become durable, with per-operation sequence numbers resolving
//    versions on read;
//  * background flush merges the four shards of a generation into one indexed,
//  bloom-filtered
//    table and then retires that generation's WAL segment;
//  * prefix scans use the sparse index to seek and stop early, and compaction
//  never holds the
//    metadata lock while doing table I/O.
#include "tideline/tideline.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "fs_util.h"
#include "sst.h"
#include "wal.h"

namespace tideline {
namespace {

constexpr size_t kMemtableLimitBytes = 128ull * 1024ull * 1024ull;
constexpr size_t kL0CompactionTrigger = 8;
constexpr size_t kMaxPendingBatches = 64;
constexpr size_t kWriteShards = 4;
constexpr const char* kSstPrefix = "sst-";
constexpr const char* kSstSuffix = ".sst";

bool StartsWith(const std::string& text, const std::string& prefix) {
  return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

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

size_t ShardForThread() {
  static std::atomic<uint64_t> tickets{0};
  thread_local const size_t slot =
      static_cast<size_t>(tickets.fetch_add(1, std::memory_order_relaxed) % kWriteShards);
  return slot;
}

class MemTable {
 public:
  void Insert(const std::string& key, MemEntry entry) {
    std::lock_guard<std::mutex> lock(mu_);
    InsertLocked(key, std::move(entry));
  }

  void InsertBatch(const WriteBatch& batch, uint64_t start_seq) {
    std::lock_guard<std::mutex> lock(mu_);
    size_t index = 0;
    for (const WriteBatch::Op& op : batch.ops()) {
      InsertLocked(op.key, MemEntry{op.value, start_seq + index, op.deleted});
      ++index;
    }
  }

  bool Get(const std::string& key, MemEntry* out) const {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = map_.find(key);
    if (it == map_.end())
      return false;
    *out = it->second;
    return true;
  }

  void ScanPrefix(const std::string& prefix, size_t max_entries,
                  std::vector<std::pair<std::string, MemEntry>>* out, bool* truncated) const {
    out->clear();
    *truncated = false;
    std::lock_guard<std::mutex> lock(mu_);
    auto it = map_.lower_bound(prefix);
    while (it != map_.end() && out->size() < max_entries && StartsWith(it->first, prefix)) {
      out->emplace_back(it->first, it->second);
      ++it;
    }
    if (out->size() >= max_entries)
      *truncated = true;
  }

  size_t Bytes() const {
    std::lock_guard<std::mutex> lock(mu_);
    return bytes_;
  }

  MemMap CopyMap() const {
    std::lock_guard<std::mutex> lock(mu_);
    return map_;
  }

 private:
  void InsertLocked(const std::string& key, MemEntry entry) {
    auto it = map_.find(key);
    if (it != map_.end()) {
      if (entry.seq < it->second.seq)
        return;
      bytes_ -= it->second.value.size();
      it->second = std::move(entry);
      bytes_ += it->second.value.size();
    } else {
      bytes_ += key.size() + entry.value.size() + 16;
      map_.emplace(key, std::move(entry));
    }
  }

  mutable std::mutex mu_;
  MemMap map_;
  size_t bytes_ = 0;
};

struct ReadView {
  std::vector<std::shared_ptr<MemTable>> mems;
  std::vector<std::shared_ptr<Sst>> l0;  // newest first
  std::vector<std::shared_ptr<Sst>> l1;  // newest first
};

Status GetFromView(const ReadView& view, const std::string& key, std::string* value, bool* found) {
  *found = false;
  MemEntry best;
  bool have = false;
  auto consider = [&](const MemEntry& entry) {
    if (!have || entry.seq > best.seq) {
      best = entry;
      have = true;
    }
  };
  MemEntry entry;
  for (const auto& mem : view.mems) {
    if (mem->Get(key, &entry))
      consider(entry);
  }
  auto probe_sst = [&](const std::shared_ptr<Sst>& sst) -> Status {
    bool hit = false;
    Status status = sst->Get(key, &entry, &hit);
    if (!status.ok())
      return status;
    if (hit)
      consider(entry);
    return Status::OK();
  };
  for (const auto& sst : view.l0) {
    Status status = probe_sst(sst);
    if (!status.ok())
      return status;
  }
  for (const auto& sst : view.l1) {
    Status status = probe_sst(sst);
    if (!status.ok())
      return status;
  }
  if (have && !best.deleted) {
    if (value != nullptr)
      *value = best.value;
    *found = true;
  }
  return Status::OK();
}

Status ScanFromView(const ReadView& view, const std::string& prefix, size_t limit,
                    std::vector<std::pair<std::string, std::string>>* out) {
  out->clear();
  if (limit == 0)
    return Status::OK();
  size_t per_source = limit + 64;
  for (;;) {
    out->clear();
    std::map<std::string, MemEntry> merged;
    bool truncated = false;
    std::vector<std::string> frontiers;
    auto absorb = [&](const std::vector<std::pair<std::string, MemEntry>>& entries,
                      bool source_truncated) {
      if (source_truncated && !entries.empty()) {
        truncated = true;
        // Every entry this source has not returned yet is strictly greater than this frontier.
        frontiers.push_back(entries.back().first);
      }
      for (const auto& [key, entry] : entries) {
        auto it = merged.find(key);
        if (it == merged.end() || entry.seq > it->second.seq)
          merged[key] = entry;
      }
    };
    std::vector<std::pair<std::string, MemEntry>> entries;
    bool source_truncated = false;
    for (const auto& mem : view.mems) {
      mem->ScanPrefix(prefix, per_source, &entries, &source_truncated);
      absorb(entries, source_truncated);
    }
    for (const auto& sst : view.l0) {
      Status status = sst->ScanPrefix(prefix, per_source, &entries, &source_truncated);
      if (!status.ok())
        return status;
      absorb(entries, source_truncated);
    }
    for (const auto& sst : view.l1) {
      Status status = sst->ScanPrefix(prefix, per_source, &entries, &source_truncated);
      if (!status.ok())
        return status;
      absorb(entries, source_truncated);
    }
    for (const auto& [key, entry] : merged) {
      if (!StartsWith(key, prefix))
        break;
      if (entry.deleted)
        continue;
      out->emplace_back(key, entry.value);
      if (out->size() >= limit)
        break;
    }
    if (!truncated)
      return Status::OK();
    if (out->size() >= limit) {
      bool complete = true;
      for (const std::string& frontier : frontiers) {
        if (!(out->back().first < frontier)) {
          complete = false;
          break;
        }
      }
      if (complete)
        return Status::OK();
    }
    per_source *= 2;
  }
}

class RefSnapshot : public Snapshot {
 public:
  explicit RefSnapshot(ReadView view) : view_(std::move(view)) {}
  Status Get(std::string_view key, std::string* value, bool* found) const override {
    return GetFromView(view_, std::string(key), value, found);
  }
  Status ScanPrefix(std::string_view prefix, size_t limit,
                    std::vector<std::pair<std::string, std::string>>* out) const override {
    return ScanFromView(view_, std::string(prefix), limit, out);
  }

 private:
  ReadView view_;
};

struct FlushJob {
  uint64_t gen = 0;
  std::vector<std::shared_ptr<MemTable>> mems;
};

struct PendingBatch {
  const WriteBatch* batch = nullptr;
  uint64_t start_seq = 0;
  uint64_t end_seq = 0;
  uint64_t gen = 0;
  bool sync = false;
};

class RefEngine : public Engine {
 public:
  explicit RefEngine(std::string dir) : dir_(std::move(dir)) {}
  ~RefEngine() override {
    if (initialized_ && !closed_.load())
      Close();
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
    std::vector<std::shared_ptr<Sst>> tables;
    for (const std::string& name : names) {
      if (!IsSstName(name))
        continue;
      auto sst = Sst::Open(dir_ + "/" + name);
      if (!sst)
        return Status::Corruption("unreadable table " + name);
      next_sst_id_.store(std::max(next_sst_id_.load(), ParseSstId(name) + 1));
      tables.push_back(std::move(sst));
    }
    for (auto it = tables.rbegin(); it != tables.rend(); ++it)
      l0_.push_back(*it);

    std::map<uint64_t, std::shared_ptr<MemTable>> recovered;
    uint64_t max_seq = 0;
    uint64_t max_gen = 0;
    Status status = Wal::ReplayAll(
        dir_,
        [&recovered, &max_gen](uint64_t seq, uint64_t gen, const WriteBatch& batch) {
          max_gen = std::max(max_gen, gen);
          auto& mem = recovered[gen];
          if (!mem)
            mem = std::make_shared<MemTable>();
          size_t index = 0;
          for (const WriteBatch::Op& op : batch.ops()) {
            mem->Insert(op.key, MemEntry{op.value, seq + index, op.deleted});
            ++index;
          }
        },
        &max_seq);
    if (!status.ok())
      return status;
    next_seq_ = std::max<uint64_t>(max_seq, 1);
    for (auto& [gen, mem] : recovered) {
      FlushJob job{gen, {mem}};
      imms_.push_back(job);
      flush_jobs_.push_back(job);
    }
    active_gen_ = max_gen + 1;
    next_gen_ = active_gen_ + 1;
    std::vector<std::shared_ptr<MemTable>> fresh;
    for (size_t i = 0; i < kWriteShards; ++i)
      fresh.push_back(std::make_shared<MemTable>());
    live_gens_[active_gen_] = fresh;
    wal_ = std::make_unique<Wal>();
    status = wal_->Open(dir_);
    if (!status.ok())
      return status;
    flush_thread_ = std::thread([this]() { FlushLoop(); });
    writer_thread_ = std::thread([this]() { WriterLoop(); });
    initialized_ = true;
    return Status::OK();
  }

  Status Write(const WriteBatch& batch, bool sync) override {
    Status valid = ValidateBatch(batch);
    if (!valid.ok())
      return valid;
    if (closed_.load())
      return Status(StatusCode::kClosed, "engine is closed");
    if (batch.empty())
      return Status::OK();
    const size_t shard = ShardForThread();
    PendingBatch pending;
    pending.batch = &batch;
    pending.sync = sync;
    {
      std::lock_guard<std::mutex> lk(state_mu_);
      if (closed_.load())
        return Status(StatusCode::kClosed, "engine is closed");
      pending.gen = active_gen_;
      pending_by_gen_[pending.gen] += 1;
    }
    uint64_t target = 0;
    {
      std::unique_lock<std::mutex> ql(queue_mu_);
      active_writes_ += 1;
      not_full_cv_.wait(ql, [&]() {
        return queue_.size() < kMaxPendingBatches || !writer_error_.ok() || closed_.load();
      });
      if (closed_.load() || !writer_error_.ok()) {
        active_writes_ -= 1;
        Status result =
            !writer_error_.ok() ? writer_error_ : Status(StatusCode::kClosed, "engine is closed");
        ql.unlock();
        DecrementPending(pending.gen);
        idle_cv_.notify_all();
        return result;
      }
      pending.start_seq = next_seq_;
      next_seq_ += batch.Count();
      pending.end_seq = next_seq_;
      target = pending.end_seq;
      queue_.push_back(pending);
      queue_cv_.notify_one();
      commit_cv_.wait(ql, [&]() { return committed_seq_ >= target || !writer_error_.ok(); });
      if (!writer_error_.ok()) {
        active_writes_ -= 1;
        Status result = writer_error_;
        ql.unlock();
        DecrementPending(pending.gen);
        idle_cv_.notify_all();
        return result;
      }
    }
    FinishWrite(batch, pending.start_seq, pending.gen, shard);
    {
      std::lock_guard<std::mutex> ql(queue_mu_);
      active_writes_ -= 1;
      idle_cv_.notify_all();
    }
    return Status::OK();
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
    if (closed_.load())
      return Status(StatusCode::kClosed, "engine is closed");
    ReadView view = CaptureView();
    return GetFromView(view, std::string(key), value, found);
  }

  Status ScanPrefix(std::string_view prefix, size_t limit,
                    std::vector<std::pair<std::string, std::string>>* out) const override {
    if (out == nullptr)
      return Status::InvalidArgument("out is null");
    if (prefix.size() > kMaxKeyBytes)
      return Status::InvalidArgument("prefix too long");
    if (closed_.load())
      return Status(StatusCode::kClosed, "engine is closed");
    ReadView view = CaptureView();
    return ScanFromView(view, std::string(prefix), limit, out);
  }

  std::unique_ptr<Snapshot> CreateSnapshot() const override {
    ReadView view;
    std::lock_guard<std::mutex> lk(state_mu_);
    if (closed_.load())
      return nullptr;
    for (const auto& [gen, mems] : live_gens_) {
      (void)gen;
      for (const auto& mem : mems)
        view.mems.push_back(CloneMem(mem));
    }
    for (const auto& job : imms_) {
      for (const auto& mem : job.mems) {
        if (std::find(view.mems.begin(), view.mems.end(), mem) == view.mems.end()) {
          view.mems.push_back(mem);
        }
      }
    }
    view.l0 = l0_;
    view.l1 = l1_;
    return std::make_unique<RefSnapshot>(std::move(view));
  }

  Status Flush() override {
    if (closed_.load())
      return Status(StatusCode::kClosed, "engine is closed");
    return FlushInternal();
  }

  Status Compact() override {
    if (closed_.load())
      return Status(StatusCode::kClosed, "engine is closed");
    {
      std::unique_lock<std::mutex> lk(state_mu_);
      compaction_cv_.wait(lk, [&]() { return !compaction_running_; });
      compaction_running_ = true;
    }
    Status status = DoCompaction();
    {
      std::lock_guard<std::mutex> lk(state_mu_);
      compaction_running_ = false;
    }
    compaction_cv_.notify_all();
    return status;
  }

  Status Close() override {
    if (!initialized_)
      return Status::OK();
    bool expected = false;
    if (!closed_.compare_exchange_strong(expected, true))
      return Status::OK();
    {
      std::lock_guard<std::mutex> lk(queue_mu_);
      stopping_writer_ = true;
      queue_cv_.notify_all();
      commit_cv_.notify_all();
      not_full_cv_.notify_all();
    }
    if (writer_thread_.joinable())
      writer_thread_.join();
    {
      std::unique_lock<std::mutex> ql(queue_mu_);
      idle_cv_.wait(ql, [&]() { return active_writes_ == 0; });
    }
    Status status = FlushInternal();
    {
      std::lock_guard<std::mutex> lk(state_mu_);
      stop_threads_ = true;
      flush_cv_.notify_all();
    }
    if (flush_thread_.joinable())
      flush_thread_.join();
    wal_->Close();
    return status;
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

  static std::shared_ptr<MemTable> CloneMem(const std::shared_ptr<MemTable>& source) {
    auto copy = std::make_shared<MemTable>();
    for (const auto& [key, entry] : source->CopyMap())
      copy->Insert(key, entry);
    return copy;
  }

  ReadView CaptureView() const {
    ReadView view;
    std::lock_guard<std::mutex> lk(state_mu_);
    for (const auto& [gen, mems] : live_gens_) {
      (void)gen;
      for (const auto& mem : mems)
        view.mems.push_back(mem);
    }
    for (const auto& job : imms_) {
      for (const auto& mem : job.mems) {
        if (std::find(view.mems.begin(), view.mems.end(), mem) == view.mems.end()) {
          view.mems.push_back(mem);
        }
      }
    }
    view.l0 = l0_;
    view.l1 = l1_;
    return view;
  }

  void RotateLocked() {
    auto it = live_gens_.find(active_gen_);
    if (it == live_gens_.end())
      return;
    size_t total = 0;
    for (const auto& mem : it->second)
      total += mem->Bytes();
    if (total == 0)
      return;
    FlushJob job{active_gen_, it->second};
    imms_.push_back(job);
    flush_jobs_.push_back(job);
    active_gen_ = next_gen_++;
    std::vector<std::shared_ptr<MemTable>> fresh;
    fresh.reserve(kWriteShards);
    for (size_t i = 0; i < kWriteShards; ++i)
      fresh.push_back(std::make_shared<MemTable>());
    live_gens_[active_gen_] = std::move(fresh);
    flush_cv_.notify_all();
  }

  void DecrementPending(uint64_t gen) {
    {
      std::lock_guard<std::mutex> lk(state_mu_);
      auto it = pending_by_gen_.find(gen);
      if (it != pending_by_gen_.end()) {
        if (it->second <= 1) {
          pending_by_gen_.erase(it);
        } else {
          --it->second;
        }
      }
    }
    flush_cv_.notify_all();
  }

  void FinishWrite(const WriteBatch& batch, uint64_t start_seq, uint64_t gen, size_t shard) {
    std::shared_ptr<MemTable> mem;
    {
      std::lock_guard<std::mutex> lk(state_mu_);
      auto it = live_gens_.find(gen);
      if (it != live_gens_.end() && shard < it->second.size())
        mem = it->second[shard];
    }
    if (mem)
      mem->InsertBatch(batch, start_seq);
    {
      std::lock_guard<std::mutex> lk(state_mu_);
      auto pending_it = pending_by_gen_.find(gen);
      if (pending_it != pending_by_gen_.end()) {
        if (pending_it->second <= 1) {
          pending_by_gen_.erase(pending_it);
        } else {
          --pending_it->second;
        }
      }
      const auto gen_it = live_gens_.find(active_gen_);
      if (gen_it != live_gens_.end()) {
        size_t total = 0;
        for (const auto& mem_table : gen_it->second)
          total += mem_table->Bytes();
        if (total >= kMemtableLimitBytes)
          RotateLocked();
      }
    }
    flush_cv_.notify_all();
  }

  void WriterLoop() {
    for (;;) {
      std::vector<PendingBatch> group;
      {
        std::unique_lock<std::mutex> ql(queue_mu_);
        queue_cv_.wait(ql, [&]() { return !queue_.empty() || stopping_writer_; });
        if (queue_.empty() && stopping_writer_)
          break;
        group.reserve(queue_.size());
        while (!queue_.empty()) {
          group.push_back(std::move(queue_.front()));
          queue_.pop_front();
        }
      }
      not_full_cv_.notify_all();
      Status status;
      bool need_sync = false;
      for (const PendingBatch& pending : group) {
        status = wal_->AppendBatch(*pending.batch, pending.start_seq, pending.gen);
        if (!status.ok())
          break;
        if (pending.sync)
          need_sync = true;
      }
      if (status.ok() && need_sync)
        status = wal_->Sync();
      {
        std::lock_guard<std::mutex> ql(queue_mu_);
        if (!status.ok()) {
          writer_error_ = status;
        } else if (!group.empty()) {
          committed_seq_ = group.back().end_seq;
        }
      }
      commit_cv_.notify_all();
    }
  }

  void FlushLoop() {
    for (;;) {
      FlushJob job;
      {
        std::unique_lock<std::mutex> lk(state_mu_);
        flush_cv_.wait(lk, [&]() { return stop_threads_ || !flush_jobs_.empty(); });
        if (flush_jobs_.empty() && stop_threads_)
          break;
        job = flush_jobs_.front();
        flush_busy_ = true;
        flush_cv_.wait(lk, [&]() {
          auto it = pending_by_gen_.find(job.gen);
          return it == pending_by_gen_.end() || it->second == 0;
        });
        flush_jobs_.pop_front();
      }
      MemMap merged;
      for (const auto& mem : job.mems) {
        for (auto& [key, entry] : mem->CopyMap()) {
          (void)key;
          auto it = merged.find(key);
          if (it == merged.end() || entry.seq > it->second.seq)
            merged[key] = std::move(entry);
        }
      }
      const uint64_t id = next_sst_id_.fetch_add(1);
      const std::string path = SstPath(dir_, id);
      Status status = Sst::WriteFile(path, path + ".tmp", merged);
      std::shared_ptr<Sst> sst;
      if (status.ok())
        sst = Sst::Open(path);
      if (status.ok() && !sst)
        status = Status::Corruption("cannot reopen freshly written table");
      bool run_compaction = false;
      {
        std::lock_guard<std::mutex> lk(state_mu_);
        if (status.ok()) {
          l0_.insert(l0_.begin(), sst);
          for (auto it = imms_.begin(); it != imms_.end(); ++it) {
            if (it->gen == job.gen) {
              imms_.erase(it);
              break;
            }
          }
          live_gens_.erase(job.gen);
          ::unlink(Wal::SegmentPath(dir_, job.gen).c_str());
          status = FsyncDir(dir_);
          if (status.ok() && l0_.size() >= kL0CompactionTrigger && !compaction_running_) {
            compaction_running_ = true;
            run_compaction = true;
          }
        }
        if (!status.ok())
          flush_error_ = status;
        flush_busy_ = false;
      }
      flush_cv_.notify_all();
      if (run_compaction) {
        Status compaction_status = DoCompaction();
        {
          std::lock_guard<std::mutex> lk(state_mu_);
          compaction_running_ = false;
          if (!compaction_status.ok())
            flush_error_ = compaction_status;
        }
        compaction_cv_.notify_all();
      }
      if (!status.ok())
        break;
    }
  }

  Status DoCompaction() {
    std::vector<std::shared_ptr<Sst>> sources;
    {
      std::lock_guard<std::mutex> lk(state_mu_);
      sources = l0_;
      sources.insert(sources.end(), l1_.begin(), l1_.end());
    }
    if (sources.size() < 2)
      return Status::OK();
    MemMap merged;
    for (const auto& sst : sources) {
      Status status = sst->ForEach([&merged](const std::string& key, const MemEntry& entry) {
        auto it = merged.find(key);
        if (it == merged.end() || entry.seq > it->second.seq)
          merged[key] = entry;
        return true;
      });
      if (!status.ok())
        return status;
    }
    const uint64_t id = next_sst_id_.fetch_add(1);
    const std::string path = SstPath(dir_, id);
    Status status = Sst::WriteFile(path, path + ".tmp", merged);
    if (!status.ok())
      return status;
    std::shared_ptr<Sst> sst = Sst::Open(path);
    if (!sst)
      return Status::Corruption("cannot reopen compacted table");
    {
      std::lock_guard<std::mutex> lk(state_mu_);
      auto is_source = [&sources](const std::shared_ptr<Sst>& candidate) {
        return std::find(sources.begin(), sources.end(), candidate) != sources.end();
      };
      l0_.erase(std::remove_if(l0_.begin(), l0_.end(), is_source), l0_.end());
      l1_.erase(std::remove_if(l1_.begin(), l1_.end(), is_source), l1_.end());
      l1_.insert(l1_.begin(), sst);
      for (const auto& old : sources)
        ::unlink(old->path().c_str());
    }
    FsyncDir(dir_);
    return Status::OK();
  }

  Status FlushInternal() {
    {
      std::lock_guard<std::mutex> lk(state_mu_);
      const auto it = live_gens_.find(active_gen_);
      if (it != live_gens_.end()) {
        size_t total = 0;
        for (const auto& mem : it->second)
          total += mem->Bytes();
        if (total > 0)
          RotateLocked();
      }
    }
    flush_cv_.notify_all();
    std::unique_lock<std::mutex> lk(state_mu_);
    flush_cv_.wait(lk,
                   [&]() { return (flush_jobs_.empty() && !flush_busy_) || !flush_error_.ok(); });
    return flush_error_;
  }

  std::string dir_;
  std::atomic<bool> closed_{false};
  bool initialized_ = false;

  mutable std::mutex state_mu_;
  std::condition_variable flush_cv_;
  std::condition_variable compaction_cv_;
  uint64_t active_gen_ = 1;
  uint64_t next_gen_ = 2;
  std::map<uint64_t, std::vector<std::shared_ptr<MemTable>>> live_gens_;
  std::deque<FlushJob> imms_;
  std::deque<FlushJob> flush_jobs_;
  std::map<uint64_t, size_t> pending_by_gen_;
  std::vector<std::shared_ptr<Sst>> l0_;
  std::vector<std::shared_ptr<Sst>> l1_;
  std::atomic<uint64_t> next_sst_id_{1};
  bool flush_busy_ = false;
  bool compaction_running_ = false;
  bool stop_threads_ = false;
  Status flush_error_;
  std::thread flush_thread_;

  std::mutex queue_mu_;
  std::condition_variable queue_cv_;
  std::condition_variable not_full_cv_;
  std::condition_variable commit_cv_;
  std::condition_variable idle_cv_;
  std::deque<PendingBatch> queue_;
  uint64_t next_seq_ = 1;
  uint64_t committed_seq_ = 0;
  size_t active_writes_ = 0;
  Status writer_error_;
  bool stopping_writer_ = false;
  std::thread writer_thread_;
  std::unique_ptr<Wal> wal_;
};

}  // namespace

Status Engine::Open(const std::string& dir, std::unique_ptr<Engine>* out) {
  if (out == nullptr)
    return Status::InvalidArgument("out is null");
  auto engine = std::make_unique<RefEngine>(dir);
  Status status = engine->Init();
  if (!status.ok()) {
    out->reset();
    return status;
  }
  *out = std::move(engine);
  return Status::OK();
}

}  // namespace tideline
