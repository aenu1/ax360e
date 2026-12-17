/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 aX360e. All rights reserved.                                *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 * 游戏内的金手指窗口(桌面版的 ImGui 界面):内存搜索、写入、锁定。
 * 安卓走 Java 界面(xe_cheat_jni.cpp),两边共用 xenia/cheat_engine。
 */

#ifndef XENIA_APP_CHEAT_DIALOG_H_
#define XENIA_APP_CHEAT_DIALOG_H_

#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "xenia/cheat_engine.h"
#include "xenia/ui/imgui_dialog.h"

namespace xe {
namespace app {

class EmulatorWindow;

class CheatDialog final : public ui::ImGuiDialog {
 public:
  CheatDialog(ui::ImGuiDrawer* imgui_drawer,
              EmulatorWindow& emulator_window);
  ~CheatDialog() override;

  // 默认不让手柄接管:窗口开着的时候游戏照常收到手柄输入,可以边玩边看数值。
  // 只有手柄的玩家可以在窗口里勾上,用手柄导航这个窗口。
  bool WantsGamepadNav() const override { return gamepad_nav_; }

  // 打开时把"金手指"页切到前台(自动测试用)。
  void SelectCheatsTab() { select_cheats_tab_ = true; }

 protected:
  void OnDraw(ImGuiIO& io) override;

 private:
  // 搜索在工作线程上做(全内存搜索要几百毫秒),免得把界面卡住。
  void StartSearch(bool first);
  void FinishSearch();
  void SetStatus(std::string text, bool error = false);
  // 把搜索结果里的一个地址加进金手指表(默认启用 + 锁定)。
  void AddCheatFromResult(uint32_t address);
  // 编辑区的表单内容是否有效。
  bool ReadCheatForm(cheat::CheatEntry* out_entry) const;
  void LoadCheatForm(const cheat::CheatEntry& entry);

  void DrawSearchTab(const cheat::ScanState& state);
  void DrawCheatsTab();

  EmulatorWindow& emulator_window_;
  cheat::CheatEngine* engine_ = nullptr;

  bool gamepad_nav_ = false;
  // 窗口打开后是否已经跟引擎里现有的搜索会话对齐过类型/对齐。
  bool synced_session_ = false;
  // 下一帧把"金手指"页切到前台(从搜索结果加了条目时用)。
  bool select_cheats_tab_ = false;
  int last_op_ = int(cheat::CompareOp::kEqual);

  // ---- 搜索页 ----
  int type_index_ = int(cheat::ValueType::kU32);
  int op_index_ = int(cheat::CompareOp::kEqual);
  bool aligned_ = true;
  bool hex_ = false;
  char value_text_[64] = {};
  char value2_text_[64] = {};
  char range_begin_text_[32] = {};
  char range_end_text_[32] = {};
  std::string status_;
  bool status_error_ = false;
  std::thread search_thread_;
  std::atomic<bool> search_running_{false};
  std::atomic<int> search_status_{int(cheat::ScanStatus::kOk)};
  int page_ = 0;
  static constexpr int kPageSize = 200;

  // ---- 金手指页 ----
  char cheat_name_[128] = {};
  char cheat_address_[32] = {};
  char cheat_value_[64] = {};
  int cheat_type_index_ = int(cheat::ValueType::kU32);
  bool cheat_enabled_ = true;
  bool cheat_frozen_ = true;
  bool editing_ = false;
  cheat::CheatEntry edit_target_{};
  bool confirm_remove_all_ = false;
  // 每一行数值输入框的缓冲,以及它当初填进去的原始值(条目在别处改了值就重填)。
  std::map<uint32_t, std::array<char, 64>> row_value_texts_;
  std::map<uint32_t, uint64_t> row_value_sources_;
};

}  // namespace app
}  // namespace xe

#endif  // XENIA_APP_CHEAT_DIALOG_H_
