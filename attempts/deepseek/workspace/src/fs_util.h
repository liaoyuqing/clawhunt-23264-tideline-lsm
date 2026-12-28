// Small POSIX helpers shared by the storage layers.
#pragma once

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>

#include <filesystem>
#include <string>

#include "tideline/tideline.h"

namespace tideline {

inline Status ErrnoStatus(const std::string& what, int err) {
  return Status::IOError(what + ": " + std::strerror(err));
}

inline Status WriteAll(int fd, const void* data, size_t length) {
  const uint8_t* cursor = static_cast<const uint8_t*>(data);
  size_t remaining = length;
  while (remaining > 0) {
    ssize_t written = ::write(fd, cursor, remaining);
    if (written < 0) {
      if (errno == EINTR)
        continue;
      return ErrnoStatus("write", errno);
    }
    if (written == 0)
      return Status::IOError("write returned zero");
    cursor += written;
    remaining -= static_cast<size_t>(written);
  }
  return Status::OK();
}

inline bool ReadAllAt(int fd, uint64_t offset, size_t length, void* out) {
  uint8_t* cursor = static_cast<uint8_t*>(out);
  size_t remaining = length;
  while (remaining > 0) {
    ssize_t got = ::pread(fd, cursor, remaining, static_cast<off_t>(offset));
    if (got < 0) {
      if (errno == EINTR)
        continue;
      return false;
    }
    if (got == 0)
      return false;
    cursor += got;
    offset += static_cast<uint64_t>(got);
    remaining -= static_cast<size_t>(got);
  }
  return true;
}

inline Status FsyncFd(int fd) {
  while (::fsync(fd) != 0) {
    if (errno == EINTR)
      continue;
    return ErrnoStatus("fsync", errno);
  }
  return Status::OK();
}

inline Status FsyncDir(const std::string& dir) {
  int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY);
  if (fd < 0)
    return ErrnoStatus("open dir " + dir, errno);
  Status status = FsyncFd(fd);
  ::close(fd);
  return status;
}

inline Status RenameFileDurable(const std::string& final_path, const std::string& temp_path) {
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

inline Status WriteFileDurable(const std::string& final_path, const std::string& temp_path,
                               const std::string& contents) {
  int fd = ::open(temp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0)
    return ErrnoStatus("open " + temp_path, errno);
  Status status = WriteAll(fd, contents.data(), contents.size());
  if (status.ok())
    status = FsyncFd(fd);
  ::close(fd);
  if (!status.ok()) {
    ::unlink(temp_path.c_str());
    return status;
  }
  return RenameFileDurable(final_path, temp_path);
}

}  // namespace tideline
