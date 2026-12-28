#include "wal.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

#include "crc32.h"
#include "fs_util.h"

namespace tideline {
namespace {

constexpr uint32_t kWalMagic = 0x544C4232u;
constexpr size_t kHeaderBytes = 4 + 4 + 8 + 8 + 4;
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

bool IsWalName(const std::string& name) {
  return name.size() > 8 && name.rfind("wal-", 0) == 0 &&
         name.compare(name.size() - 4, 4, ".log") == 0;
}

}  // namespace

std::string Wal::SegmentPath(const std::string& dir, uint64_t seg_id) {
  char buffer[64];
  std::snprintf(buffer, sizeof(buffer), "wal-%020llu.log", static_cast<unsigned long long>(seg_id));
  return dir + "/" + buffer;
}

Wal::~Wal() {
  Close();
}

Status Wal::Open(const std::string& dir) {
  dir_ = dir;
  return Status::OK();
}

void Wal::Close() {
  if (fd_ >= 0) {
    ::close(fd_);
    fd_ = -1;
  }
  seg_id_ = 0;
}

Status Wal::AppendBatch(const WriteBatch& batch, uint64_t seq, uint64_t seg_id) {
  if (fd_ < 0 || seg_id_ != seg_id) {
    if (fd_ >= 0) {
      Status flush_status = FsyncFd(fd_);
      ::close(fd_);
      fd_ = -1;
      if (!flush_status.ok())
        return flush_status;
    }
    const std::string path = SegmentPath(dir_, seg_id);
    fd_ = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd_ < 0)
      return ErrnoStatus("open " + path, errno);
    seg_id_ = seg_id;
  }
  std::string payload = EncodePayload(batch);
  std::string record;
  record.reserve(kHeaderBytes + payload.size());
  AppendU32(&record, kWalMagic);
  AppendU32(&record, Crc32(payload.data(), payload.size()));
  AppendU64(&record, seq);
  AppendU64(&record, seg_id);
  AppendU32(&record, static_cast<uint32_t>(payload.size()));
  record.append(payload);
  return WriteAll(fd_, record.data(), record.size());
}

Status Wal::Sync() {
  if (fd_ < 0)
    return Status::OK();
  return FsyncFd(fd_);
}

Status Wal::ReplayAll(const std::string& dir,
                      const std::function<void(uint64_t, uint64_t, const WriteBatch&)>& apply,
                      uint64_t* max_seq) {
  std::error_code ec;
  std::vector<std::string> names;
  for (auto it = std::filesystem::directory_iterator(dir, ec);
       !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
    const std::string name = it->path().filename().string();
    if (IsWalName(name))
      names.push_back(name);
  }
  if (ec)
    return Status::IOError("cannot list wal directory " + dir);
  std::sort(names.begin(), names.end());
  for (const std::string& name : names) {
    const std::string path = dir + "/" + name;
    int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0)
      return ErrnoStatus("open " + path, errno);
    struct stat st {};
    if (::fstat(fd, &st) != 0) {
      ::close(fd);
      return Status::IOError("cannot stat " + path);
    }
    const uint64_t file_size = static_cast<uint64_t>(st.st_size);
    uint64_t offset = 0;
    bool stop = false;
    while (!stop && offset + kHeaderBytes <= file_size) {
      unsigned char header[kHeaderBytes];
      if (!ReadAllAt(fd, offset, kHeaderBytes, header))
        break;
      uint32_t magic = 0;
      uint32_t crc = 0;
      uint64_t seq = 0;
      uint64_t seg = 0;
      uint32_t payload_len = 0;
      std::memcpy(&magic, header, 4);
      std::memcpy(&crc, header + 4, 4);
      std::memcpy(&seq, header + 8, 8);
      std::memcpy(&seg, header + 16, 8);
      std::memcpy(&payload_len, header + 24, 4);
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
      apply(seq, seg, batch);
      if (max_seq != nullptr && seq + batch.Count() > *max_seq)
        *max_seq = seq + batch.Count();
      offset += kHeaderBytes + payload_len;
    }
    ::close(fd);
    (void)stop;
  }
  return Status::OK();
}

}  // namespace tideline
