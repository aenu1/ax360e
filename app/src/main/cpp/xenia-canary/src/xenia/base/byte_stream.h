/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_BASE_BYTE_STREAM_H_
#define XENIA_BASE_BYTE_STREAM_H_

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "xenia/base/filesystem.h"

namespace xe {

// ByteStream has an optional buffered-sequential-file backend
// (OpenFileWriter), used by savestate saving. Writing a savestate through a
// giant mmap window (2GiB reservation over a fresh file) is pathologically
// slow on nearly-full flash filesystems: every guest page written takes a
// page fault that forces the block allocator to find and map a fresh cluster
// (~0.8MB/s observed on a 96%-full f2fs partition), while sequential buffered
// write() on the same storage sustains ~1GB/s. The file backend keeps an
// in-memory buffer and flushes it sequentially, falling back to pwrite() for
// the rare back-patches savestates perform (placeholder count fixups /
// skipped-object rollback).
class ByteStream {
 public:
  ByteStream(uint8_t* data, size_t data_length, size_t offset = 0);
  ~ByteStream();

  // Opens path in buffered file-write mode ("wb+"). All Write() calls go
  // through a sequential flush; set_offset may be moved back to patch
  // already-written regions. data() returns nullptr in this mode.
  static std::unique_ptr<ByteStream> OpenFileWriter(
      const std::filesystem::path& path);

  // File mode only: flush the buffer, truncate to the final size and return
  // it (0 on failure / memory mode).
  uint64_t FinishFile();

  bool is_file_mode() const { return file_ != nullptr; }

  void Advance(size_t num_bytes);
  void Read(uint8_t* buf, size_t len);
  void Write(const uint8_t* buf, size_t len);

  void Read(void* buf, size_t len) {
    return Read(reinterpret_cast<uint8_t*>(buf), len);
  }
  void Write(const void* buf, size_t len) {
    return Write(reinterpret_cast<const uint8_t*>(buf), len);
  }

  const uint8_t* data() const { return data_; }
  uint8_t* data() { return data_; }
  size_t data_length() const { return data_length_; }

  size_t offset() const { return offset_; }
  void set_offset(size_t offset) { offset_ = offset; }

  template <typename T>
  T Read() {
    T data;
    Read(reinterpret_cast<uint8_t*>(&data), sizeof(T));

    return data;
  }

  template <typename T>
  void Write(T data) {
    Write(reinterpret_cast<uint8_t*>(&data), sizeof(T));
  }

  void Write(const std::string_view str) {
    Write(uint32_t(str.length()));
    Write(str.data(), str.length() * sizeof(char));
  }

  // Explicit std::string overload. Without it, Write(some_std_string) binds to
  // the greedy template Write<T> below (an exact match) and dumps the raw
  // sizeof(std::string) object bytes - including a meaningless heap pointer -
  // instead of the length-prefixed form that Read<std::string>() expects. That
  // desynchronizes the savestate byte stream. A non-template overload is an
  // exact match and is preferred over the template, so this restores the
  // intended length-prefixed serialization for every Write(std::string) call.
  void Write(const std::string& str) { Write(std::string_view(str)); }

  void Write(const std::u16string_view str) {
    Write(uint32_t(str.length()));
    Write(str.data(), str.length() * sizeof(char16_t));
  }

  // See the std::string overload above - same greedy-template pitfall.
  void Write(const std::u16string& str) { Write(std::u16string_view(str)); }

 private:
  // Memory (mmap) backend.
  uint8_t* data_ = nullptr;
  size_t data_length_ = 0;
  // Buffered sequential file backend (OpenFileWriter).
  std::FILE* file_ = nullptr;
  int fd_ = -1;
  uint64_t flushed_ = 0;      // bytes already handed to fwrite
  uint64_t max_offset_ = 0;   // highest byte position ever written
  std::vector<uint8_t> fbuf_;  // pending bytes, covering [flushed_, ...)

  size_t offset_ = 0;

  void FlushFile();
};

template <>
std::string ByteStream::Read();

template <>
std::u16string ByteStream::Read();

}  // namespace xe

#endif  // XENIA_BASE_BYTE_STREAM_H_
