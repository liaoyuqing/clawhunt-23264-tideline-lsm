#include "sst.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "fs_util.h"

namespace tideline {
namespace {

constexpr char kSstMagic[8] = {'T', 'L', 'S', 'S', 'T', '0', '0', '2'};
constexpr uint32_t kFooterMagic = 0x544C464Eu;
constexpr size_t kFooterBytes = 24;
constexpr size_t kBlockRecords = 48;
constexpr size_t kReadBufferBytes = 1u << 16;
constexpr size_t kWriteBufferBytes = 1u << 20;

void AppendU32(std::string* out, uint32_t value) {
  out->append(reinterpret_cast<const char*>(&value), 4);
}

void AppendU64(std::string* out, uint64_t value) {
  out->append(reinterpret_cast<const char*>(&value), 8);
}

// Buffered writer for record sections.
class OutBuffer {
 public:
  explicit OutBuffer(int fd) : fd_(fd) {}

  Status AppendRecord(const std::string& key, const MemEntry& entry) {
    if (!status_.ok())
      return status_;
    char header[9];
    uint32_t key_len = static_cast<uint32_t>(key.size());
    uint32_t value_len = static_cast<uint32_t>(entry.value.size());
    std::memcpy(header, &key_len, 4);
    std::memcpy(header + 4, &value_len, 4);
    header[8] = entry.deleted ? 1 : 0;
    buffer_.append(header, sizeof(header));
    buffer_.append(key);
    buffer_.append(entry.value);
    if (buffer_.size() >= kWriteBufferBytes)
      return Flush();
    return Status::OK();
  }

  Status Flush() {
    if (!status_.ok())
      return status_;
    if (!buffer_.empty()) {
      status_ = WriteAll(fd_, buffer_.data(), buffer_.size());
      buffer_.clear();
    }
    return status_;
  }

 private:
  int fd_;
  std::string buffer_;
  Status status_;
};

// Writes the index and footer, fsyncs and atomically installs the finished table.
Status FinishTable(int fd, const std::vector<Sst::IndexEntry>& index, uint64_t index_offset,
                   const std::string& final_path, const std::string& temp_path) {
  std::string bytes;
  bytes.reserve(index.size() * 28);
  for (const Sst::IndexEntry& entry : index) {
    AppendU32(&bytes, static_cast<uint32_t>(entry.first_key.size()));
    bytes.append(entry.first_key);
    AppendU64(&bytes, entry.offset);
  }
  Status status = WriteAll(fd, bytes.data(), bytes.size());
  if (status.ok()) {
    char footer[kFooterBytes] = {};
    uint32_t block_count = static_cast<uint32_t>(index.size());
    uint32_t footer_magic = kFooterMagic;
    std::memcpy(footer, &index_offset, 8);
    std::memcpy(footer + 8, &block_count, 4);
    std::memcpy(footer + 12, &footer_magic, 4);
    status = WriteAll(fd, footer, sizeof(footer));
  }
  if (status.ok())
    status = FsyncFd(fd);
  ::close(fd);
  if (!status.ok()) {
    ::unlink(temp_path.c_str());
    return status;
  }
  return RenameFileDurable(final_path, temp_path);
}

}  // namespace

class SstIterator::Reader {
 public:
  Reader(int fd, uint64_t start, uint64_t end) : fd_(fd), file_pos_(start), end_(end) {}

  bool Next(std::string* key, MemEntry* entry, bool* ok) {
    *ok = true;
    std::string header;
    if (!ReadBytes(4, &header))
      return false;
    uint32_t key_len = 0;
    std::memcpy(&key_len, header.data(), 4);
    if (!ReadBytes(4, &header)) {
      *ok = false;
      return false;
    }
    uint32_t value_len = 0;
    std::memcpy(&value_len, header.data(), 4);
    if (!ReadBytes(1, &header)) {
      *ok = false;
      return false;
    }
    const bool deleted = header[0] != 0;
    if (key_len == 0 || key_len > kMaxKeyBytes || value_len > kMaxValueBytes) {
      *ok = false;
      return false;
    }
    if (!ReadBytes(key_len, key)) {
      *ok = false;
      return false;
    }
    entry->value.clear();
    if (value_len > 0 && !ReadBytes(value_len, &entry->value)) {
      *ok = false;
      return false;
    }
    entry->deleted = deleted;
    return true;
  }

 private:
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

  bool Fill() {
    if (file_pos_ >= end_)
      return false;
    const size_t want = static_cast<size_t>(std::min<uint64_t>(buffer_.size(), end_ - file_pos_));
    const ssize_t got = ::pread(fd_, buffer_.data(), want, static_cast<off_t>(file_pos_));
    if (got <= 0)
      return false;
    buffer_pos_ = 0;
    buffer_len_ = static_cast<size_t>(got);
    file_pos_ += static_cast<uint64_t>(got);
    return true;
  }

  int fd_;
  uint64_t file_pos_;
  uint64_t end_;
  std::vector<char> buffer_ = std::vector<char>(kReadBufferBytes);
  size_t buffer_pos_ = 0;
  size_t buffer_len_ = 0;
};

SstIterator::SstIterator() = default;
SstIterator::~SstIterator() = default;
SstIterator::SstIterator(SstIterator&&) noexcept = default;
SstIterator& SstIterator::operator=(SstIterator&&) noexcept = default;

bool SstIterator::Next() {
  if (!valid_ || !reader_) {
    valid_ = false;
    return false;
  }
  bool ok = true;
  if (!reader_->Next(&key_, &entry_, &ok)) {
    valid_ = false;
    return false;
  }
  return true;
}

Sst::~Sst() {
  if (fd_ >= 0)
    ::close(fd_);
}

Status Sst::WriteFile(const std::string& final_path, const std::string& temp_path,
                      const MemMap& entries) {
  int out = ::open(temp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (out < 0)
    return ErrnoStatus("open " + temp_path, errno);
  Status status = WriteAll(out, kSstMagic, 8);
  OutBuffer buffer(out);
  uint64_t offset = 8;
  std::vector<IndexEntry> index;
  size_t count = 0;
  if (status.ok()) {
    for (const auto& [key, entry] : entries) {
      if (count % kBlockRecords == 0)
        index.push_back(IndexEntry{key, offset});
      status = buffer.AppendRecord(key, entry);
      if (!status.ok())
        break;
      offset += 9 + key.size() + entry.value.size();
      ++count;
    }
  }
  if (status.ok())
    status = buffer.Flush();
  if (!status.ok()) {
    ::close(out);
    ::unlink(temp_path.c_str());
    return status;
  }
  return FinishTable(out, index, offset, final_path, temp_path);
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

Status Sst::EnsureIndex() const {
  std::lock_guard<std::mutex> lock(load_mu_);
  if (loaded_)
    return load_status_;
  loaded_ = true;
  load_status_ = Status::OK();
  struct stat st {};
  if (::fstat(fd_, &st) != 0) {
    load_status_ = ErrnoStatus("fstat " + path_, errno);
    return load_status_;
  }
  const uint64_t size = static_cast<uint64_t>(st.st_size);
  if (size < 8 + kFooterBytes) {
    load_status_ = Status::Corruption("truncated sst " + path_);
    return load_status_;
  }
  unsigned char footer[kFooterBytes];
  if (!ReadAllAt(fd_, size - kFooterBytes, kFooterBytes, footer)) {
    load_status_ = Status::Corruption("cannot read sst footer " + path_);
    return load_status_;
  }
  uint64_t index_offset = 0;
  uint32_t block_count = 0;
  uint32_t footer_magic = 0;
  std::memcpy(&index_offset, footer, 8);
  std::memcpy(&block_count, footer + 8, 4);
  std::memcpy(&footer_magic, footer + 12, 4);
  if (footer_magic != kFooterMagic || index_offset < 8 || index_offset > size - kFooterBytes) {
    load_status_ = Status::Corruption("bad sst footer " + path_);
    return load_status_;
  }
  records_end_ = index_offset;
  const uint64_t index_bytes = size - kFooterBytes - index_offset;
  std::string raw(static_cast<size_t>(index_bytes), '\0');
  if (index_bytes > 0 && !ReadAllAt(fd_, index_offset, raw.size(), raw.data())) {
    load_status_ = Status::Corruption("cannot read sst index " + path_);
    return load_status_;
  }
  index_.clear();
  index_.reserve(block_count);
  size_t pos = 0;
  for (uint32_t i = 0; i < block_count; ++i) {
    if (pos + 4 > raw.size()) {
      load_status_ = Status::Corruption("truncated sst index " + path_);
      return load_status_;
    }
    uint32_t key_len = 0;
    std::memcpy(&key_len, raw.data() + pos, 4);
    pos += 4;
    if (key_len == 0 || key_len > kMaxKeyBytes || pos + key_len + 8 > raw.size()) {
      load_status_ = Status::Corruption("bad sst index " + path_);
      return load_status_;
    }
    IndexEntry entry;
    entry.first_key.assign(raw.data() + pos, key_len);
    pos += key_len;
    std::memcpy(&entry.offset, raw.data() + pos, 8);
    pos += 8;
    if (entry.offset < 8 || entry.offset >= records_end_) {
      load_status_ = Status::Corruption("bad sst block offset " + path_);
      return load_status_;
    }
    index_.push_back(std::move(entry));
  }
  if (pos != raw.size()) {
    load_status_ = Status::Corruption("bad sst index size " + path_);
    return load_status_;
  }
  return load_status_;
}

Status Sst::Get(std::string_view key, MemEntry* out, bool* found) const {
  *found = false;
  Status status = EnsureIndex();
  if (!status.ok())
    return status;
  if (index_.empty())
    return Status::OK();
  size_t lo = 0;
  size_t hi = index_.size();
  while (lo < hi) {
    const size_t mid = (lo + hi) / 2;
    if (index_[mid].first_key <= key) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  if (lo == 0)
    return Status::OK();
  const uint64_t start = index_[lo - 1].offset;
  const uint64_t end = (lo < index_.size()) ? index_[lo].offset : records_end_;
  if (end <= start || end > records_end_) {
    return Status::Corruption("bad sst block range " + path_);
  }
  std::string block(static_cast<size_t>(end - start), '\0');
  if (!ReadAllAt(fd_, start, block.size(), block.data())) {
    return Status::Corruption("cannot read sst block " + path_);
  }
  size_t pos = 0;
  while (pos + 9 <= block.size()) {
    uint32_t key_len = 0;
    uint32_t value_len = 0;
    std::memcpy(&key_len, block.data() + pos, 4);
    std::memcpy(&value_len, block.data() + pos + 4, 4);
    const bool deleted = block[pos + 8] != 0;
    pos += 9;
    if (key_len == 0 || key_len > kMaxKeyBytes || value_len > kMaxValueBytes ||
        pos + key_len + value_len > block.size()) {
      return Status::Corruption("truncated sst record " + path_);
    }
    if (std::string_view(block.data() + pos, key_len) == key) {
      out->value.assign(block.data() + pos + key_len, value_len);
      out->deleted = deleted;
      *found = true;
      return Status::OK();
    }
    pos += key_len + value_len;
  }
  if (pos != block.size())
    return Status::Corruption("trailing sst bytes " + path_);
  return Status::OK();
}

Status Sst::MakeIterator(std::string_view start, SstIterator* out) const {
  *out = SstIterator();
  Status status = EnsureIndex();
  if (!status.ok())
    return status;
  if (index_.empty())
    return Status::OK();
  size_t lo = 0;
  size_t hi = index_.size();
  while (lo < hi) {
    const size_t mid = (lo + hi) / 2;
    if (index_[mid].first_key <= start) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  const size_t block = (lo == 0) ? 0 : lo - 1;
  const uint64_t begin = index_[block].offset;
  auto reader = std::make_unique<SstIterator::Reader>(fd_, begin, records_end_);
  std::string key;
  MemEntry entry;
  bool ok = true;
  while (reader->Next(&key, &entry, &ok)) {
    if (key >= start) {
      out->sst_ = shared_from_this();
      out->reader_ = std::move(reader);
      out->key_ = std::move(key);
      out->entry_ = std::move(entry);
      out->valid_ = true;
      return Status::OK();
    }
  }
  return Status::OK();
}

Status Sst::MergeFiles(const std::string& final_path, const std::string& temp_path,
                       const std::vector<std::shared_ptr<Sst>>& sources) {
  int out = ::open(temp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (out < 0)
    return ErrnoStatus("open " + temp_path, errno);
  Status status = WriteAll(out, kSstMagic, 8);
  std::vector<SstIterator> iters;
  iters.reserve(sources.size());
  for (const auto& source : sources) {
    SstIterator it;
    status = source->MakeIterator("", &it);
    if (!status.ok())
      break;
    if (it.Valid())
      iters.push_back(std::move(it));
  }
  OutBuffer buffer(out);
  uint64_t offset = 8;
  std::vector<IndexEntry> index;
  size_t count = 0;
  while (status.ok()) {
    const std::string* min_key = nullptr;
    for (const SstIterator& it : iters) {
      if (it.Valid() && (min_key == nullptr || it.key() < *min_key))
        min_key = &it.key();
    }
    if (min_key == nullptr)
      break;
    std::string key = *min_key;
    int winner = -1;
    for (size_t i = 0; i < iters.size(); ++i) {
      if (iters[i].Valid() && iters[i].key() == key)
        winner = static_cast<int>(i);
    }
    if (winner >= 0) {
      const bool deleted = iters[static_cast<size_t>(winner)].entry().deleted;
      std::string value;
      if (!deleted)
        value = iters[static_cast<size_t>(winner)].entry().value;
      for (SstIterator& it : iters) {
        if (it.Valid() && it.key() == key)
          it.Next();
      }
      if (!deleted) {
        if (count % kBlockRecords == 0)
          index.push_back(IndexEntry{key, offset});
        MemEntry entry;
        entry.value = std::move(value);
        status = buffer.AppendRecord(key, entry);
        if (!status.ok())
          break;
        offset += 9 + key.size() + entry.value.size();
        ++count;
      }
    }
  }
  if (status.ok())
    status = buffer.Flush();
  if (!status.ok()) {
    ::close(out);
    ::unlink(temp_path.c_str());
    return status;
  }
  return FinishTable(out, index, offset, final_path, temp_path);
}

}  // namespace tideline
