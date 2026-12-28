#include "wal.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <utility>

#include "crc32.h"
#include "fs_util.h"

namespace tideline {
namespace {

constexpr uint32_t kWalMagic = 0x544C4231u;  // "1BLT" little endian
constexpr size_t kHeaderBytes = 4 + 4 + 8 + 4;
constexpr size_t kSeqOffset = 8;
constexpr uint32_t kMaxPayloadBytes = 64u * 1024u * 1024u;

void AppendU32(std::string* out, uint32_t value) {
  out->append(reinterpret_cast<const char*>(&value), 4);
}

void AppendU64(std::string* out, uint64_t value) {
  out->append(reinterpret_cast<const char*>(&value), 8);
}

bool ReadU32(const std::string& in, size_t* pos, uint32_t* value) {
  if (*pos + 4 > in.size())
    return false;
  std::memcpy(value, in.data() + *pos, 4);
  *pos += 4;
  return true;
}

std::string EncodePayload(const WriteBatch& batch) {
  std::string payload;
  payload.reserve(4 + batch.ApproximateBytes());
  AppendU32(&payload, static_cast<uint32_t>(batch.Count()));
  for (const WriteBatch::Op& op : batch.ops()) {
    payload.push_back(op.deleted ? 1 : 0);
    AppendU32(&payload, static_cast<uint32_t>(op.key.size()));
    AppendU32(&payload, static_cast<uint32_t>(op.value.size()));
    payload.append(op.key);
    payload.append(op.value);
  }
  return payload;
}

bool DecodePayload(const std::string& payload, WriteBatch* batch) {
  size_t pos = 0;
  uint32_t count = 0;
  if (!ReadU32(payload, &pos, &count))
    return false;
  if (count > kMaxBatchOps)
    return false;
  for (uint32_t i = 0; i < count; ++i) {
    if (pos + 1 + 4 + 4 > payload.size())
      return false;
    bool deleted = payload[pos++] != 0;
    uint32_t key_len = 0;
    uint32_t value_len = 0;
    if (!ReadU32(payload, &pos, &key_len) || !ReadU32(payload, &pos, &value_len))
      return false;
    if (key_len == 0 || key_len > kMaxKeyBytes || value_len > kMaxValueBytes)
      return false;
    if (pos + key_len + value_len > payload.size())
      return false;
    std::string key(payload.data() + pos, key_len);
    pos += key_len;
    std::string value(payload.data() + pos, value_len);
    pos += value_len;
    if (deleted) {
      batch->Delete(key);
    } else {
      batch->Put(key, value);
    }
  }
  return pos == payload.size();
}

}  // namespace

Wal::~Wal() {
  Close();
}

Status Wal::Open(const std::string& dir) {
  path_ = dir + "/wal.log";
  return Status::OK();
}

std::string Wal::EncodeRecord(const WriteBatch& batch) {
  std::string payload = EncodePayload(batch);
  std::string record;
  record.reserve(kHeaderBytes + payload.size());
  AppendU32(&record, kWalMagic);
  AppendU32(&record, Crc32(payload.data(), payload.size()));
  uint64_t seq = 0;
  AppendU64(&record, seq);
  AppendU32(&record, static_cast<uint32_t>(payload.size()));
  record.append(payload);
  return record;
}

void Wal::SetSequence(std::string* record, uint64_t seq) {
  std::memcpy(record->data() + kSeqOffset, &seq, 8);
}

Status Wal::Append(std::string record, bool sync, uint64_t* ticket) {
  std::lock_guard<std::mutex> lock(mu_);
  if (has_error_)
    return error_;
  if (fd_ < 0) {
    fd_ = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd_ < 0) {
      has_error_ = true;
      error_ = ErrnoStatus("open " + path_, errno);
      return error_;
    }
  }
  ++last_ticket_;
  if (sync)
    max_sync_ticket_ = last_ticket_;
  if (ticket != nullptr)
    *ticket = last_ticket_;
  pending_.push_back(std::move(record));
  return Status::OK();
}

Status Wal::Wait(uint64_t ticket, bool sync) {
  std::unique_lock<std::mutex> lock(mu_);
  while (true) {
    if (has_error_)
      return error_;
    if (sync ? (durable_ticket_ >= ticket) : (written_ticket_ >= ticket))
      return Status::OK();
    if (io_busy_) {
      cv_.wait(lock);
      continue;
    }
    bool has_data = !pending_.empty();
    bool need_sync = false;
    uint64_t target = 0;
    if (has_data) {
      target = last_ticket_;
      need_sync = max_sync_ticket_ > durable_ticket_ && max_sync_ticket_ <= target;
    } else if (sync && written_ticket_ >= ticket) {
      target = written_ticket_;
      need_sync = true;
    } else {
      cv_.wait(lock);
      continue;
    }
    io_busy_ = true;
    std::deque<std::string> data;
    if (has_data)
      data.swap(pending_);
    const int fd = fd_;
    lock.unlock();
    Status status = Status::OK();
    for (const std::string& record : data) {
      status = WriteAll(fd, record.data(), record.size());
      if (!status.ok())
        break;
    }
    if (status.ok() && need_sync)
      status = FsyncFd(fd);
    lock.lock();
    io_busy_ = false;
    if (status.ok()) {
      written_ticket_ = std::max(written_ticket_, target);
      if (need_sync)
        durable_ticket_ = std::max(durable_ticket_, target);
    } else {
      has_error_ = true;
      error_ = status;
    }
    cv_.notify_all();
    if (!status.ok())
      return status;
  }
}

Status Wal::Reset() {
  std::unique_lock<std::mutex> lock(mu_);
  if (has_error_)
    return error_;
  cv_.wait(lock, [this] { return !io_busy_; });
  pending_.clear();
  written_ticket_ = last_ticket_;
  durable_ticket_ = last_ticket_;
  const int fd = fd_;
  if (fd < 0)
    return Status::OK();
  io_busy_ = true;
  lock.unlock();
  Status status = Status::OK();
  if (::ftruncate(fd, 0) != 0) {
    status = ErrnoStatus("ftruncate " + path_, errno);
  } else {
    status = FsyncFd(fd);
  }
  lock.lock();
  io_busy_ = false;
  if (!status.ok()) {
    has_error_ = true;
    error_ = status;
  }
  cv_.notify_all();
  return status;
}

void Wal::Close() {
  std::unique_lock<std::mutex> lock(mu_);
  cv_.wait(lock, [this] { return !io_busy_; });
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
}

Status Wal::Replay(const std::string& path,
                   const std::function<void(uint64_t, const WriteBatch&)>& apply,
                   uint64_t* max_seq) {
  int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    if (errno == ENOENT)
      return Status::OK();
    return ErrnoStatus("open " + path, errno);
  }
  uint64_t file_size = 0;
  struct stat st {};
  if (::fstat(fd, &st) == 0)
    file_size = static_cast<uint64_t>(st.st_size);
  uint64_t offset = 0;
  while (offset + kHeaderBytes <= file_size) {
    unsigned char header[kHeaderBytes];
    if (!ReadAllAt(fd, offset, kHeaderBytes, header))
      break;
    uint32_t magic = 0;
    std::memcpy(&magic, header, 4);
    uint32_t crc = 0;
    std::memcpy(&crc, header + 4, 4);
    uint64_t seq = 0;
    std::memcpy(&seq, header + 8, 8);
    uint32_t payload_len = 0;
    std::memcpy(&payload_len, header + 16, 4);
    if (magic != kWalMagic || payload_len > kMaxPayloadBytes)
      break;
    if (offset + kHeaderBytes + payload_len > file_size)
      break;
    std::string payload(payload_len, '\0');
    if (!ReadAllAt(fd, offset + kHeaderBytes, payload_len, payload.data()))
      break;
    if (Crc32(payload.data(), payload.size()) != crc)
      break;
    WriteBatch batch;
    if (!DecodePayload(payload, &batch))
      break;
    apply(seq, batch);
    if (max_seq != nullptr && seq + batch.Count() > *max_seq)
      *max_seq = seq + batch.Count();
    offset += kHeaderBytes + payload_len;
  }
  ::close(fd);
  return Status::OK();
}

}  // namespace tideline
