/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/base/byte_stream.h"

#include <cstring>

#include "xenia/base/assert.h"
#include "xenia/base/logging.h"
#include "xenia/base/platform.h"

#if XE_PLATFORM_WIN32
#include <io.h>
static int xe_stream_pwrite(int fd, const void* buf, unsigned int len,
                            long long off) {
  // MSVC has no pwrite; emulate with an explicit seek, restoring the fd
  // position afterwards so the stdio layer keeps writing sequentially.
  long long saved = _telli64(fd);
  if (_lseeki64(fd, off, SEEK_SET) < 0) {
    return -1;
  }
  int written = _write(fd, buf, len);
  _lseeki64(fd, saved, SEEK_SET);
  return written;
}
#define XE_PWRITE(fd, buf, len, off) \
  xe_stream_pwrite(fd, buf, unsigned(len), long long(off))
#else
#include <unistd.h>
#define XE_PWRITE(fd, buf, len, off) \
  pwrite(fd, buf, len, off)
#endif

namespace xe {

// File backend: buffered sequential savestate writer. See the
// header comment for why mmap-backed saving is pathologically slow on
// nearly-full flash filesystems.
constexpr size_t kFileStreamFlushThreshold = 8 * 1024 * 1024;

std::unique_ptr<ByteStream> ByteStream::OpenFileWriter(
    const std::filesystem::path& path) {
  std::FILE* file = std::fopen(path.string().c_str(), "wb+");
  if (!file) {
    return nullptr;
  }
  auto stream = std::unique_ptr<ByteStream>(new ByteStream(nullptr, 0));
  stream->file_ = file;
  stream->fd_ = fileno(file);
  return stream;
}

ByteStream::~ByteStream() {
  if (file_) {
    std::fclose(file_);
  }
}

void ByteStream::FlushFile() {
  if (!file_ || fbuf_.empty()) {
    return;
  }
  size_t written = std::fwrite(fbuf_.data(), 1, fbuf_.size(), file_);
  if (written != fbuf_.size()) {
    XELOGE("ByteStream file mode: short write {} of {}", written,
           fbuf_.size());
  }
  flushed_ += fbuf_.size();
  fbuf_.clear();
}

uint64_t ByteStream::FinishFile() {
  if (!file_) {
    return 0;
  }
  FlushFile();
  std::fflush(file_);
#if XE_PLATFORM_WIN32
  _chsize_s(fd_, long long(max_offset_));
#else
  if (ftruncate(fd_, off_t(max_offset_)) != 0) {
    XELOGW("ByteStream file mode: ftruncate to {} failed", max_offset_);
  }
#endif
  return max_offset_;
}

void ByteStream::Advance(size_t num_bytes) {
  assert_true(!file_);
  assert_true(offset_ + num_bytes <= data_length_);
  offset_ += num_bytes;
}

void ByteStream::Read(uint8_t* buf, size_t len) {
  assert_true(!file_);
  assert_true(offset_ + len <= data_length_);
  std::memcpy(buf, data_ + offset_, len);
  Advance(len);
}

ByteStream::ByteStream(uint8_t* data, size_t data_length, size_t offset)
    : data_(data), data_length_(data_length), offset_(offset) {}

void ByteStream::Write(const uint8_t* buf, size_t len) {
  if (file_) {
    // Buffered sequential file backend.
    const uint64_t buf_end = flushed_ + fbuf_.size();
    if (offset_ == buf_end) {
      // Sequential append (the hot path).
      fbuf_.insert(fbuf_.end(), buf, buf + len);
    } else if (offset_ >= flushed_ && offset_ <= buf_end) {
      // Overwrite/extend inside the pending buffer (placeholder fixups,
      // skipped-object rollback).
      size_t in_buf = size_t(offset_ - flushed_);
      if (in_buf + len > fbuf_.size()) {
        fbuf_.resize(in_buf + len);
      }
      std::memcpy(fbuf_.data() + in_buf, buf, len);
    } else {
      // Patching data that was already flushed to the file: pwrite it in
      // place. The pending buffer is untouched (the caller sets_offset back
      // to the append position afterwards).
      std::fflush(file_);
      int written = XE_PWRITE(fd_, buf, int(len), off_t(offset_));
      if (written != int(len)) {
        XELOGE("ByteStream file mode: pwrite of {} bytes at {} failed", len,
               offset_);
      }
    }
    offset_ += len;
    if (uint64_t(offset_) > max_offset_) {
      max_offset_ = offset_;
    }
    if (fbuf_.size() >= kFileStreamFlushThreshold) {
      FlushFile();
    }
    return;
  }
  assert_true(offset_ + len <= data_length_);
  std::memcpy(data_ + offset_, buf, len);
  Advance(len);
}

template <>
std::string ByteStream::Read() {
  std::string str;
  uint32_t len = Read<uint32_t>();
  str.resize(len);
  Read(reinterpret_cast<uint8_t*>(&str[0]), len);
  return str;
}

template <>
std::u16string ByteStream::Read() {
  std::u16string str;
  size_t len = Read<uint32_t>();
  str.resize(len);
  Read(reinterpret_cast<uint8_t*>(&str[0]), len * 2);
  return str;
}

}  // namespace xe
