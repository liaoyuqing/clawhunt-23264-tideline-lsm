#include "sst.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "fs_util.h"

namespace tideline {
namespace {

constexpr char kSstMagic[8] = {'T', 'L', 'S', 'S', 'T', '0', '0', '1'};
constexpr size_t kReadBufferBytes = 1u << 16;

void AppendU32(std::string* out, uint32_t value) {
  out->append(reinterpret_cast<const char*>(&value), 4);
}

// Sequential reader over a shared file descriptor using pread, so it never disturbs other
// readers of the same Sst.
class BufferedRecordReader {
 public:
  BufferedRecordReader(int fd, uint64_t offset) : fd_(fd), file_pos_(offset) {}

  bool ReadBytes(size_t count, std::string* out) {
    out->clear();
    while (count > 0) {
      if (buffer_pos_ == buffer_len_) {
        if (!Fill())
          return false;
      }
      const size_t take = std::min(count, buffer_len_ - buffer_pos_);
      out->append(buffer_.data() + buffer_pos_, take);
      buffer_pos_ += take;
      count -= take;
    }
    return true;
  }

 private:
  bool Fill() {
    ssize_t got = ::pread(fd_, buffer_.data(), buffer_.size(), static_cast<off_t>(file_pos_));
    if (got <= 0)
      return false;
    buffer_pos_ = 0;
    buffer_len_ = static_cast<size_t>(got);
    file_pos_ += static_cast<uint64_t>(got);
    return true;
  }

  int fd_;
  uint64_t file_pos_;
  std::vector<char> buffer_ = std::vector<char>(kReadBufferBytes);
  size_t buffer_pos_ = 0;
  size_t buffer_len_ = 0;
};

bool ReadRecord(BufferedRecordReader* reader, std::string* key, MemEntry* entry, bool* ok) {
  *ok = true;
  std::string header;
  if (!reader->ReadBytes(4, &header))
    return false;  // clean end of table
  uint32_t key_len = 0;
  std::memcpy(&key_len, header.data(), 4);
  if (!reader->ReadBytes(4, &header)) {
    *ok = false;
    return false;
  }
  uint32_t value_len = 0;
  std::memcpy(&value_len, header.data(), 4);
  if (!reader->ReadBytes(1, &header)) {
    *ok = false;
    return false;
  }
  const bool deleted = header[0] != 0;
  if (key_len == 0 || key_len > kMaxKeyBytes || value_len > kMaxValueBytes) {
    *ok = false;
    return false;
  }
  if (!reader->ReadBytes(key_len, key)) {
    *ok = false;
    return false;
  }
  entry->value.clear();
  if (value_len > 0 && !reader->ReadBytes(value_len, &entry->value)) {
    *ok = false;
    return false;
  }
  entry->deleted = deleted;
  return true;
}

}  // namespace

Sst::~Sst() {
  if (fd_ >= 0)
    ::close(fd_);
}

Status Sst::WriteFile(const std::string& final_path, const std::string& temp_path,
                      const MemMap& entries) {
  std::string contents;
  size_t approx = 8;
  for (const auto& [key, entry] : entries)
    approx += 9 + key.size() + entry.value.size();
  contents.reserve(approx);
  contents.append(kSstMagic, 8);
  for (const auto& [key, entry] : entries) {
    AppendU32(&contents, static_cast<uint32_t>(key.size()));
    AppendU32(&contents, static_cast<uint32_t>(entry.value.size()));
    contents.push_back(entry.deleted ? 1 : 0);
    contents.append(key);
    contents.append(entry.value);
  }
  return WriteFileDurable(final_path, temp_path, contents);
}

std::shared_ptr<Sst> Sst::Open(const std::string& path) {
  int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0)
    return nullptr;
  char magic[8];
  if (!ReadAllAt(fd, 0, 8, magic) || std::memcmp(magic, kSstMagic, 8) != 0) {
    ::close(fd);
    return nullptr;
  }
  return std::shared_ptr<Sst>(new Sst(path, fd));
}

Status Sst::Get(const std::string& key, MemEntry* out, bool* found) const {
  // A baseline table may hold concatenated, unsorted runs, so scan all records and keep the
  // last match (the newest run is always appended last).
  *found = false;
  BufferedRecordReader reader(fd_, 8);
  while (true) {
    std::string record_key;
    MemEntry entry;
    bool ok = true;
    if (!ReadRecord(&reader, &record_key, &entry, &ok)) {
      if (!ok)
        return Status::Corruption("truncated sst " + path_);
      break;
    }
    if (record_key == key) {
      *out = std::move(entry);
      *found = true;
    }
  }
  return Status::OK();
}

Status Sst::ConcatFiles(const std::string& final_path, const std::string& temp_path,
                        const std::vector<std::shared_ptr<Sst>>& sources) {
  int out = ::open(temp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (out < 0)
    return ErrnoStatus("open " + temp_path, errno);
  Status status = WriteAll(out, kSstMagic, 8);
  std::vector<char> buffer(kReadBufferBytes);
  for (const auto& source : sources) {
    if (!status.ok())
      break;
    struct stat st {};
    if (::fstat(source->fd(), &st) != 0) {
      status = Status::IOError("cannot stat source table");
      break;
    }
    uint64_t offset = 8;
    const uint64_t size = static_cast<uint64_t>(st.st_size);
    while (offset < size && status.ok()) {
      const size_t chunk = static_cast<size_t>(std::min<uint64_t>(buffer.size(), size - offset));
      if (!ReadAllAt(source->fd(), offset, chunk, buffer.data())) {
        status = Status::IOError("cannot read source table");
        break;
      }
      status = WriteAll(out, buffer.data(), chunk);
      offset += chunk;
    }
  }
  if (status.ok())
    status = FsyncFd(out);
  ::close(out);
  if (!status.ok()) {
    ::unlink(temp_path.c_str());
    return status;
  }
  if (::rename(temp_path.c_str(), final_path.c_str()) != 0) {
    int err = errno;
    ::unlink(temp_path.c_str());
    return ErrnoStatus("rename " + temp_path, err);
  }
  std::filesystem::path parent = std::filesystem::path(final_path).parent_path();
  if (parent.empty())
    parent = ".";
  return FsyncDir(parent.string());
}

Status Sst::ForEach(const std::function<bool(const std::string&, const MemEntry&)>& fn) const {
  BufferedRecordReader reader(fd_, 8);
  while (true) {
    std::string record_key;
    MemEntry entry;
    bool ok = true;
    if (!ReadRecord(&reader, &record_key, &entry, &ok)) {
      if (!ok)
        return Status::Corruption("truncated sst " + path_);
      break;
    }
    if (!fn(record_key, entry))
      break;
  }
  return Status::OK();
}

}  // namespace tideline
