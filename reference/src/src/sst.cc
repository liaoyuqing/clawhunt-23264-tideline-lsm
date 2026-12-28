#include "sst.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "fs_util.h"

namespace tideline {
namespace {

constexpr char kSstMagic[8] = {'T', 'L', 'S', 'S', 'T', 'V', '0', '2'};
constexpr char kFooterMagic[8] = {'T', 'L', 'F', 'O', 'O', 'T', '0', '2'};
constexpr size_t kBlockBytes = 4096;
constexpr size_t kReadBufferBytes = 1u << 16;

struct Footer {
  char magic[8];
  uint64_t index_offset;
  uint64_t index_size;
  uint64_t bloom_offset;
  uint64_t bloom_size;
  uint64_t num_entries;
  uint64_t num_blocks;
  uint64_t reserved;
};
static_assert(sizeof(Footer) == 64, "footer layout");

uint64_t SplitMix64(uint64_t x) {
  x += 0x9E3779B97F4A7C15ull;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
  return x ^ (x >> 31);
}

uint64_t HashKey(const std::string& key) {
  uint64_t hash = 1469598103934665603ull;
  for (unsigned char c : key) {
    hash ^= c;
    hash *= 1099511628211ull;
  }
  return hash;
}

void AppendU32(std::string* out, uint32_t value) {
  out->append(reinterpret_cast<const char*>(&value), 4);
}
void AppendU64(std::string* out, uint64_t value) {
  out->append(reinterpret_cast<const char*>(&value), 8);
}

class BufferedRecordReader {
 public:
  BufferedRecordReader(int fd, uint64_t offset, uint64_t end_offset)
      : fd_(fd), file_pos_(offset), end_offset_(end_offset) {}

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
    if (file_pos_ >= end_offset_)
      return false;
    const size_t want =
        std::min<size_t>(buffer_.size(), static_cast<size_t>(end_offset_ - file_pos_));
    ssize_t got = ::pread(fd_, buffer_.data(), want, static_cast<off_t>(file_pos_));
    if (got <= 0)
      return false;
    buffer_pos_ = 0;
    buffer_len_ = static_cast<size_t>(got);
    file_pos_ += static_cast<uint64_t>(got);
    return true;
  }

  int fd_;
  uint64_t file_pos_;
  uint64_t end_offset_;
  std::vector<char> buffer_ = std::vector<char>(kReadBufferBytes);
  size_t buffer_pos_ = 0;
  size_t buffer_len_ = 0;
};

bool ReadRecord(BufferedRecordReader* reader, std::string* key, MemEntry* entry, bool* ok) {
  *ok = true;
  std::string header;
  if (!reader->ReadBytes(4, &header))
    return false;
  uint32_t key_len = 0;
  std::memcpy(&key_len, header.data(), 4);
  if (!reader->ReadBytes(4, &header)) {
    *ok = false;
    return false;
  }
  uint32_t value_len = 0;
  std::memcpy(&value_len, header.data(), 4);
  if (!reader->ReadBytes(8, &header)) {
    *ok = false;
    return false;
  }
  uint64_t seq = 0;
  std::memcpy(&seq, header.data(), 8);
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
  entry->seq = seq;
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
  std::string data;
  std::string index;
  std::vector<IndexEntry> index_entries;
  size_t approx = 0;
  for (const auto& [key, entry] : entries)
    approx += 13 + key.size() + entry.value.size();
  data.reserve(approx);
  size_t block_bytes = 0;
  for (const auto& [key, entry] : entries) {
    if (index_entries.empty() || block_bytes >= kBlockBytes) {
      index_entries.push_back(IndexEntry{key, 8 + data.size()});
      block_bytes = 0;
    }
    AppendU32(&data, static_cast<uint32_t>(key.size()));
    AppendU32(&data, static_cast<uint32_t>(entry.value.size()));
    AppendU64(&data, entry.seq);
    data.push_back(entry.deleted ? 1 : 0);
    data.append(key);
    data.append(entry.value);
    block_bytes += 13 + key.size() + entry.value.size();
  }
  AppendU32(&index, static_cast<uint32_t>(index_entries.size()));
  for (const IndexEntry& item : index_entries) {
    AppendU32(&index, static_cast<uint32_t>(item.first_key.size()));
    index.append(item.first_key);
    AppendU64(&index, item.offset);
  }
  const uint64_t num_entries = entries.size();
  const uint32_t bloom_bits = static_cast<uint32_t>(std::max<uint64_t>(64, num_entries * 10ull));
  const uint32_t bloom_hashes = 7;
  std::vector<uint8_t> bloom((bloom_bits + 7) / 8, 0);
  for (const auto& [key, entry] : entries) {
    (void)entry;
    const uint64_t base = SplitMix64(HashKey(key));
    const uint64_t step = SplitMix64(base + 0x9E3779B97F4A7C15ull) | 1ull;
    for (uint32_t i = 0; i < bloom_hashes; ++i) {
      const uint32_t bit = static_cast<uint32_t>((base + i * step) % bloom_bits);
      bloom[bit >> 3] |= static_cast<uint8_t>(1u << (bit & 7u));
    }
  }
  std::string bloom_bytes;
  AppendU32(&bloom_bytes, bloom_bits);
  AppendU32(&bloom_bytes, bloom_hashes);
  bloom_bytes.append(reinterpret_cast<const char*>(bloom.data()), bloom.size());

  Footer footer{};
  std::memcpy(footer.magic, kFooterMagic, 8);
  footer.index_offset = 8 + data.size();
  footer.index_size = index.size();
  footer.bloom_offset = footer.index_offset + index.size();
  footer.bloom_size = bloom_bytes.size();
  footer.num_entries = num_entries;
  footer.num_blocks = index_entries.size();

  std::string contents;
  contents.reserve(8 + data.size() + index.size() + bloom_bytes.size() + sizeof(Footer));
  contents.append(kSstMagic, 8);
  contents.append(data);
  contents.append(index);
  contents.append(bloom_bytes);
  contents.append(reinterpret_cast<const char*>(&footer), sizeof(Footer));
  return WriteFileDurable(final_path, temp_path, contents);
}

std::shared_ptr<Sst> Sst::Open(const std::string& path) {
  int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0)
    return nullptr;
  struct stat st {};
  if (::fstat(fd, &st) != 0 || st.st_size < 8 + static_cast<off_t>(sizeof(Footer))) {
    ::close(fd);
    return nullptr;
  }
  const uint64_t file_size = static_cast<uint64_t>(st.st_size);
  char magic[8];
  Footer footer{};
  if (!ReadAllAt(fd, 0, 8, magic) || std::memcmp(magic, kSstMagic, 8) != 0 ||
      !ReadAllAt(fd, file_size - sizeof(Footer), sizeof(Footer), &footer) ||
      std::memcmp(footer.magic, kFooterMagic, 8) != 0) {
    ::close(fd);
    return nullptr;
  }
  if (footer.index_offset < 8 || footer.bloom_offset < footer.index_offset ||
      footer.index_offset + footer.index_size > file_size ||
      footer.bloom_offset + footer.bloom_size + sizeof(Footer) != file_size) {
    ::close(fd);
    return nullptr;
  }
  std::string index_raw(footer.index_size, '\0');
  std::string bloom_raw(footer.bloom_size, '\0');
  if ((footer.index_size > 0 &&
       !ReadAllAt(fd, footer.index_offset, footer.index_size, index_raw.data())) ||
      (footer.bloom_size > 0 &&
       !ReadAllAt(fd, footer.bloom_offset, footer.bloom_size, bloom_raw.data()))) {
    ::close(fd);
    return nullptr;
  }
  std::vector<IndexEntry> index;
  size_t pos = 0;
  uint32_t count = 0;
  if (index_raw.size() < 4) {
    ::close(fd);
    return nullptr;
  }
  std::memcpy(&count, index_raw.data(), 4);
  pos = 4;
  index.reserve(count);
  for (uint32_t i = 0; i < count; ++i) {
    if (pos + 4 > index_raw.size()) {
      ::close(fd);
      return nullptr;
    }
    uint32_t key_len = 0;
    std::memcpy(&key_len, index_raw.data() + pos, 4);
    pos += 4;
    if (key_len == 0 || pos + key_len + 8 > index_raw.size()) {
      ::close(fd);
      return nullptr;
    }
    IndexEntry item;
    item.first_key.assign(index_raw.data() + pos, key_len);
    pos += key_len;
    std::memcpy(&item.offset, index_raw.data() + pos, 8);
    pos += 8;
    index.push_back(std::move(item));
  }
  uint32_t bloom_bits = 0;
  uint32_t bloom_hashes = 0;
  std::vector<uint8_t> bloom;
  if (bloom_raw.size() < 8) {
    ::close(fd);
    return nullptr;
  }
  std::memcpy(&bloom_bits, bloom_raw.data(), 4);
  std::memcpy(&bloom_hashes, bloom_raw.data() + 4, 4);
  if (bloom_bits == 0 || bloom_raw.size() != 8 + (bloom_bits + 7) / 8) {
    ::close(fd);
    return nullptr;
  }
  bloom.assign(bloom_raw.begin() + 8, bloom_raw.end());
  return std::shared_ptr<Sst>(new Sst(path, fd, footer.index_offset, std::move(index),
                                      std::move(bloom), bloom_bits, bloom_hashes));
}

bool Sst::BloomMayContain(const std::string& key) const {
  if (bloom_bits_ == 0)
    return true;
  const uint64_t base = SplitMix64(HashKey(key));
  const uint64_t step = SplitMix64(base + 0x9E3779B97F4A7C15ull) | 1ull;
  for (uint32_t i = 0; i < bloom_hashes_; ++i) {
    const uint32_t bit = static_cast<uint32_t>((base + i * step) % bloom_bits_);
    if ((bloom_[bit >> 3] & static_cast<uint8_t>(1u << (bit & 7u))) == 0)
      return false;
  }
  return true;
}

size_t Sst::FindBlock(const std::string& key) const {
  size_t lo = 0;
  size_t hi = index_.size();
  while (lo < hi) {
    const size_t mid = lo + (hi - lo) / 2;
    if (index_[mid].first_key <= key) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  if (lo == 0)
    return index_.size();
  return lo - 1;
}

Status Sst::Get(const std::string& key, MemEntry* out, bool* found) const {
  *found = false;
  if (!BloomMayContain(key))
    return Status::OK();
  const size_t block = FindBlock(key);
  if (block >= index_.size())
    return Status::OK();
  BufferedRecordReader reader(fd_, index_[block].offset, data_end_);
  while (true) {
    std::string record_key;
    MemEntry entry;
    bool ok = true;
    if (!ReadRecord(&reader, &record_key, &entry, &ok)) {
      if (!ok)
        return Status::Corruption("truncated sst " + path_);
      break;
    }
    if (record_key < key)
      continue;
    if (record_key > key)
      break;
    *out = std::move(entry);
    *found = true;
    return Status::OK();
  }
  return Status::OK();
}

Status Sst::ForEach(const std::function<bool(const std::string&, const MemEntry&)>& fn) const {
  BufferedRecordReader reader(fd_, 8, data_end_);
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

Status Sst::ScanPrefix(const std::string& prefix, size_t max_entries,
                       std::vector<std::pair<std::string, MemEntry>>* out, bool* truncated) const {
  out->clear();
  *truncated = false;
  if (index_.empty() || max_entries == 0)
    return Status::OK();
  size_t lo = 0;
  size_t hi = index_.size();
  while (lo < hi) {
    const size_t mid = lo + (hi - lo) / 2;
    if (index_[mid].first_key <= prefix) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  const size_t start_block = lo == 0 ? 0 : lo - 1;
  BufferedRecordReader reader(fd_, index_[start_block].offset, data_end_);
  while (true) {
    std::string record_key;
    MemEntry entry;
    bool ok = true;
    if (!ReadRecord(&reader, &record_key, &entry, &ok)) {
      if (!ok)
        return Status::Corruption("truncated sst " + path_);
      break;
    }
    if (record_key.size() < prefix.size() || record_key.compare(0, prefix.size(), prefix) != 0) {
      if (record_key > prefix)
        break;
      continue;
    }
    out->emplace_back(record_key, std::move(entry));
    if (out->size() >= max_entries) {
      *truncated = true;
      break;
    }
  }
  return Status::OK();
}

}  // namespace tideline
