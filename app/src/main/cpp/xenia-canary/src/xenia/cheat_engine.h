/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 aX360e. All rights reserved.                                *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 * 金手指引擎:运行中的游戏内存搜索、写入、锁定,以及按游戏保存的金手指表。
 * 平台无关,Windows 的 ImGui 对话框和 Android 的 JNI/Java 界面都走这一套。
 */

#ifndef XENIA_CHEAT_ENGINE_H_
#define XENIA_CHEAT_ENGINE_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace xe {

class BaseHeap;
class Emulator;
class Memory;

namespace cheat {

// guest 地址空间的末尾(开区间),默认搜索范围的上界。
constexpr uint64_t kGuestSpaceEnd = 0x100000000ull;

// 数值类型。guest 内存是大端,接口对外一律给"原生数值"或原始位。
enum class ValueType : uint8_t {
  kU8 = 0,
  kU16,
  kU32,
  kU64,
  kF32,
  kF64,
};
constexpr int kValueTypeCount = 6;

// 比较方式。kUnknown 只用于首次搜索(未知初始值):范围内所有候选都算结果。
enum class CompareOp : uint8_t {
  kEqual = 0,
  kNotEqual,
  kGreater,
  kGreaterEqual,
  kLess,
  kLessEqual,
  kBetween,
  kChanged,
  kUnchanged,
  kIncreased,
  kDecreased,
  kUnknown,
};
constexpr int kCompareOpCount = 12;

enum class ScanStatus : uint8_t {
  kOk = 0,
  kNoTitle,      // 没有运行中的游戏
  kNoSearch,     // 还没有做首次搜索
  kBadParam,     // 参数不合法(类型不符、数值解析失败、范围为空……)
  kNeedHistory,  // 没有保存上次的值,做不了 变化/增大/减小
};

uint32_t ValueTypeSize(ValueType type);
const char* ValueTypeName(ValueType type);
// 把 "u8"/"f32" 这类名字解析成类型,不认识返回 false。
bool ValueTypeFromName(const std::string_view name, ValueType* out_type);

// 把用户输入解析成原始位。整数支持负数与 0x 前缀;浮点按十进制解析,
// 带 0x 前缀时当作 IEEE 位模式。超出类型宽度返回 false。
bool ParseValue(ValueType type, const std::string_view text, uint64_t* out_value);
// hex = 按原始位的十六进制显示;否则整数按有符号十进制、浮点按最短可回转形式。
std::string FormatValue(ValueType type, uint64_t value, bool hex);

struct ScanRequest {
  ValueType type = ValueType::kU32;
  CompareOp op = CompareOp::kEqual;
  bool aligned = true;       // 候选地址按类型大小对齐
  uint64_t value = 0;        // 原始位
  uint64_t value2 = 0;       // kBetween 的上界
  uint32_t range_begin = 0;  // [range_begin, range_end);两者皆 0 = 默认范围
  uint32_t range_end = 0;
};

struct ScanState {
  bool active = false;
  ValueType type = ValueType::kU32;
  bool aligned = true;
  uint64_t count = 0;     // 当前结果数
  bool listable = false;  // 结果数不超过上限,可以列出来
  bool history = false;   // 之后可以用 变化/增大/减小
  double elapsed_ms = 0;  // 上次搜索耗时
};

struct ResultItem {
  uint32_t address = 0;
  uint64_t value = 0;  // 现在的值(readable 时有效)
  bool readable = false;  // 该地址现在还读得到
  uint64_t previous = 0;  // 上次搜索当时的值(列表模式才有)
  bool has_previous = false;
};

struct CheatEntry {
  uint32_t id = 0;  // 引擎分配,表内唯一
  std::string name;
  uint32_t address = 0;
  ValueType type = ValueType::kU32;
  uint64_t value = 0;  // 要写入的原始位
  bool enabled = false;
  bool frozen = false;  // 锁定:持续回写;否则只在启用/改值时写一次
  // 以下两项由 GetCheats 填充,设置时忽略。
  uint64_t current = 0;        // 该地址现在的值
  bool current_readable = false;
  // 内部:已启用但还没写成功(地址所在页还没提交),等写成功为止。
  bool pending = false;
};

// 一次搜索会话。对外是透明的,放在头文件里只是为了让 .cc 里的辅助函数能用。
struct ScanSession {
  struct Range {
    uint32_t begin;
    uint32_t end;
  };

  bool active = false;
  ValueType type = ValueType::kU32;
  bool aligned = true;
  uint32_t align = 4;  // 候选地址步长(对齐时 = 类型大小,否则 1)
  uint64_t range_begin = 0;  // [range_begin, range_end),end 可以是 2^32
  uint64_t range_end = kGuestSpaceEnd;
  // 首次搜索时按页表拍下的可读范围(升序,已裁到搜索范围内)。
  std::vector<Range> ranges;
  // ranges[i] 之前的槽位数,大小 ranges.size() + 1。
  std::vector<uint64_t> range_slots;
  uint64_t slot_count = 0;

  bool list_mode = false;  // 结果足够少,用地址表保存
  std::vector<uint32_t> addresses;
  std::vector<uint64_t> values;  // addresses[i] 上次搜索时的值

  // 全范围模式(结果太多):
  bool filtered = false;         // false = 所有槽位都是候选
  std::vector<uint64_t> bitmap;  // 按槽位的候选位图
  std::vector<uint64_t> slot_values;  // 范围很小时各槽位上次的值

  bool history = false;  // 做得了 变化/增大/减小
  uint64_t count = 0;
  double elapsed_ms = 0;

  // 各槽位上次的值:列表模式按结果序号(values),全范围模式按槽位号
  // (slot_values)。没有历史时为空。
  const uint64_t* previous_values() const {
    return history ? (list_mode ? values.data() : slot_values.data())
                   : nullptr;
  }
};

class CheatEngine {
 public:
  // 结果数不超过这个值才能列出;超过时只报数量,继续搜索缩小范围即可。
  static constexpr uint64_t kMaxListedResults = 1000000;

  CheatEngine(Emulator* emulator, const std::filesystem::path& storage_root);
  ~CheatEngine();

  CheatEngine(const CheatEngine&) = delete;
  CheatEngine& operator=(const CheatEngine&) = delete;

  // 当前游戏(0 = 没有游戏在运行)。
  uint32_t title_id() const { return title_id_.load(std::memory_order_acquire); }
  // 引擎为之加载了金手指表的游戏名;没有游戏在运行时为空。
  std::string GetTitleName();
  // 金手指表的存盘目录(不保证已经创建)。
  std::filesystem::path cheat_directory() const {
    return storage_root_ / "cheats";
  }

  // 告知引擎游戏换了。任何线程、任何锁上下文下都可以调:这里只记一笔,
  // 真正的保存/载入延后到回写线程或下一次界面调用。
  void NotifyTitle(uint32_t title_id, const std::string& title_name);

  // ---- 搜索。FirstSearch 丢弃旧会话重新开始;NextSearch 在现有结果里筛。----
  ScanStatus FirstSearch(const ScanRequest& request);
  ScanStatus NextSearch(CompareOp op, uint64_t value, uint64_t value2);
  void ResetSearch();
  ScanState GetScanState();
  // 取结果列表的一段,并读出各地址当前的值。
  std::vector<ResultItem> GetResults(uint64_t offset, size_t count);

  // ---- 直接读写 guest 内存 ----
  bool ReadValue(uint32_t address, ValueType type, uint64_t* out_value);
  bool WriteValue(uint32_t address, ValueType type, uint64_t value);
  bool ReadBytes(uint32_t address, void* out_data, uint32_t size);
  bool WriteBytes(uint32_t address, const void* data, uint32_t size);

  // ---- 金手指表。任何改动都会写盘。----
  std::vector<CheatEntry> GetCheats();
  // entry.id 由引擎分配;已启用的条目会尽快写入一次。
  std::optional<CheatEntry> AddCheat(const CheatEntry& entry);
  bool UpdateCheat(const CheatEntry& entry);
  bool RemoveCheat(uint32_t id);
  void RemoveAllCheats();
  bool SetCheatEnabled(uint32_t id, bool enabled);
  bool SetCheatFrozen(uint32_t id, bool frozen);
  // 已启用的条目会立刻写入新值。
  bool SetCheatValue(uint32_t id, uint64_t value);
  // 不管是否启用,立刻往内存写一次。
  bool WriteCheatNow(uint32_t id);

  // ---- 内部辅助:调用方必须持有全局临界区。放在 public 只是为了让
  // cheat_engine.cc 里的自由函数能用。----
  // 该地址所在页能否由宿主线程直接读。
  static bool IsReadableLocked(BaseHeap* heap, uint32_t address);
  // 从 address 起连续可读的长度,最多到 limit;0 表示 address 本身不可读。
  static uint32_t ReadableRunLocked(BaseHeap* heap, uint32_t address,
                                    uint32_t limit);
  static bool LoadValueLocked(Memory* memory, uint32_t address, uint32_t size,
                              uint64_t* out_value);

 private:
  // scan_mutex_ 已持有。
  bool BeginSession(const ScanRequest& request, Memory* memory);
  ScanStatus RunSearchLocked(const ScanRequest& request, Memory* memory);
  void ResetSearchLocked();

  // cheats_mutex_ 已持有。
  CheatEntry* FindCheatLocked(uint32_t id);
  void WriteEntryNowLocked(const CheatEntry& entry);
  bool SaveToFileLocked(const std::filesystem::path& path);
  bool LoadFromFileLocked(const std::filesystem::path& path);
  std::filesystem::path CheatFilePath(uint32_t title_id) const;
  void SyncTitleLocked();

  void TickLoop();
  void RunSelfTest();

  Emulator* emulator_ = nullptr;
  std::filesystem::path storage_root_;

  std::thread tick_thread_;
  std::thread self_test_thread_;
  bool self_test_armed_ = false;
  std::atomic<bool> quit_{false};
  std::atomic<uint32_t> title_id_{0};

  // NotifyTitle 只碰这三个;SyncTitleLocked 取走它们。这把锁绝不与别的
  // 引擎锁嵌套着拿(通知方可能持有全局临界区)。
  std::mutex notify_mutex_;
  bool notify_pending_ = false;
  uint32_t wanted_title_id_ = 0;
  std::string wanted_title_name_;

  std::mutex scan_mutex_;
  ScanSession session_;

  std::mutex cheats_mutex_;
  std::string title_name_;
  uint32_t title_id_internal_ = 0;
  uint32_t next_cheat_id_ = 1;
  std::vector<CheatEntry> cheats_;
};

}  // namespace cheat
}  // namespace xe

#endif  // XENIA_CHEAT_ENGINE_H_
