/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 aX360e. All rights reserved.                                *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 * 金手指引擎实现。见 cheat_engine.h。
 *
 * 访问 guest 内存的规矩(所有读写都遵守,否则宿主线程会缺页崩溃):
 *  - 先看页表:页必须已提交且可读。GPU 缓存着的物理内存页会被改成宿主只读/不可访问,
 *    页表不反映这个,所以还要问 PhysicalHeap::GetAccessWatches。
 *  - 页表的查看和随后的访存必须在同一段全局临界区里完成,中间不能有页被释放的窗口。
 *  - 持锁时间要短:扫描按 256KB 一段,每段单独拿锁。
 *  - 写之前:物理内存先走 TriggerCallbacks(等同 guest 自己写,GPU 缓存失效),
 *    只读页先放开写保护。
 */

#include "xenia/cheat_engine.h"

#include <algorithm>
#include <bit>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string_view>

#include "third_party/fmt/include/fmt/format.h"
#include "third_party/tomlplusplus/include/toml++/toml.hpp"
#include "xenia/base/byte_order.h"
#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/math.h"
#include "xenia/base/memory.h"
#include "xenia/base/string_util.h"
#include "xenia/base/threading.h"
#include "xenia/emulator.h"
#include "xenia/memory.h"

// 零页是否被保护成不可访问(memory.cc 里的 cvar,自测用它推算预期结果)。
DECLARE_bool(protect_zero);

// 自测:游戏启动 N 秒后在系统堆上开一块缓冲,把搜索/读写/锁定/存盘各跑一遍,
// 结果写进日志("cheat_test: ..."),不开界面也能回归。
DEFINE_uint32(cheat_test, 0,
              "Run the cheat engine self-test this many seconds after a title "
              "launches (0 = off).",
              "Debug");

namespace xe {
namespace cheat {

namespace {

// 参与扫描的各堆的首地址。不含 0x7F000000 的 GPU writeback/XPS 区,也不含物理
// 内存的父堆(同一块物理内存会在下面各视图里再出现一次)。
constexpr uint32_t kHeapBases[] = {
    0x00000000, 0x40000000, 0x80000000, 0x90000000,
    0xA0000000, 0xC0000000, 0xE0000000};
// 默认范围跳过 guest 线程栈(xenia 把线程栈放在 0x70000000-0x7F000000,见
// XThread::AllocateStack):栈上只有局部副本,搜到了也没法用。
constexpr uint32_t kStackRangeBegin = 0x70000000;
constexpr uint32_t kStackRangeEnd = 0x7F000000;
// 每次持全局锁扫描的地址跨度。
constexpr uint32_t kScanPiece = 256 * 1024;
// 列表模式每批重查的地址数。
constexpr size_t kListBatch = 256;

uint64_t ValueMask(ValueType type) {
  const uint32_t size = ValueTypeSize(type);
  return size == 8 ? ~uint64_t(0) : (uint64_t(1) << (size * 8)) - 1;
}

// 内存里按大端存的一个值 → 低位上的原始位。
template <typename T>
inline uint64_t LoadRaw(const uint8_t* p) {
  T raw;
  std::memcpy(&raw, p, sizeof(T));
  return uint64_t(xe::byte_swap(raw));
}

// 按类型做有序比较:-1 / 0 / 1;有 NaN 参与时返回 2(比不了)。
int CompareOrdered(ValueType type, uint64_t a, uint64_t b) {
  auto compare = [](auto x, auto y) { return x < y ? -1 : (x > y ? 1 : 0); };
  switch (type) {
    case ValueType::kU8:
      return compare(int8_t(a), int8_t(b));
    case ValueType::kU16:
      return compare(int16_t(a), int16_t(b));
    case ValueType::kU32:
      return compare(int32_t(a), int32_t(b));
    case ValueType::kU64:
      return compare(int64_t(a), int64_t(b));
    case ValueType::kF32: {
      const uint32_t ua = uint32_t(a), ub = uint32_t(b);
      float fa, fb;
      std::memcpy(&fa, &ua, sizeof(fa));
      std::memcpy(&fb, &ub, sizeof(fb));
      if (std::isnan(fa) || std::isnan(fb)) {
        return 2;
      }
      return compare(fa, fb);
    }
    case ValueType::kF64: {
      double da, db;
      std::memcpy(&da, &a, sizeof(da));
      std::memcpy(&db, &b, sizeof(db));
      if (std::isnan(da) || std::isnan(db)) {
        return 2;
      }
      return compare(da, db);
    }
  }
  return 2;
}

// 本次搜索的比较条件。cur 是当前值,prev 是上次搜索时的值,都是原始位。
struct Matcher {
  CompareOp op;
  ValueType type;
  uint64_t value;
  uint64_t value2;

  bool NeedsHistory() const {
    return op == CompareOp::kChanged || op == CompareOp::kUnchanged ||
           op == CompareOp::kIncreased || op == CompareOp::kDecreased;
  }

  bool operator()(uint64_t cur, uint64_t prev) const {
    switch (op) {
      case CompareOp::kEqual:
        return cur == value;
      case CompareOp::kNotEqual:
        return cur != value;
      case CompareOp::kGreater:
        return CompareOrdered(type, cur, value) > 0;
      case CompareOp::kGreaterEqual:
        return CompareOrdered(type, cur, value) >= 0;
      case CompareOp::kLess:
        return CompareOrdered(type, cur, value) < 0;
      case CompareOp::kLessEqual:
        return CompareOrdered(type, cur, value) <= 0;
      case CompareOp::kBetween:
        return CompareOrdered(type, cur, value) >= 0 &&
               CompareOrdered(type, cur, value2) <= 0;
      case CompareOp::kChanged:
        return cur != prev;
      case CompareOp::kUnchanged:
        return cur == prev;
      case CompareOp::kIncreased:
        return CompareOrdered(type, cur, prev) > 0;
      case CompareOp::kDecreased:
        return CompareOrdered(type, cur, prev) < 0;
      case CompareOp::kUnknown:
        return true;
    }
    return false;
  }
};

// 遍历会话里的全部槽位(全范围模式),对每个候选调用
// visit(address, slot, value)。每 kScanPiece 拿一次全局锁。
template <typename Visit>
void ForEachSlot(Memory* memory, const ScanSession& s, Visit&& visit) {
  const uint32_t size = ValueTypeSize(s.type);
  const uint32_t stride = s.align;
  for (uint32_t base : kHeapBases) {
    BaseHeap* heap = memory->LookupHeap(base);
    if (!heap) {
      continue;
    }
    const uint32_t heap_base = heap->heap_base();
    const uint32_t shift = heap->page_size_shift();
    const uint64_t heap_end = uint64_t(heap_base) + heap->heap_size();
    const auto& table = heap->page_table();
    for (uint64_t piece64 = heap_base; piece64 < heap_end;
         piece64 += kScanPiece) {
      const uint32_t piece = uint32_t(piece64);
      const uint32_t piece_end =
          uint32_t(std::min<uint64_t>(piece64 + kScanPiece, heap_end));
      if (piece_end <= s.range_begin || piece >= s.range_end) {
        continue;
      }
      // 不持锁先扫一眼页表:整块都没提交就不用抢全局锁。页表只会在
      // "提交/未提交"之间变,看错了下面持锁的那一遍还会纠正。
      const uint32_t first_page = (piece - heap_base) >> shift;
      const uint32_t last_page = (piece_end - 1 - heap_base) >> shift;
      bool any_committed = false;
      for (uint32_t page = first_page; page <= last_page; ++page) {
        if (table[page].state & kMemoryAllocationCommit) {
          any_committed = true;
          break;
        }
      }
      if (!any_committed) {
        continue;
      }

      auto global_lock = xe::global_critical_region::Acquire();
      uint32_t granularity = heap->page_size();
      if (heap->heap_type() == HeapType::kGuestPhysical) {
        // 物理堆的宿主保护以系统页为单位变化,要按系统页检查。
        granularity = std::min(granularity, uint32_t(xe::memory::page_size()));
      }
      uint32_t at = piece;
      while (at < piece_end) {
        const uint32_t run =
            CheatEngine::ReadableRunLocked(heap, at, piece_end);
        if (run == 0) {
          at = (at / granularity + 1) * granularity;
          continue;
        }
        const uint32_t run_end = at + run;

        // 只扫首次搜索时拍下的范围里的部分。
        uint64_t begin = std::max<uint64_t>(at, s.range_begin);
        auto range = std::upper_bound(
            s.ranges.begin(), s.ranges.end(), begin,
            [](uint64_t value, const ScanSession::Range& r) {
              return value < r.begin;
            });
        if (range != s.ranges.begin() && begin < std::prev(range)->end) {
          --range;
        } else {
          // begin 不在任何范围里:跳到它后面第一个范围的开头。
          if (range == s.ranges.end()) {
            // 后面的堆里也不会再有范围了。
            return;
          }
          begin = range->begin;
        }
        if (begin < run_end) {
          uint64_t end = std::min<uint64_t>(run_end, range->end);
          // 值的末尾可以伸到这一块之后,只要那边也可读。
          if (run_end == piece_end && range->end > piece_end) {
            end = std::min<uint64_t>(
                piece_end + CheatEngine::ReadableRunLocked(
                                 heap, piece_end, piece_end + size - 1),
                range->end);
          }
          if (end >= begin + size) {
            const uint64_t count = (end - begin - size) / stride + 1;
            const uint64_t slot =
                s.range_slots[size_t(range - s.ranges.begin())] +
                (begin - range->begin) / stride;
            const uint8_t* p =
                memory->TranslateVirtual<const uint8_t*>(uint32_t(begin));
            auto scan = [&](auto tagged) {
              using T = decltype(tagged);
              const uint8_t* q = p;
              for (uint64_t i = 0; i < count; ++i, q += stride) {
                visit(uint32_t(begin + i * stride), slot + i, LoadRaw<T>(q));
              }
            };
            switch (size) {
              case 1:
                scan(uint8_t{});
                break;
              case 2:
                scan(uint16_t{});
                break;
              case 4:
                scan(uint32_t{});
                break;
              default:
                scan(uint64_t{});
                break;
            }
          }
        }
        at = run_end;
      }
    }
  }
}

// 列表模式:只重查上次留下的地址,命中的交给 out(address, 0, value)。
template <typename Collect>
void ForEachListed(Memory* memory, const ScanSession& s,
                   const Matcher& matcher, Collect& out) {
  const uint32_t size = ValueTypeSize(s.type);
  uint64_t values[kListBatch];
  bool readable[kListBatch];
  size_t i = 0;
  while (i < s.addresses.size()) {
    const size_t n = std::min(kListBatch, s.addresses.size() - i);
    {
      auto global_lock = xe::global_critical_region::Acquire();
      for (size_t j = 0; j < n; ++j) {
        readable[j] = CheatEngine::LoadValueLocked(memory, s.addresses[i + j],
                                                   size, &values[j]);
      }
    }
    for (size_t j = 0; j < n; ++j) {
      // 页已经没了的地址直接丢掉。slot 传结果序号,配合 previous_values()。
      if (readable[j] && matcher(values[j], s.values[i + j])) {
        out(s.addresses[i + j], i + j, values[j]);
      }
    }
    i += n;
  }
}

// 搜索第一遍:收集命中地址(最多收集到上限 + 1 条,用来发现溢出)。
struct Collector {
  const ScanSession& s;
  const Matcher& matcher;
  const uint64_t* previous_values;  // 各槽位上次的值;没有历史时为空
  uint64_t count = 0;
  std::vector<uint32_t> addresses;
  std::vector<uint64_t> values;

  void operator()(uint32_t address, uint64_t slot, uint64_t current) {
    if (s.filtered &&
        !(s.bitmap[size_t(slot >> 6)] & (uint64_t(1) << (slot & 63)))) {
      return;
    }
    const uint64_t previous = previous_values ? previous_values[size_t(slot)] : 0;
    if (!matcher(current, previous)) {
      return;
    }
    ++count;
    if (count <= CheatEngine::kMaxListedResults) {
      addresses.push_back(address);
      values.push_back(current);
    }
  }
};

// 搜索第二遍(结果太多时):把命中位记进新位图。
struct BitmapCollector {
  const ScanSession& s;
  const Matcher& matcher;
  const uint64_t* previous_values;
  std::vector<uint64_t>& bitmap;

  void operator()(uint32_t, uint64_t slot, uint64_t current) {
    if (s.filtered &&
        !(s.bitmap[size_t(slot >> 6)] & (uint64_t(1) << (slot & 63)))) {
      return;
    }
    const uint64_t previous = previous_values ? previous_values[size_t(slot)] : 0;
    if (matcher(current, previous)) {
      bitmap[size_t(slot >> 6)] |= uint64_t(1) << (slot & 63);
    }
  }
};

// 未知初始值 + 范围足够小:记下每个槽位现在的值。
struct Snapshotter {
  std::vector<uint64_t>& values;

  void operator()(uint32_t, uint64_t slot, uint64_t current) {
    values[size_t(slot)] = current;
  }
};

// 调用方持锁。[address, address + size) 是否整体可读。
bool IsRangeReadableLocked(Memory* memory, uint32_t address, uint32_t size) {
  BaseHeap* heap = memory->LookupHeap(address);
  if (!heap) {
    return false;
  }
  uint32_t at = address;
  while (at < address + size) {
    const uint32_t run =
        CheatEngine::ReadableRunLocked(heap, at, address + size);
    if (run == 0) {
      return false;
    }
    at += run;
  }
  return true;
}

}  // namespace

uint32_t ValueTypeSize(ValueType type) {
  switch (type) {
    case ValueType::kU8:
      return 1;
    case ValueType::kU16:
      return 2;
    case ValueType::kU32:
    case ValueType::kF32:
      return 4;
    case ValueType::kU64:
    case ValueType::kF64:
      return 8;
  }
  return 4;
}

const char* ValueTypeName(ValueType type) {
  switch (type) {
    case ValueType::kU8:
      return "u8";
    case ValueType::kU16:
      return "u16";
    case ValueType::kU32:
      return "u32";
    case ValueType::kU64:
      return "u64";
    case ValueType::kF32:
      return "f32";
    case ValueType::kF64:
      return "f64";
  }
  return "u32";
}

bool ValueTypeFromName(const std::string_view name, ValueType* out_type) {
  if (!out_type) {
    return false;
  }
  for (int i = 0; i < kValueTypeCount; ++i) {
    const auto type = ValueType(i);
    if (name == ValueTypeName(type)) {
      *out_type = type;
      return true;
    }
  }
  return false;
}

bool ParseValue(ValueType type, const std::string_view text,
                uint64_t* out_value) {
  if (!out_value) {
    return false;
  }
  const std::string trimmed = string_util::trim(std::string(text));
  if (trimmed.empty()) {
    return false;
  }
  const uint64_t mask = ValueMask(type);
  const uint32_t bits = ValueTypeSize(type) * 8;

  std::string body = trimmed;
  bool negative = false;
  if (body.front() == '-') {
    negative = true;
    body.erase(body.begin());
  } else if (body.front() == '+') {
    body.erase(body.begin());
  }
  if (body.empty()) {
    return false;
  }
  int base = 10;
  if (body.size() > 2 && body[0] == '0' && (body[1] == 'x' || body[1] == 'X')) {
    base = 16;
    body.erase(0, 2);
  }
  const bool is_float = type == ValueType::kF32 || type == ValueType::kF64;

  if (is_float && base == 10) {
    const char* first = trimmed.c_str();
    char* last = nullptr;
    uint64_t raw = 0;
    errno = 0;
    if (type == ValueType::kF32) {
      const float f = std::strtof(first, &last);
      uint32_t float_bits;
      std::memcpy(&float_bits, &f, sizeof(float_bits));
      raw = float_bits;
    } else {
      const double d = std::strtod(first, &last);
      std::memcpy(&raw, &d, sizeof(raw));
    }
    // 要求整串都是数字。
    if (last != first + trimmed.size() || errno == ERANGE) {
      return false;
    }
    *out_value = raw & mask;
    return true;
  }

  // 整数,或按 IEEE 位模式给出的浮点。
  uint64_t value = 0;
  const auto [ptr, error] =
      std::from_chars(body.data(), body.data() + body.size(), value, base);
  if (error != std::errc() || ptr != body.data() + body.size()) {
    return false;
  }
  // 负数最小到 -2^(bits-1),正数最大到 2^bits - 1。
  const uint64_t limit =
      negative ? (uint64_t(1) << (bits - 1)) : (uint64_t(1) << bits) - 1;
  if (value > limit) {
    return false;
  }
  if (negative) {
    value = (uint64_t(0) - value) & mask;
  }
  *out_value = value & mask;
  return true;
}

std::string FormatValue(ValueType type, uint64_t value, bool hex) {
  value &= ValueMask(type);
  if (hex) {
    return fmt::format("0x{:0{}X}", value, ValueTypeSize(type) * 2);
  }
  switch (type) {
    case ValueType::kU8:
      return fmt::format("{}", int8_t(value));
    case ValueType::kU16:
      return fmt::format("{}", int16_t(value));
    case ValueType::kU32:
      return fmt::format("{}", int32_t(value));
    case ValueType::kU64:
      return fmt::format("{}", int64_t(value));
    case ValueType::kF32: {
      const uint32_t float_bits = uint32_t(value);
      float f;
      std::memcpy(&f, &float_bits, sizeof(f));
      return fmt::format("{}", f);
    }
    case ValueType::kF64: {
      double d;
      std::memcpy(&d, &value, sizeof(d));
      return fmt::format("{}", d);
    }
  }
  return {};
}

// ---------------------------------------------------------------------------
// 持全局锁的内存辅助
// ---------------------------------------------------------------------------

bool CheatEngine::IsReadableLocked(BaseHeap* heap, uint32_t address) {
  const auto& table = heap->page_table();
  const uint32_t page =
      (address - heap->heap_base()) >> heap->page_size_shift();
  if (page >= table.size()) {
    return false;
  }
  const PageEntry& entry = table[page];
  if (!(entry.state & kMemoryAllocationCommit) ||
      !(entry.current_protect & kMemoryProtectRead)) {
    return false;
  }
  // GPU 在这一系统页上挂了读回调:宿主页是 no-access,直接读会缺页。
  return heap->heap_type() != HeapType::kGuestPhysical ||
         !(static_cast<const PhysicalHeap*>(heap)->GetAccessWatches(address) &
           2u);
}

uint32_t CheatEngine::ReadableRunLocked(BaseHeap* heap, uint32_t address,
                                        uint32_t limit) {
  if (!IsReadableLocked(heap, address)) {
    return 0;
  }
  uint32_t granularity = heap->page_size();
  if (heap->heap_type() == HeapType::kGuestPhysical) {
    granularity = std::min(granularity, uint32_t(xe::memory::page_size()));
  }
  uint32_t end = (address / granularity + 1) * granularity;
  if (end > limit) {
    return limit - address;
  }
  while (end < limit && IsReadableLocked(heap, end)) {
    end += granularity;
  }
  return std::min(end, limit) - address;
}

bool CheatEngine::LoadValueLocked(Memory* memory, uint32_t address,
                                  uint32_t size, uint64_t* out_value) {
  BaseHeap* heap = memory->LookupHeap(address);
  if (!heap || !IsReadableLocked(heap, address) ||
      !IsReadableLocked(heap, address + size - 1)) {
    return false;
  }
  const uint8_t* p = memory->TranslateVirtual<const uint8_t*>(address);
  uint64_t value = 0;
  for (uint32_t i = 0; i < size; ++i) {
    value = (value << 8) | p[i];
  }
  *out_value = value;
  return true;
}

// ---------------------------------------------------------------------------
// 生命周期
// ---------------------------------------------------------------------------
CheatEngine::CheatEngine(Emulator* emulator,
                         const std::filesystem::path& storage_root)
    : emulator_(emulator), storage_root_(storage_root) {
  tick_thread_ = std::thread(&CheatEngine::TickLoop, this);
}

CheatEngine::~CheatEngine() {
  quit_.store(true, std::memory_order_release);
  if (tick_thread_.joinable()) {
    tick_thread_.join();
  }
  if (self_test_thread_.joinable()) {
    self_test_thread_.join();
  }
  std::lock_guard<std::mutex> lock(cheats_mutex_);
  if (title_id_internal_) {
    SaveToFileLocked(CheatFilePath(title_id_internal_));
  }
}

void CheatEngine::NotifyTitle(uint32_t title_id, const std::string& title_name) {
  std::lock_guard<std::mutex> lock(notify_mutex_);
  wanted_title_id_ = title_id;
  wanted_title_name_ = title_name;
  notify_pending_ = true;
}

// cheats_mutex_ 已持有,且调用方没有持全局锁(这里要写文件)。
void CheatEngine::SyncTitleLocked() {
  uint32_t wanted_title = 0;
  std::string wanted_name;
  {
    std::lock_guard<std::mutex> lock(notify_mutex_);
    if (!notify_pending_) {
      return;
    }
    notify_pending_ = false;
    wanted_title = wanted_title_id_;
    wanted_name = std::move(wanted_title_name_);
  }
  if (wanted_title == title_id_internal_) {
    title_name_ = std::move(wanted_name);
    return;
  }
  if (title_id_internal_) {
    SaveToFileLocked(CheatFilePath(title_id_internal_));
  }
  cheats_.clear();
  next_cheat_id_ = 1;
  title_id_internal_ = wanted_title;
  title_name_ = std::move(wanted_name);
  title_id_.store(wanted_title, std::memory_order_release);
  {
    // 游戏换了,内存全变,旧的搜索结果没有意义。
    std::lock_guard<std::mutex> lock(scan_mutex_);
    session_ = ScanSession{};
  }
  if (wanted_title) {
    LoadFromFileLocked(CheatFilePath(wanted_title));
    // 已启用的条目等地址所在的页一提交就写。
    for (CheatEntry& entry : cheats_) {
      entry.pending = entry.enabled;
    }
  }
  XELOGI("cheat: title {:08X}, {} cheat(s)", wanted_title, cheats_.size());

  if (wanted_title && cvars::cheat_test && !self_test_armed_) {
    self_test_armed_ = true;
    self_test_thread_ = std::thread(
        [this]() {
          std::this_thread::sleep_for(std::chrono::seconds(cvars::cheat_test));
          RunSelfTest();
        });
  }
}

// ---------------------------------------------------------------------------
// 搜索
// ---------------------------------------------------------------------------

bool CheatEngine::BeginSession(const ScanRequest& request, Memory* memory) {
  ScanSession& s = session_;
  s = ScanSession{};
  s.active = true;
  s.type = request.type;
  s.aligned = request.aligned;
  s.align = request.aligned ? ValueTypeSize(request.type) : 1;
  s.range_begin = request.range_begin;
  // range_end == 0 表示整个地址空间。
  s.range_end = request.range_end ? uint64_t(request.range_end)
                                  : kGuestSpaceEnd;
  if (s.range_begin >= s.range_end || s.range_end > kGuestSpaceEnd) {
    s = ScanSession{};
    return false;
  }
  const bool default_range = request.range_begin == 0 && request.range_end == 0;

  std::vector<ScanSession::Range>& ranges = s.ranges;
  {
    auto global_lock = xe::global_critical_region::Acquire();
    for (uint32_t base : kHeapBases) {
      BaseHeap* heap = memory->LookupHeap(base);
      if (!heap) {
        continue;
      }
      const uint32_t heap_base = heap->heap_base();
      const uint32_t shift = heap->page_size_shift();
      const uint32_t page_size = heap->page_size();
      const bool physical = heap->heap_type() == HeapType::kGuestPhysical;
      const uint64_t low = std::max<uint64_t>(heap_base, s.range_begin);
      const uint64_t high = std::min<uint64_t>(
          uint64_t(heap_base) + heap->heap_size(), s.range_end);
      if (low >= high) {
        continue;
      }
      const auto& table = heap->page_table();
      const uint32_t first_page = uint32_t(low - heap_base) >> shift;
      const uint32_t end_page = uint32_t(high - 1 - heap_base) >> shift;
      for (uint32_t page = first_page; page <= end_page; ++page) {
        const uint64_t page_begin =
            uint64_t(heap_base) + (uint64_t(page) << shift);
        const uint64_t page_end = page_begin + page_size;
        bool readable =
            (table[page].state & kMemoryAllocationCommit) &&
            (table[page].current_protect & kMemoryProtectRead) &&
            !(physical &&
              (static_cast<const PhysicalHeap*>(heap)->GetAccessWatches(
                   uint32_t(page_begin)) &
               2u));
        if (default_range && page_end > kStackRangeBegin &&
            page_begin < kStackRangeEnd) {
          readable = false;
        }
        if (!readable) {
          continue;
        }
        const uint32_t begin = uint32_t(std::max(page_begin, low));
        const uint32_t end = uint32_t(std::min(page_end, high));
        if (!ranges.empty() && ranges.back().end == begin) {
          ranges.back().end = end;
        } else {
          ranges.push_back({begin, end});
        }
      }
    }
  }

  uint64_t total_slots = 0;
  s.range_slots.reserve(ranges.size() + 1);
  s.range_slots.push_back(0);
  for (const ScanSession::Range& range : ranges) {
    total_slots += (uint64_t(range.end) - range.begin) / s.align;
    s.range_slots.push_back(total_slots);
  }
  s.slot_count = total_slots;
  return true;
}

// scan_mutex_ 已持有。做一遍比较,把结果存成地址表或位图。
ScanStatus CheatEngine::RunSearchLocked(const ScanRequest& request,
                                         Memory* memory) {
  ScanSession& s = session_;
  const Matcher matcher{request.op, request.type, request.value,
                        request.value2};
  const auto start = std::chrono::steady_clock::now();

  Collector collector{s, matcher, s.previous_values()};
  if (s.list_mode) {
    ForEachListed(memory, s, matcher, collector);
  } else {
    ForEachSlot(memory, s, collector);
  }
  s.elapsed_ms = std::chrono::duration<double, std::milli>(
                     std::chrono::steady_clock::now() - start)
                     .count();

  if (collector.count <= kMaxListedResults) {
    s.addresses = std::move(collector.addresses);
    s.values = std::move(collector.values);
    s.list_mode = true;
    s.history = true;
    s.filtered = false;
    s.bitmap.clear();
    s.bitmap.shrink_to_fit();
    s.slot_values.clear();
    s.slot_values.shrink_to_fit();
    s.count = collector.count;
    return ScanStatus::kOk;
  }

  // 结果太多列不出来:再扫一遍,把命中位记进位图。
  std::vector<uint64_t> bitmap(size_t((s.slot_count + 63) / 64), 0);
  BitmapCollector bitmap_collector{s, matcher, s.previous_values(), bitmap};
  ForEachSlot(memory, s, bitmap_collector);
  uint64_t total = 0;
  for (uint64_t word : bitmap) {
    total += uint64_t(std::popcount(word));
  }
  s.bitmap = std::move(bitmap);
  s.filtered = true;
  s.list_mode = false;
  s.history = false;
  s.slot_values.clear();
  s.slot_values.shrink_to_fit();
  s.addresses.clear();
  s.addresses.shrink_to_fit();
  s.values.clear();
  s.values.shrink_to_fit();
  s.count = total;
  return ScanStatus::kOk;
}

ScanStatus CheatEngine::FirstSearch(const ScanRequest& request) {
  std::lock_guard<std::mutex> lock(scan_mutex_);
  Memory* memory = emulator_->memory();
  if (!title_id_.load(std::memory_order_acquire) || !memory) {
    return ScanStatus::kNoTitle;
  }
  if (int(request.type) < 0 || int(request.type) >= kValueTypeCount ||
      int(request.op) < 0 || int(request.op) > int(CompareOp::kUnknown)) {
    return ScanStatus::kBadParam;
  }
  if (!BeginSession(request, memory)) {
    return ScanStatus::kBadParam;
  }
  if (request.op == CompareOp::kUnknown) {
    // 未知初始值:所有槽位都算候选。范围小的话记下当前值,之后就能比较变化;
    // 范围太大存不下,只能先用数值条件缩小范围。
    ScanSession& s = session_;
    s.count = s.slot_count;
    if (s.slot_count <= kMaxListedResults) {
      s.slot_values.assign(size_t(s.slot_count), 0);
      Snapshotter snapshotter{s.slot_values};
      ForEachSlot(memory, s, snapshotter);
      s.history = true;
    }
    return ScanStatus::kOk;
  }
  return RunSearchLocked(request, memory);
}

ScanStatus CheatEngine::NextSearch(CompareOp op, uint64_t value,
                                   uint64_t value2) {
  std::lock_guard<std::mutex> lock(scan_mutex_);
  Memory* memory = emulator_->memory();
  if (!title_id_.load(std::memory_order_acquire) || !memory) {
    return ScanStatus::kNoTitle;
  }
  if (!session_.active) {
    return ScanStatus::kNoSearch;
  }
  if (int(op) < 0 || int(op) >= int(CompareOp::kUnknown)) {
    return ScanStatus::kBadParam;
  }
  if (Matcher{op, session_.type, value, value2}.NeedsHistory() &&
      !session_.history) {
    return ScanStatus::kNeedHistory;
  }
  ScanRequest request;
  request.type = session_.type;
  request.op = op;
  request.aligned = session_.aligned;
  request.value = value;
  request.value2 = value2;
  request.range_begin = session_.range_begin;
  request.range_end = session_.range_end;
  return RunSearchLocked(request, memory);
}

void CheatEngine::ResetSearch() {
  std::lock_guard<std::mutex> lock(scan_mutex_);
  ResetSearchLocked();
}

void CheatEngine::ResetSearchLocked() { session_ = ScanSession{}; }

ScanState CheatEngine::GetScanState() {
  std::lock_guard<std::mutex> lock(scan_mutex_);
  ScanState state;
  state.active = session_.active;
  state.type = session_.type;
  state.aligned = session_.aligned;
  state.count = session_.count;
  state.listable = session_.list_mode;
  state.history = session_.history;
  state.elapsed_ms = session_.elapsed_ms;
  return state;
}

std::vector<ResultItem> CheatEngine::GetResults(uint64_t offset,
                                                size_t count) {
  std::vector<ResultItem> items;
  std::lock_guard<std::mutex> lock(scan_mutex_);
  Memory* memory = emulator_->memory();
  const ScanSession& s = session_;
  if (!s.list_mode || !memory || offset >= s.addresses.size()) {
    return items;
  }
  const uint64_t end64 =
      std::min<uint64_t>(offset + count, s.addresses.size());
  const size_t begin = size_t(offset), end = size_t(end64);
  const uint32_t size = ValueTypeSize(s.type);
  items.reserve(end - begin);
  auto global_lock = xe::global_critical_region::Acquire();
  for (size_t i = begin; i < end; ++i) {
    ResultItem item;
    item.address = s.addresses[i];
    item.previous = s.values[i];
    item.has_previous = true;
    item.readable =
        LoadValueLocked(memory, item.address, size, &item.value);
    items.push_back(item);
  }
  return items;
}

// ---------------------------------------------------------------------------
// 直接读写
// ---------------------------------------------------------------------------

bool CheatEngine::ReadValue(uint32_t address, ValueType type,
                            uint64_t* out_value) {
  Memory* memory = emulator_->memory();
  if (!memory || !out_value) {
    return false;
  }
  auto global_lock = xe::global_critical_region::Acquire();
  return LoadValueLocked(memory, address, ValueTypeSize(type), out_value);
}

bool CheatEngine::WriteValue(uint32_t address, ValueType type,
                             uint64_t value) {
  uint8_t bytes[8];
  const uint32_t size = ValueTypeSize(type);
  for (uint32_t i = 0; i < size; ++i) {
    bytes[7 - i] = uint8_t(value >> (i * 8));
  }
  return WriteBytes(address, bytes + 8 - size, size);
}

bool CheatEngine::ReadBytes(uint32_t address, void* out_data, uint32_t size) {
  Memory* memory = emulator_->memory();
  if (!memory || !out_data || !size ||
      uint64_t(address) + size > kGuestSpaceEnd) {
    return false;
  }
  auto global_lock = xe::global_critical_region::Acquire();
  if (!IsRangeReadableLocked(memory, address, size)) {
    return false;
  }
  std::memcpy(out_data, memory->TranslateVirtual<const uint8_t*>(address),
              size);
  return true;
}

bool CheatEngine::WriteBytes(uint32_t address, const void* data,
                             uint32_t size) {
  Memory* memory = emulator_->memory();
  if (!memory || !data || !size ||
      uint64_t(address) + size > kGuestSpaceEnd) {
    return false;
  }
  BaseHeap* heap = memory->LookupHeap(address);
  if (!heap) {
    return false;
  }
  const uint32_t shift = heap->page_size_shift();
  const uint32_t first_page = (address - heap->heap_base()) >> shift;
  const uint32_t last_page = (address + size - 1 - heap->heap_base()) >> shift;
  auto global_lock = xe::global_critical_region::Acquire();
  const bool physical = heap->heap_type() == HeapType::kGuestPhysical;

  for (int attempt = 0;; ++attempt) {
    const auto& table = heap->page_table();
    if (last_page >= table.size()) {
      return false;
    }
    for (uint32_t page = first_page; page <= last_page; ++page) {
      if (!(table[page].state & kMemoryAllocationCommit)) {
        return false;
      }
    }
    // GPU 正盯着这几页(宿主侧只读/不可访问):照 guest 写入的路径走一遍,
    // 让 GPU 缓存失效并解除保护。TriggerCallbacks 返回时全局锁已被它放开。
    bool watched = false;
    if (physical) {
      const auto* physical_heap = static_cast<const PhysicalHeap*>(heap);
      watched = physical_heap->GetAccessWatches(address) != 0 ||
                physical_heap->GetAccessWatches(address + size - 1) != 0;
    }
    if (!watched) {
      break;
    }
    if (attempt >= 4) {
      return false;
    }
    memory->TriggerPhysicalMemoryCallbacks(std::move(global_lock), address,
                                           size, true, false);
    global_lock = xe::global_critical_region::Acquire();
  }

  // 只读页(只读数据段很常见)先放开写保护,页表随之更新。
  // 完全不可访问的页(页间的保护页之类)不动它:那种地址多半是填错了。
  const uint32_t page_size = heap->page_size();
  for (uint32_t page = first_page; page <= last_page; ++page) {
    const uint32_t protect = heap->page_table()[page].current_protect;
    if (!(protect & kMemoryProtectRead)) {
      return false;
    }
    if (!IsWritableProtect(protect)) {
      const uint32_t page_address =
          heap->heap_base() + (uint32_t(page) << shift);
      const uint32_t new_protect =
          (protect & ~kMemoryProtectWriteCombine) | kMemoryProtectRead |
          kMemoryProtectWrite;
      if (!heap->Protect(page_address, page_size, new_protect)) {
        return false;
      }
    }
  }
  std::memcpy(memory->TranslateVirtual<uint8_t*>(address), data, size);
  return true;
}

// ---------------------------------------------------------------------------
// 金手指表
// ---------------------------------------------------------------------------

CheatEntry* CheatEngine::FindCheatLocked(uint32_t id) {
  for (CheatEntry& entry : cheats_) {
    if (entry.id == id) {
      return &entry;
    }
  }
  return nullptr;
}

// cheats_mutex_ 已持有。立刻写一次;非锁定条目写成功后就不必再写。
void CheatEngine::WriteEntryNowLocked(const CheatEntry& entry) {
  if (WriteValue(entry.address, entry.type, entry.value) && !entry.frozen) {
    CheatEntry* live = FindCheatLocked(entry.id);
    if (live && !live->frozen) {
      live->pending = false;
    }
  }
}

std::vector<CheatEntry> CheatEngine::GetCheats() {
  std::vector<CheatEntry> entries;
  std::lock_guard<std::mutex> lock(cheats_mutex_);
  SyncTitleLocked();
  entries = cheats_;
  if (!entries.empty()) {
    auto global_lock = xe::global_critical_region::Acquire();
    for (CheatEntry& entry : entries) {
      entry.current_readable = LoadValueLocked(
          emulator_->memory(), entry.address, ValueTypeSize(entry.type),
          &entry.current);
    }
  }
  return entries;
}

std::string CheatEngine::GetTitleName() {
  std::lock_guard<std::mutex> lock(cheats_mutex_);
  SyncTitleLocked();
  return title_id_internal_ ? title_name_ : std::string();
}

std::optional<CheatEntry> CheatEngine::AddCheat(const CheatEntry& entry) {
  std::lock_guard<std::mutex> lock(cheats_mutex_);
  SyncTitleLocked();
  if (!title_id_internal_ || int(entry.type) < 0 ||
      int(entry.type) >= kValueTypeCount) {
    return std::nullopt;
  }
  CheatEntry added = entry;
  added.id = next_cheat_id_++;
  added.pending = added.enabled;
  added.current = 0;
  added.current_readable = false;
  cheats_.push_back(added);
  if (added.enabled) {
    WriteEntryNowLocked(added);
  }
  SaveToFileLocked(CheatFilePath(title_id_internal_));
  return added;
}

bool CheatEngine::UpdateCheat(const CheatEntry& entry) {
  std::lock_guard<std::mutex> lock(cheats_mutex_);
  SyncTitleLocked();
  if (int(entry.type) < 0 || int(entry.type) >= kValueTypeCount) {
    return false;
  }
  CheatEntry* live = FindCheatLocked(entry.id);
  if (!live) {
    return false;
  }
  const uint32_t id = live->id;
  CheatEntry updated = entry;
  updated.id = id;
  updated.pending = updated.enabled;
  *live = std::move(updated);
  if (live->enabled) {
    WriteEntryNowLocked(*live);
  }
  SaveToFileLocked(CheatFilePath(title_id_internal_));
  return true;
}

bool CheatEngine::RemoveCheat(uint32_t id) {
  std::lock_guard<std::mutex> lock(cheats_mutex_);
  SyncTitleLocked();
  const auto it =
      std::find_if(cheats_.begin(), cheats_.end(),
                   [id](const CheatEntry& entry) { return entry.id == id; });
  if (it == cheats_.end()) {
    return false;
  }
  cheats_.erase(it);
  SaveToFileLocked(CheatFilePath(title_id_internal_));
  return true;
}

void CheatEngine::RemoveAllCheats() {
  std::lock_guard<std::mutex> lock(cheats_mutex_);
  SyncTitleLocked();
  cheats_.clear();
  SaveToFileLocked(CheatFilePath(title_id_internal_));
}

bool CheatEngine::SetCheatEnabled(uint32_t id, bool enabled) {
  std::lock_guard<std::mutex> lock(cheats_mutex_);
  SyncTitleLocked();
  CheatEntry* live = FindCheatLocked(id);
  if (!live) {
    return false;
  }
  live->enabled = enabled;
  live->pending = enabled;
  if (enabled) {
    WriteEntryNowLocked(*live);
  }
  SaveToFileLocked(CheatFilePath(title_id_internal_));
  return true;
}

bool CheatEngine::SetCheatFrozen(uint32_t id, bool frozen) {
  std::lock_guard<std::mutex> lock(cheats_mutex_);
  SyncTitleLocked();
  CheatEntry* live = FindCheatLocked(id);
  if (!live) {
    return false;
  }
  live->frozen = frozen;
  live->pending = live->enabled;
  if (live->enabled) {
    WriteEntryNowLocked(*live);
  }
  SaveToFileLocked(CheatFilePath(title_id_internal_));
  return true;
}

bool CheatEngine::SetCheatValue(uint32_t id, uint64_t value) {
  std::lock_guard<std::mutex> lock(cheats_mutex_);
  SyncTitleLocked();
  CheatEntry* live = FindCheatLocked(id);
  if (!live) {
    return false;
  }
  live->value = value & ValueMask(live->type);
  if (live->enabled) {
    live->pending = true;
    WriteEntryNowLocked(*live);
  }
  SaveToFileLocked(CheatFilePath(title_id_internal_));
  return true;
}

bool CheatEngine::WriteCheatNow(uint32_t id) {
  std::lock_guard<std::mutex> lock(cheats_mutex_);
  SyncTitleLocked();
  const CheatEntry* live = FindCheatLocked(id);
  if (!live) {
    return false;
  }
  return WriteValue(live->address, live->type, live->value);
}

// ---------------------------------------------------------------------------
// 存盘:<storage root>/cheats/<title id>.toml
// ---------------------------------------------------------------------------

std::filesystem::path CheatEngine::CheatFilePath(uint32_t title_id) const {
  return storage_root_ / "cheats" / fmt::format("{:08X}.toml", title_id);
}

bool CheatEngine::SaveToFileLocked(const std::filesystem::path& path) {
  std::error_code error;
  // 没有条目就不留文件(已有的删掉):目录里只有真正存了金手指的游戏。
  if (cheats_.empty()) {
    std::filesystem::remove(path, error);
    return true;
  }
  toml::table root;
  root.insert("title_name", title_name_);
  root.insert("format", 1);
  toml::array array;
  for (const CheatEntry& entry : cheats_) {
    toml::table table;
    table.insert("name", entry.name);
    table.insert("address", int64_t(entry.address));
    table.insert("type", std::string(ValueTypeName(entry.type)));
    // 原始位按有符号存(toml 没有无符号整数),读回来再转回去。
    table.insert("value", int64_t(entry.value));
    table.insert("enabled", entry.enabled);
    table.insert("frozen", entry.frozen);
    array.push_back(std::move(table));
  }
  root.insert("cheat", std::move(array));

  // 先写临时文件再改名,免得写到一半出事把表弄坏。
  std::filesystem::create_directories(path.parent_path(), error);
  std::filesystem::path temp_path = path;
  temp_path += ".tmp";
  {
    std::ofstream out(temp_path, std::ofstream::trunc | std::ofstream::binary);
    if (!out.is_open()) {
      return false;
    }
    out << root;
    out.flush();
    if (!out) {
      return false;
    }
  }
  std::filesystem::rename(temp_path, path, error);
  if (error) {
    std::filesystem::remove(temp_path, error);
    return false;
  }
  return true;
}

bool CheatEngine::LoadFromFileLocked(const std::filesystem::path& path) {
  std::error_code error;
  if (!std::filesystem::exists(path, error)) {
    return false;
  }
  std::ifstream in(path, std::ifstream::binary);
  if (!in.is_open()) {
    return false;
  }
  toml::table root;
  try {
    root = toml::parse(in);
  } catch (const toml::parse_error& parse_error) {
    XELOGE("cheat: cannot parse {}: {}", xe::path_to_utf8(path),
           parse_error.what());
    // 坏文件改名留着(方便手动抢救),之后的保存才能正常写新文件。
    std::filesystem::path bad_path = path;
    bad_path += ".bad";
    std::error_code rename_error;
    std::filesystem::remove(bad_path, rename_error);
    std::filesystem::rename(path, bad_path, rename_error);
    return false;
  }
  const toml::array* array = root.get_as<toml::array>("cheat");
  if (!array) {
    return true;
  }
  for (const auto& node : *array) {
    const toml::table* table = node.as_table();
    if (!table) {
      continue;
    }
    CheatEntry entry;
    entry.id = next_cheat_id_++;
    if (const auto name = table->get_as<std::string>("name")) {
      entry.name = name->get();
    }
    if (const auto address = table->get_as<int64_t>("address")) {
      if (address->get() < 0 || uint64_t(address->get()) >= kGuestSpaceEnd) {
        continue;
      }
      entry.address = uint32_t(address->get());
    }
    if (const auto type_name = table->get_as<std::string>("type")) {
      if (!ValueTypeFromName(type_name->get(), &entry.type)) {
        continue;
      }
    }
    if (const auto value = table->get_as<int64_t>("value")) {
      entry.value = uint64_t(value->get());
    }
    if (const auto enabled = table->get_as<bool>("enabled")) {
      entry.enabled = enabled->get();
    }
    if (const auto frozen = table->get_as<bool>("frozen")) {
      entry.frozen = frozen->get();
    }
    entry.value &= ValueMask(entry.type);
    cheats_.push_back(std::move(entry));
  }
  return true;
}

// ---------------------------------------------------------------------------
// 回写线程
// ---------------------------------------------------------------------------

void CheatEngine::TickLoop() {
  xe::threading::set_name("Cheat Tick");
  std::vector<CheatEntry> work;
  // 有条目要回写时 50ms 一次;没有就放慢到 250ms,省得空转。
  auto period = std::chrono::milliseconds(250);
  while (!quit_.load(std::memory_order_acquire)) {
    // 分小段睡,退出时能及时醒。
    const auto next_tick = std::chrono::steady_clock::now() + period;
    while (!quit_.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < next_tick) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (quit_.load(std::memory_order_acquire)) {
      break;
    }
    work.clear();
    {
      std::lock_guard<std::mutex> lock(cheats_mutex_);
      SyncTitleLocked();
      if (!title_id_internal_) {
        continue;
      }
      for (const CheatEntry& entry : cheats_) {
        if (entry.enabled && (entry.frozen || entry.pending)) {
          work.push_back(entry);
        }
      }
    }
    if (work.empty()) {
      continue;
    }
    period = std::chrono::milliseconds(50);
    // 存档/读档进行中不碰内存(存档时写入会存进半截的值,读档时写进去的
    // 会被随后恢复的数据覆盖)。
    const int phase = Emulator::SavestatePhase();
    if (phase != 0 && phase != 2) {
      continue;
    }
    for (const CheatEntry& entry : work) {
      if (quit_.load(std::memory_order_acquire)) {
        break;
      }
      if (WriteValue(entry.address, entry.type, entry.value) && !entry.frozen) {
        std::lock_guard<std::mutex> lock(cheats_mutex_);
        CheatEntry* live = FindCheatLocked(entry.id);
        if (live && !live->frozen) {
          live->pending = false;
        }
      }
    }
  }
}

// ---------------------------------------------------------------------------
// 自测(--cheat_test=N)
// ---------------------------------------------------------------------------

void CheatEngine::RunSelfTest() {
  xe::threading::set_name("Cheat Test");
  int passed = 0, failed = 0;
  auto check = [&](bool ok, std::string_view what) {
    if (ok) {
      ++passed;
    } else {
      ++failed;
    }
    XELOGI("cheat_test: {} {}", ok ? "ok  " : "FAIL", what);
  };

  Memory* memory = emulator_->memory();
  const uint32_t buffer_size = 0x10000;
  const uint32_t base = memory->SystemHeapAlloc(buffer_size, 0x1000);
  if (!base) {
    XELOGE("cheat_test: cannot allocate the test buffer");
    return;
  }
  memory->Zero(base, buffer_size);
  // 测试只动自己加的条目(名字以 cheat_test 开头),不碰这个游戏原有的金手指表。
  const uint32_t test_title = title_id_.load();
  const size_t own_cheat_count = test_title ? GetCheats().size() : 0;

  ScanRequest request;
  auto search = [&](ValueType type, CompareOp op, bool aligned, uint64_t value,
                    uint64_t value2, uint32_t begin, uint32_t end) {
    request = ScanRequest{};
    request.type = type;
    request.op = op;
    request.aligned = aligned;
    request.value = value;
    request.value2 = value2;
    request.range_begin = begin;
    request.range_end = end;
    const ScanStatus status = FirstSearch(request);
    check(status == ScanStatus::kOk,
          fmt::format("first search (type {}) status ok", int(type)));
    return GetScanState();
  };
  auto search_all = [&](ValueType type, CompareOp op, bool aligned,
                        uint64_t value, uint64_t value2 = 0) {
    return search(type, op, aligned, value, value2, base, base + buffer_size);
  };
  auto next = [&](CompareOp op) {
    const ScanStatus status = NextSearch(op, 0, 0);
    check(status == ScanStatus::kOk,
          fmt::format("next search (op {}) status ok", int(op)));
    return GetScanState();
  };
  auto single_address = [&](ScanState state, uint32_t address,
                            std::string_view what) {
    const std::vector<ResultItem> items = GetResults(0, 16);
    check(state.count == 1 && state.listable && items.size() == 1 &&
              items[0].address == address && items[0].readable,
          what);
  };
  // 唯一结果的值;结果不是恰好一个时返回 false。
  auto only_value = [&](uint64_t expected, std::string_view what) {
    const std::vector<ResultItem> items = GetResults(0, 16);
    const bool ok = items.size() == 1 && items[0].readable &&
                    items[0].value == expected;
    check(ok, what);
    return ok;
  };
  uint64_t read = 0;

  // ---- 读写 + 对齐 ----
  const uint32_t marker_offset = 0x1237;  // 不是 4 的倍数
  const uint64_t marker = 0x13572468;
  check(WriteValue(base + marker_offset, ValueType::kU32, marker),
        "write unaligned u32");
  check(ReadValue(base + marker_offset, ValueType::kU32, &read) &&
            read == marker,
        "read back unaligned u32");
  ScanState state =
      search_all(ValueType::kU32, CompareOp::kEqual, false, marker);
  single_address(state, base + marker_offset,
                 "unaligned search finds exactly the marker");
  only_value(marker, "result value matches");
  state = search_all(ValueType::kU32, CompareOp::kEqual, true, marker);
  check(state.count == 0, "aligned search skips the unaligned marker");

  // ---- 变了 / 没变 ----
  for (int i = 0; i < 300; ++i) {
    WriteValue(base + 0x2000 + uint32_t(i) * 7, ValueType::kU8, 0xA7);
  }
  state = search_all(ValueType::kU8, CompareOp::kEqual, false, 0xA7);
  check(state.count == 300, "byte search finds 300");
  const uint32_t changed_address = base + 0x2000 + 7 * 100;
  WriteValue(changed_address, ValueType::kU8, 0xB8);
  single_address(next(CompareOp::kChanged), changed_address,
                 "changed search finds the modified byte");
  state = search_all(ValueType::kU8, CompareOp::kEqual, false, 0xA7);
  check(state.count == 299, "byte search finds 299 after the change");
  WriteValue(base + 0x2000 + 7 * 5, ValueType::kU8, 0x01);
  state = next(CompareOp::kUnchanged);
  check(state.count == 298, "unchanged search drops the modified byte");

  // ---- 未知初始值(范围小,存得下上次的值) ----
  const uint32_t unknown_begin = base + 0x4000, unknown_end = base + 0x4800;
  auto unknown = [&]() {
    // 每轮都从干净的状态开始(上一轮写过的字节要清掉)。
    WriteValue(base + 0x4100, ValueType::kU8, 0);
    WriteValue(base + 0x4200, ValueType::kU8, 0);
    return search(ValueType::kU8, CompareOp::kUnknown, false, 0, 0,
                  unknown_begin, unknown_end);
  };
  state = unknown();
  check(state.count == 2048 && state.history && !state.listable,
        "unknown initial search keeps every slot with history");
  WriteValue(base + 0x4100, ValueType::kU8, 0x01);  // 0 -> 1
  WriteValue(base + 0x4200, ValueType::kU8, 0xFF);  // 0 -> -1
  single_address(next(CompareOp::kIncreased), base + 0x4100,
                 "increased search");
  state = unknown();
  WriteValue(base + 0x4100, ValueType::kU8, 0x01);
  WriteValue(base + 0x4200, ValueType::kU8, 0xFF);
  single_address(next(CompareOp::kDecreased), base + 0x4200,
                 "decreased search");
  state = unknown();
  WriteValue(base + 0x4100, ValueType::kU8, 0x01);
  state = next(CompareOp::kUnchanged);
  check(state.count == 2047, "unknown initial + unchanged");

  // ---- 各类型 ----
  WriteValue(base + 0x5002, ValueType::kU16, 0xBEEF);
  WriteValue(base + 0x5004, ValueType::kF32, 0x40600000);  // 3.5f
  WriteValue(base + 0x5008, ValueType::kF64, 0xC002000000000000ull);  // -2.25
  WriteValue(base + 0x5010, ValueType::kU64, 0x0123456789ABCDEFull);
  WriteValue(base + 0x5018, ValueType::kU8, 0x5A);
  single_address(search_all(ValueType::kU16, CompareOp::kEqual, true, 0xBEEF),
                 base + 0x5002, "u16 search");
  state = search_all(ValueType::kF32, CompareOp::kEqual, true, 0x40600000);
  single_address(state, base + 0x5004, "f32 search");
  check(FormatValue(ValueType::kF32, 0x40600000, false) == "3.5",
        "f32 formats as 3.5");
  single_address(search_all(ValueType::kF64, CompareOp::kEqual, true,
                            0xC002000000000000ull),
                 base + 0x5008, "f64 search");
  single_address(search_all(ValueType::kU64, CompareOp::kEqual, true,
                            0x0123456789ABCDEFull),
                 base + 0x5010, "u64 search");
  state = search(ValueType::kU8, CompareOp::kBetween, false, 0x50, 0x60,
                 base + 0x5018, base + 0x5019);
  single_address(state, base + 0x5018, "between search");

  // ---- 数值解析/格式化 ----
  check(ParseValue(ValueType::kU32, " -1 ", &read) && read == 0xFFFFFFFFu,
        "parse -1");
  check(ParseValue(ValueType::kU32, "0x10", &read) && read == 16,
        "parse hex");
  check(!ParseValue(ValueType::kU32, "4294967296", &read),
        "reject out-of-range value");
  check(!ParseValue(ValueType::kU8, "-129", &read), "reject underflow");
  check(!ParseValue(ValueType::kU32, "12abc", &read), "reject garbage");
  check(ParseValue(ValueType::kU8, "-1", &read) && read == 0xFF,
        "parse -1 as u8");
  check(ParseValue(ValueType::kF32, "1.5", &read) && read == 0x3FC00000u,
        "parse float");
  check(ParseValue(ValueType::kF32, "0x3F800000", &read) &&
            read == 0x3F800000u,
        "parse float bit pattern");
  check(FormatValue(ValueType::kU32, 0xFFFFFFFFu, false) == "-1" &&
            FormatValue(ValueType::kU32, 0x1234u, true) == "0x00001234",
        "format u32");
  check(FormatValue(ValueType::kF64, 0xC002000000000000ull, false) == "-2.25",
        "format f64");
  check(ParseValue(ValueType::kF32, FormatValue(ValueType::kF32, 0x40490FDBu,
                                                false),
                  &read) &&
            read == 0x40490FDBu,
        "float round trip");
  check(ParseValue(ValueType::kF64,
                  FormatValue(ValueType::kF64, 0x400921FB54442D18ull, false),
                  &read) &&
            read == 0x400921FB54442D18ull,
        "double round trip");

  // ---- 写入的各种情况 ----
  check(WriteValue(base + 0x6001, ValueType::kU32, 0x11223344) &&
            ReadValue(base + 0x6001, ValueType::kU32, &read) &&
            read == 0x11223344,
        "unaligned u32 write/read");
  check(WriteValue(base + 0x6003, ValueType::kU64, 0x0102030405060708ull) &&
            ReadValue(base + 0x6003, ValueType::kU64, &read) &&
            read == 0x0102030405060708ull,
        "unaligned u64 write/read");
  check(ReadValue(0x00000000, ValueType::kU32, &read) == !cvars::protect_zero,
        "zero page access follows protect_zero");
  {
    // 自己开的一页收回提交:引擎必须拒绝访问(宿主内存其实还映射着)。
    BaseHeap* heap = memory->LookupHeap(base);
    auto global_lock = xe::global_critical_region::Acquire();
    heap->Decommit(base + 0x9000, 0x1000);
  }
  check(!ReadValue(base + 0x9000, ValueType::kU32, &read),
        "read of a decommitted page refused");
  check(!WriteValue(base + 0x9000, ValueType::kU32, 1),
        "write to a decommitted page refused");
  check(!ReadValue(0x7FC80000, ValueType::kU32, &read),
        "read outside every heap refused");
  {
    BaseHeap* heap = memory->LookupHeap(base);
    auto global_lock = xe::global_critical_region::Acquire();
    heap->Protect(base + 0x7000, 0x1000, kMemoryProtectRead);
  }
  check(WriteValue(base + 0x7000, ValueType::kU32, 0x0BADF00D),
        "write to a read-only page");
  check(ReadValue(base + 0x7000, ValueType::kU32, &read) &&
            read == 0x0BADF00D,
        "read back after the read-only write");
  {
    BaseHeap* heap = memory->LookupHeap(base);
    auto global_lock = xe::global_critical_region::Acquire();
    heap->Protect(base + 0x7000, 0x1000,
                  kMemoryProtectRead | kMemoryProtectWrite);
  }

  // ---- 物理内存 + GPU 写监视(宿主页被改成只读):写入要照 guest 写入的
  // 路径触发失效回调,再把页放开 ----
  const uint32_t physical_base =
      memory->SystemHeapAlloc(0x1000, 0x1000, kSystemHeapPhysical);
  check(physical_base != 0, "allocate a system physical page");
  if (physical_base) {
    const auto* physical_heap =
        static_cast<const PhysicalHeap*>(memory->LookupHeap(physical_base));
    const uint32_t physical_address =
        physical_heap->GetPhysicalAddress(physical_base);
    memory->EnablePhysicalMemoryAccessCallbacks(physical_address, 0x1000, true,
                                                false);
    const uint32_t watched_address = physical_base + 0x123;
    check(ReadValue(watched_address, ValueType::kU32, &read) && read == 0,
          "read of a GPU-watched physical page");
    check(WriteValue(watched_address, ValueType::kU32, 0x0BADF00D) &&
              ReadValue(watched_address, ValueType::kU32, &read) &&
              read == 0x0BADF00D,
          "write to a GPU-watched physical page");
    state = search(ValueType::kU32, CompareOp::kEqual, false, 0x0BADF00D, 0,
                   physical_base, physical_base + 0x1000);
    single_address(state, watched_address, "search of a physical page");
    {
      auto global_lock = xe::global_critical_region::Acquire();
      memory->TriggerPhysicalMemoryCallbacks(std::move(global_lock),
                                             physical_base, 0x1000, true, true);
    }
    memory->SystemHeapFree(physical_base);
  }

  // ---- 全内存搜索(结果太多 -> 位图) ----
  state = search(ValueType::kU8, CompareOp::kEqual, false, 0xE7, 0, 0, 0);
  check(state.active && state.count >= 1, "full memory search ran");
  check(state.listable || !state.history,
        "full memory search: unlistable results carry no history");
  XELOGI("cheat_test: full memory search: {} results in {:.0f} ms",
         state.count, state.elapsed_ms);
  ResetSearch();

  // ---- 金手指表:锁定 / 一次性 / 开关 ----
  if (test_title) {
    CheatEntry entry;
    entry.name = "cheat_test frozen";
    entry.address = base + 0x8001;
    entry.type = ValueType::kU32;
    entry.value = 0xCAFEBABE;
    entry.enabled = true;
    entry.frozen = true;
    const std::optional<CheatEntry> frozen = AddCheat(entry);
    check(frozen.has_value(), "add a frozen cheat");
    if (frozen) {
      const uint32_t address = frozen->address;
      std::this_thread::sleep_for(std::chrono::milliseconds(400));
      check(ReadValue(address, ValueType::kU32, &read) &&
                read == 0xCAFEBABE,
            "frozen cheat was written");
      WriteValue(address, ValueType::kU32, 0x11111111);  // 游戏改回去了
      std::this_thread::sleep_for(std::chrono::milliseconds(400));
      check(ReadValue(address, ValueType::kU32, &read) &&
                read == 0xCAFEBABE,
            "frozen cheat is re-applied");

      entry.name = "cheat_test once";
      entry.address = base + 0x8010;
      entry.value = 0x22222222;
      entry.frozen = false;
      const std::optional<CheatEntry> once = AddCheat(entry);
      check(once.has_value(), "add a one-shot cheat");
      if (once) {
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        check(ReadValue(once->address, ValueType::kU32, &read) &&
                  read == 0x22222222,
              "one-shot cheat was written");
        WriteValue(once->address, ValueType::kU32, 0x33333333);
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        check(ReadValue(once->address, ValueType::kU32, &read) &&
                  read == 0x33333333,
              "one-shot cheat is not re-applied");
        check(SetCheatValue(once->id, 0x44444444) &&
                  ReadValue(once->address, ValueType::kU32, &read) &&
                  read == 0x44444444,
              "changing the value writes it at once");
        check(SetCheatEnabled(once->id, false), "disable a cheat");
        WriteValue(once->address, ValueType::kU32, 0x55555555);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        check(ReadValue(once->address, ValueType::kU32, &read) &&
                  read == 0x55555555,
              "disabled cheat stays idle");
        check(WriteCheatNow(once->id) &&
                  ReadValue(once->address, ValueType::kU32, &read) &&
                  read == 0x44444444,
              "write-now works on a disabled cheat");
      }
    }

    // ---- 存盘/读盘(用临时文件,不碰真实的表) ----
    const std::filesystem::path path =
        storage_root_ / "cheats" / "cheat_test.tmp.toml";
    std::vector<CheatEntry> before;
    {
      std::lock_guard<std::mutex> lock(cheats_mutex_);
      before = cheats_;
      check(SaveToFileLocked(path), "save cheats to a file");
      cheats_.clear();
      check(LoadFromFileLocked(path) && cheats_.size() == before.size(),
            "load cheats from the file");
      bool same = cheats_.size() == before.size();
      for (size_t i = 0; same && i < cheats_.size(); ++i) {
        const CheatEntry& a = cheats_[i];
        const CheatEntry& b = before[i];
        same = a.name == b.name && a.address == b.address &&
               a.type == b.type && a.value == b.value &&
               a.enabled == b.enabled && a.frozen == b.frozen;
      }
      check(same, "loaded cheats match the saved ones");
      // 读回来的条目把"待写入"标记丢了,照 SyncTitleLocked 那样补上。
      for (CheatEntry& entry : cheats_) {
        entry.pending = entry.enabled;
      }
      std::error_code error;
      std::filesystem::remove(path, error);
    }
    // 读盘后条目的 id 是重新分配的,按名字找出自己的测试条目再删。
    for (const CheatEntry& entry : GetCheats()) {
      if (entry.name.starts_with("cheat_test")) {
        check(RemoveCheat(entry.id), "remove a test cheat");
      }
    }
    check(GetCheats().size() == own_cheat_count,
          "the title's own cheats are untouched");
  }

  memory->SystemHeapFree(base);
  XELOGI("cheat_test: {} passed, {} failed", passed, failed);
  if (failed) {
    XELOGE("cheat_test: FAILED");
  } else {
    XELOGI("cheat_test: ALL PASS");
  }
}

}  // namespace cheat
}  // namespace xe
