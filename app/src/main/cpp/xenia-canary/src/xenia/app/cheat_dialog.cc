/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 aX360e. All rights reserved.                                *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 * 游戏内的金手指窗口(桌面版的 ImGui 界面)。见 cheat_dialog.h。
 */

#include "xenia/app/cheat_dialog.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string_view>
#include <thread>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/app/emulator_window.h"
#include "xenia/base/system.h"
#include "xenia/emulator.h"

namespace xe {
namespace app {

namespace {

const char* const kTypeNames[cheat::kValueTypeCount] = {
    "Byte (u8)",      "2 Bytes (u16)", "4 Bytes (u32)", "8 Bytes (u64)",
    "Float (f32)",    "Double (f64)",
};

const char* const kOpNames[cheat::kCompareOpCount] = {
    "Equals",     "Not equal",     "Greater than",  "Greater or equal",
    "Less than",  "Less or equal", "Between",       "Changed",
    "Unchanged",  "Increased",     "Decreased",     "Unknown initial value",
};

// 这次比较要不要填数值。
bool OpNeedsValue(cheat::CompareOp op) {
  switch (op) {
    case cheat::CompareOp::kChanged:
    case cheat::CompareOp::kUnchanged:
    case cheat::CompareOp::kIncreased:
    case cheat::CompareOp::kDecreased:
    case cheat::CompareOp::kUnknown:
      return false;
    default:
      return true;
  }
}

bool OpNeedsSecondValue(cheat::CompareOp op) {
  return op == cheat::CompareOp::kBetween;
}

// 千位分节的数(1,234,567)。
std::string FormatCount(uint64_t count) {
  const std::string digits = fmt::format("{}", count);
  std::string text;
  int until_separator = int(digits.size() % 3);
  if (until_separator == 0) {
    until_separator = 3;
  }
  for (size_t i = 0; i < digits.size(); ++i) {
    if (i > 0 && int(i) == until_separator) {
      text += ',';
      until_separator += 3;
    }
    text += digits[i];
  }
  return text;
}

// 输入框里的十六进制地址(可以带 0x)。
bool ParseHex32(const char* text, uint32_t* out_value) {
  std::string_view body = text;
  const auto is_space = [](char c) { return c == ' ' || c == '\t'; };
  while (!body.empty() && is_space(body.front())) {
    body.remove_prefix(1);
  }
  while (!body.empty() && is_space(body.back())) {
    body.remove_suffix(1);
  }
  if (body.size() > 2 && body[0] == '0' && (body[1] == 'x' || body[1] == 'X')) {
    body.remove_prefix(2);
  }
  if (body.empty()) {
    return false;
  }
  uint64_t value = 0;
  if (!cheat::ParseValue(cheat::ValueType::kU32,
                         fmt::format("0x{}", body), &value)) {
    return false;
  }
  *out_value = uint32_t(value);
  return true;
}

// 往定长输入框缓冲里放一段文字(始终以 0 结尾,超长截断)。
void SetText(char* buffer, size_t capacity, std::string_view text) {
  const size_t length = std::min(text.size(), capacity - 1);
  std::memcpy(buffer, text.data(), length);
  buffer[length] = 0;
}

// 手柄导航的选择在进程里记住:只用游戏柄的玩家不用每次开窗口重新勾。
bool g_gamepad_nav = false;

}  // namespace

CheatDialog::CheatDialog(ui::ImGuiDrawer* imgui_drawer,
                         EmulatorWindow& emulator_window)
    : ui::ImGuiDialog(imgui_drawer), emulator_window_(emulator_window) {
  engine_ = emulator_window.emulator()->cheat_engine();
  gamepad_nav_ = g_gamepad_nav;
}

CheatDialog::~CheatDialog() {
  if (search_thread_.joinable()) {
    search_thread_.join();
  }
}

void CheatDialog::SetStatus(std::string text, bool error) {
  status_ = std::move(text);
  status_error_ = error;
}

void CheatDialog::StartSearch(bool first) {
  if (search_running_.load()) {
    return;
  }
  FinishSearch();

  const auto type = cheat::ValueType(type_index_);
  const auto op = cheat::CompareOp(op_index_);
  cheat::ScanRequest request;
  request.type = type;
  request.op = op;
  request.aligned = aligned_;
  if (OpNeedsValue(op)) {
    if (!cheat::ParseValue(type, value_text_, &request.value) ||
        (OpNeedsSecondValue(op) &&
         !cheat::ParseValue(type, value2_text_, &request.value2))) {
      SetStatus("The value is not a valid number for this type", true);
      return;
    }
  }
  if (first) {
    if (range_begin_text_[0] &&
        !ParseHex32(range_begin_text_, &request.range_begin)) {
      SetStatus("Range start must be a hex address, e.g. 82000000", true);
      return;
    }
    if (range_end_text_[0] &&
        !ParseHex32(range_end_text_, &request.range_end)) {
      SetStatus("Range end must be a hex address, e.g. 83000000", true);
      return;
    }
    if (request.range_end && request.range_begin >= request.range_end) {
      SetStatus("Range end must be above range start", true);
      return;
    }
    page_ = 0;
  }
  last_op_ = int(op);

  // 搜索在工作线程上做,结束后由 FinishSearch 收结果。
  search_status_.store(int(cheat::ScanStatus::kOk));
  search_running_.store(true);
  SetStatus({});
  search_thread_ = std::thread([this, first, request]() {
    const cheat::ScanStatus status =
        first ? engine_->FirstSearch(request)
              : engine_->NextSearch(request.op, request.value,
                                    request.value2);
    search_status_.store(int(status));
    search_running_.store(false);
  });
}

// 搜索线程跑完了就收尾:并入线程,把结果显示出来。
void CheatDialog::FinishSearch() {
  if (!search_thread_.joinable() || search_running_.load()) {
    return;
  }
  search_thread_.join();

  const auto status = cheat::ScanStatus(search_status_.load());
  const cheat::ScanState state = engine_->GetScanState();
  const auto op = cheat::CompareOp(last_op_);
  switch (status) {
    case cheat::ScanStatus::kOk:
      if (op == cheat::CompareOp::kUnknown) {
        SetStatus(state.history
                      ? "Every address in range is a candidate. Change the "
                        "value in the game, then press Next Search with "
                        "Changed / Increased / Decreased / Unchanged."
                      : "Too many candidate addresses to keep track of. "
                        "Narrow them down first with a value comparison "
                        "(Equals, Greater than, ...), or a smaller range.");
      } else if (state.count == 0) {
        SetStatus("No results left. Press Reset, then start a new search.",
                  true);
      } else if (!state.listable) {
        SetStatus(state.history
                      ? fmt::format(
                            "{} results - too many to list. Keep searching "
                            "to narrow them down.",
                            FormatCount(state.count))
                      : fmt::format(
                            "{} results - too many to list or to remember "
                            "their values. Keep searching with a value "
                            "comparison (Equals, Less than, ...) to narrow "
                            "them down.",
                            FormatCount(state.count)));
      } else {
        SetStatus(fmt::format("{} result{} in {:.0f} ms",
                              FormatCount(state.count),
                              state.count == 1 ? "" : "s", state.elapsed_ms));
      }
      // 新建条目的类型跟着搜索类型走。
      if (!editing_) {
        cheat_type_index_ = int(state.type);
      }
      type_index_ = int(state.type);
      aligned_ = state.aligned;
      break;
    case cheat::ScanStatus::kNoTitle:
      SetStatus("No game is running", true);
      break;
    case cheat::ScanStatus::kNoSearch:
      SetStatus("No search yet - press New Search first", true);
      break;
    case cheat::ScanStatus::kBadParam:
      SetStatus("Invalid search", true);
      break;
    case cheat::ScanStatus::kNeedHistory:
      SetStatus("The previous search had too many results to remember their "
                "values. Narrow them down with a value comparison (Equals, "
                "Greater than, ...) first.",
                true);
      break;
  }
}

// 把搜索结果里的一个地址加进金手指表(默认启用 + 锁定)。
void CheatDialog::AddCheatFromResult(uint32_t address) {
  const cheat::ScanState state = engine_->GetScanState();
  if (!state.active || !state.listable) {
    return;
  }
  uint64_t value = 0;
  if (!engine_->ReadValue(address, state.type, &value)) {
    SetStatus("That address is no longer readable", true);
    return;
  }
  cheat::CheatEntry entry;
  entry.name = fmt::format("{:08X}", address);
  entry.address = address;
  entry.type = state.type;
  entry.value = value;
  entry.enabled = true;
  entry.frozen = true;
  if (auto added = engine_->AddCheat(entry)) {
    SetStatus(fmt::format("Added {} to the Cheats tab", added->name));
  } else {
    SetStatus("No game is running", true);
  }
}

bool CheatDialog::ReadCheatForm(cheat::CheatEntry* out_entry) const {
  cheat::CheatEntry entry;
  if (cheat_type_index_ < 0 || cheat_type_index_ >= cheat::kValueTypeCount) {
    return false;
  }
  entry.type = cheat::ValueType(cheat_type_index_);
  if (!ParseHex32(cheat_address_, &entry.address) ||
      !cheat::ParseValue(entry.type, cheat_value_, &entry.value)) {
    return false;
  }
  entry.name = cheat_name_[0] ? std::string(cheat_name_)
                              : fmt::format("{:08X}", entry.address);
  entry.enabled = cheat_enabled_;
  entry.frozen = cheat_frozen_;
  *out_entry = std::move(entry);
  return true;
}

void CheatDialog::LoadCheatForm(const cheat::CheatEntry& entry) {
  editing_ = true;
  edit_target_ = entry;
  SetText(cheat_name_, sizeof(cheat_name_), entry.name);
  SetText(cheat_address_, sizeof(cheat_address_),
          fmt::format("{:08X}", entry.address));
  SetText(cheat_value_, sizeof(cheat_value_),
          cheat::FormatValue(entry.type, entry.value, false));
  cheat_type_index_ = int(entry.type);
  cheat_enabled_ = entry.enabled;
  cheat_frozen_ = entry.frozen;
}

void CheatDialog::OnDraw(ImGuiIO& io) {
  FinishSearch();
  if (!synced_session_) {
    // 窗口打开时:引擎里可能已经有一轮搜索(上次开着窗口搜的),类型和对齐
    // 要跟着它走,否则输入的数值会按错误的类型解析。
    synced_session_ = true;
    const cheat::ScanState state = search_running_.load()
                                       ? cheat::ScanState{}
                                       : engine_->GetScanState();
    if (state.active) {
      type_index_ = int(state.type);
      aligned_ = state.aligned;
      cheat_type_index_ = int(state.type);
    }
  }

  ImGui::SetNextWindowPos(ImVec2(60, 60), ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize(ImVec2(920, 600), ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowBgAlpha(0.92f);
  bool dialog_open = true;
  if (!ImGui::Begin("Cheat Engine", &dialog_open,
                    ImGuiWindowFlags_NoCollapse)) {
    ImGui::End();
    return;
  }

  // 标题行:当前游戏 + 手柄导航开关。
  const std::string title_name = engine_->GetTitleName();
  const uint32_t title_id = engine_->title_id();
  if (title_id) {
    ImGui::TextUnformatted(fmt::format("{} ({:08X})",
                                       title_name.empty()
                                           ? std::string("Untitled")
                                           : title_name,
                                       title_id)
                               .c_str());
  } else {
    ImGui::TextUnformatted("No game is running");
  }
  ImGui::SameLine();
  if (ImGui::Checkbox("Control this window with the gamepad", &gamepad_nav_)) {
    g_gamepad_nav = gamepad_nav_;
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip(
        "Off: the game keeps the gamepad while this window is open, so you\n"
        "can play and watch values at the same time. Use the mouse and\n"
        "keyboard here.\n"
        "On: the gamepad moves this window instead (the game gets nothing)");
  }

  if (ImGui::BeginTabBar("cheat_tabs")) {
    if (ImGui::BeginTabItem("Search")) {
      const cheat::ScanState state = search_running_.load()
                                          ? cheat::ScanState{}
                                          : engine_->GetScanState();
      DrawSearchTab(state);
      ImGui::EndTabItem();
    }
    const ImGuiTabItemFlags cheats_flags =
        select_cheats_tab_ ? ImGuiTabItemFlags_SetSelected : 0;
    if (ImGui::BeginTabItem("Cheats", nullptr, cheats_flags)) {
      select_cheats_tab_ = false;
      DrawCheatsTab();
      ImGui::EndTabItem();
    }
    ImGui::EndTabBar();
  }

  if (!dialog_open) {
    Close();
    ImGui::End();
    emulator_window_.ToggleCheatDialog();
    return;
  }

  ImGui::End();
}

void CheatDialog::DrawSearchTab(const cheat::ScanState& state) {
  const bool searching = search_running_.load();
  bool session_active = state.active;
  const auto op = cheat::CompareOp(op_index_);

  if (searching) {
    ImGui::BeginDisabled();
  }

  // 类型 / 对齐。搜索开始后改这两项等于重新开始(引擎只认首搜时的设置)。
  ImGui::SetNextItemWidth(170.f);
  if (ImGui::Combo("##cheat_type", &type_index_, kTypeNames,
                   IM_ARRAYSIZE(kTypeNames))) {
    if (session_active) {
      engine_->ResetSearch();
      session_active = false;
    }
    SetStatus({});
  }
  ImGui::SameLine();
  if (ImGui::Checkbox("Aligned", &aligned_)) {
    if (session_active) {
      engine_->ResetSearch();
      session_active = false;
    }
    SetStatus({});
  }
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip(
        "On: only look at values at addresses that are a multiple of the\n"
        "value size. Much faster, and misses nothing for most games.");
  }

  // 比较方式 / 数值。
  ImGui::SetNextItemWidth(230.f);
  ImGui::Combo("##cheat_compare", &op_index_, kOpNames,
               IM_ARRAYSIZE(kOpNames));
  if (OpNeedsValue(op)) {
    ImGui::SetNextItemWidth(180.f);
    ImGui::InputText("Value", value_text_, sizeof(value_text_));
    if (OpNeedsSecondValue(op)) {
      ImGui::SameLine();
      ImGui::SetNextItemWidth(180.f);
      ImGui::InputText("and", value2_text_, sizeof(value2_text_));
    }
  }

  // 显示格式 / 新搜索时的地址范围。
  ImGui::Checkbox("Show values in hex", &hex_);
  if (!session_active) {
    ImGui::SameLine();
    ImGui::SetNextItemWidth(150.f);
    ImGui::InputText("From (hex)", range_begin_text_,
                     sizeof(range_begin_text_),
                     ImGuiInputTextFlags_CharsHexadecimal);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(150.f);
    ImGui::InputText("To (hex)", range_end_text_, sizeof(range_end_text_),
                     ImGuiInputTextFlags_CharsHexadecimal);
    if (ImGui::IsItemHovered()) {
      ImGui::SetTooltip(
          "Optional. Leave empty to search all of the game's memory.\n"
          "Hex addresses, e.g. From 82000000 To 83000000.");
    }
  }

  // 按钮。
  if (ImGui::Button("New Search")) {
    StartSearch(true);
  }
  ImGui::SameLine();
  ImGui::BeginDisabled(!session_active);
  if (ImGui::Button("Next Search")) {
    StartSearch(false);
  }
  ImGui::SameLine();
  if (ImGui::Button("Reset")) {
    engine_->ResetSearch();
    session_active = false;
    page_ = 0;
    SetStatus({});
  }
  ImGui::EndDisabled();

  if (searching) {
    ImGui::EndDisabled();
  }

  // 状态行。
  if (searching) {
    ImGui::TextDisabled("Searching...");
  } else if (!status_.empty()) {
    ImGui::PushStyleColor(ImGuiCol_Text,
                          status_error_ ? ImVec4(1.f, 0.45f, 0.45f, 1.f)
                                        : ImVec4(0.55f, 1.f, 0.55f, 1.f));
    ImGui::TextWrapped("%s", status_.c_str());
    ImGui::PopStyleColor();
  }

  if (!session_active || searching) {
    if (!session_active && !searching) {
      ImGui::Separator();
      ImGui::TextDisabled(
          "Type the value you see in the game and press New Search. Change it\n"
          "in the game, then press Next Search. Repeat until a few addresses\n"
          "are left, and add the right one to the cheats list.");
    }
    return;
  }
  if (!state.listable) {
    return;
  }

  // 结果太多时分页显示。
  const uint64_t pages = (state.count + kPageSize - 1) / kPageSize;
  if (page_ < 0 || uint64_t(page_) >= pages) {
    page_ = int(pages) - 1;
  }
  if (ImGui::Button("< Prev")) {
    --page_;
  }
  ImGui::SameLine();
  if (ImGui::Button("Next >")) {
    ++page_;
  }
  ImGui::SameLine();
  const std::string page_text =
      fmt::format("Page {} of {}", page_ + 1, FormatCount(pages));
  ImGui::TextUnformatted(page_text.c_str());

  const std::vector<cheat::ResultItem> items =
      engine_->GetResults(uint64_t(page_) * kPageSize, kPageSize);
  const ImGuiTableFlags table_flags =
      ImGuiTableFlags_Resizable | ImGuiTableFlags_RowBg |
      ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollY |
      ImGuiTableFlags_SizingStretchProp;
  if (ImGui::BeginTable("cheat_results", 4, table_flags)) {
    // 表头固定,只滚内容。
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("Address", ImGuiTableColumnFlags_WidthFixed,
                            110.f);
    ImGui::TableSetupColumn("Value at search", ImGuiTableColumnFlags_WidthFixed,
                            120.f);
    ImGui::TableSetupColumn("Value now", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 62.f);
    ImGui::TableHeadersRow();
    for (const cheat::ResultItem& item : items) {
      ImGui::PushID(int(item.address));
      ImGui::TableNextRow();
      ImGui::TableNextColumn();
      ImGui::Text("%08X", item.address);
      ImGui::TableNextColumn();
      const std::string previous =
          item.has_previous
              ? cheat::FormatValue(state.type, item.previous, hex_)
              : std::string();
      ImGui::TextUnformatted(previous.c_str());
      ImGui::TableNextColumn();
      if (!item.readable) {
        ImGui::TextDisabled("(no longer readable)");
      } else {
        const std::string now =
            cheat::FormatValue(state.type, item.value, hex_);
        if (item.has_previous && item.value != item.previous) {
          // 上次搜索之后变了:标黄,方便在一堆结果里挑。
          ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, 0.85f, 0.3f, 1.f));
          ImGui::TextUnformatted(now.c_str());
          ImGui::PopStyleColor();
        } else {
          ImGui::TextUnformatted(now.c_str());
        }
      }
      ImGui::TableNextColumn();
      if (ImGui::SmallButton("Add")) {
        AddCheatFromResult(item.address);
      }
      ImGui::PopID();
    }
    ImGui::EndTable();
  }
}

void CheatDialog::DrawCheatsTab() {
  // ---- 添加 / 编辑表单 ----
  if (editing_) {
    ImGui::TextUnformatted("Editing a cheat");
    ImGui::SameLine();
  }
  ImGui::SetNextItemWidth(200.f);
  ImGui::InputText("Name", cheat_name_, sizeof(cheat_name_));
  ImGui::SameLine();
  ImGui::SetNextItemWidth(140.f);
  ImGui::InputText("Address (hex)", cheat_address_, sizeof(cheat_address_),
                   ImGuiInputTextFlags_CharsHexadecimal);
  ImGui::SameLine();
  ImGui::SetNextItemWidth(170.f);
  ImGui::Combo("##cheat_entry_type", &cheat_type_index_, kTypeNames,
               IM_ARRAYSIZE(kTypeNames));

  ImGui::SetNextItemWidth(180.f);
  ImGui::InputText("Value", cheat_value_, sizeof(cheat_value_));
  ImGui::SameLine();
  ImGui::Checkbox("Enabled", &cheat_enabled_);
  ImGui::SameLine();
  ImGui::Checkbox("Freeze", &cheat_frozen_);
  if (ImGui::IsItemHovered()) {
    ImGui::SetTooltip(
        "Freeze: keep writing the value, 20 times a second.\n"
        "Not frozen: write it once when enabled or when the value changes.");
  }

  cheat::CheatEntry form;
  const bool form_ok = ReadCheatForm(&form);
  if (editing_) {
    ImGui::BeginDisabled(!form_ok);
    if (ImGui::Button("Save")) {
      cheat::CheatEntry updated = edit_target_;
      updated.name = form.name;
      updated.address = form.address;
      updated.type = form.type;
      updated.value = form.value;
      updated.enabled = form.enabled;
      updated.frozen = form.frozen;
      if (engine_->UpdateCheat(updated)) {
        SetStatus("Saved");
      } else {
        SetStatus("That cheat no longer exists", true);
      }
      editing_ = false;
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Cancel")) {
      editing_ = false;
    }
  } else {
    ImGui::BeginDisabled(!form_ok);
    if (ImGui::Button("Add cheat")) {
      if (auto added = engine_->AddCheat(form)) {
        SetStatus(fmt::format("Added {}", added->name));
      } else {
        SetStatus("No game is running", true);
      }
    }
    ImGui::EndDisabled();
  }
  if (!form_ok) {
    ImGui::SameLine();
    ImGui::TextDisabled("Enter an address and a value that fit the type");
  }
  ImGui::Separator();

  // ---- 列表 ----
  const std::vector<cheat::CheatEntry> cheats = engine_->GetCheats();
  if (cheats.empty()) {
    ImGui::TextDisabled("No cheats saved for this game yet");
  } else {
    const std::string summary = fmt::format(
        "{} cheat{} for this game", cheats.size(), cheats.size() == 1 ? "" : "s");
    ImGui::TextUnformatted(summary.c_str());
  }
  ImGui::SameLine();
  ImGui::BeginDisabled(cheats.empty());
  if (!confirm_remove_all_) {
    if (ImGui::Button("Remove all")) {
      confirm_remove_all_ = true;
    }
  } else {
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Delete every cheat of this game?");
    ImGui::SameLine();
    if (ImGui::Button("Yes")) {
      engine_->RemoveAllCheats();
      row_value_texts_.clear();
      row_value_sources_.clear();
      confirm_remove_all_ = false;
      editing_ = false;
      SetStatus("Removed every cheat");
    }
    ImGui::SameLine();
    if (ImGui::Button("No")) {
      confirm_remove_all_ = false;
    }
  }
  ImGui::EndDisabled();
  ImGui::SameLine();
  if (ImGui::Button("Open cheats folder")) {
    std::error_code error;
    std::filesystem::create_directories(engine_->cheat_directory(), error);
    std::thread(LaunchFileExplorer, engine_->cheat_directory()).detach();
  }

  if (!status_.empty()) {
    ImGui::PushStyleColor(ImGuiCol_Text,
                          status_error_ ? ImVec4(1.f, 0.45f, 0.45f, 1.f)
                                        : ImVec4(0.55f, 1.f, 0.55f, 1.f));
    ImGui::TextWrapped("%s", status_.c_str());
    ImGui::PopStyleColor();
  }

  const ImGuiTableFlags table_flags =
      ImGuiTableFlags_Resizable | ImGuiTableFlags_RowBg |
      ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollY |
      ImGuiTableFlags_SizingStretchProp;
  if (ImGui::BeginTable("cheat_list", 8, table_flags)) {
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("On", ImGuiTableColumnFlags_WidthFixed, 34.f);
    ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn("Address", ImGuiTableColumnFlags_WidthFixed,
                            100.f);
    ImGui::TableSetupColumn("Type", ImGuiTableColumnFlags_WidthFixed, 52.f);
    ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthFixed, 120.f);
    ImGui::TableSetupColumn("Now", ImGuiTableColumnFlags_WidthFixed, 105.f);
    ImGui::TableSetupColumn("Freeze", ImGuiTableColumnFlags_WidthFixed, 54.f);
    ImGui::TableSetupColumn("Actions", ImGuiTableColumnFlags_WidthFixed,
                            140.f);
    ImGui::TableHeadersRow();
    for (const cheat::CheatEntry& entry : cheats) {
      ImGui::PushID(int(entry.id));
      ImGui::TableNextRow();

      ImGui::TableNextColumn();
      bool enabled = entry.enabled;
      if (ImGui::Checkbox("##enabled", &enabled)) {
        engine_->SetCheatEnabled(entry.id, enabled);
      }

      ImGui::TableNextColumn();
      if (entry.enabled) {
        ImGui::TextUnformatted(entry.name.c_str());
      } else {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextUnformatted(entry.name.c_str());
        ImGui::PopStyleColor();
      }

      ImGui::TableNextColumn();
      ImGui::Text("%08X", entry.address);

      ImGui::TableNextColumn();
      ImGui::TextUnformatted(cheat::ValueTypeName(entry.type));

      // 数值输入框:回车生效。条目在别处改了值(或者第一次显示)就重填。
      ImGui::TableNextColumn();
      std::array<char, 64>& buffer = row_value_texts_[entry.id];
      uint64_t& source = row_value_sources_[entry.id];
      if (source != entry.value || buffer[0] == 0) {
        SetText(buffer.data(), buffer.size(),
                cheat::FormatValue(entry.type, entry.value, hex_));
        source = entry.value;
      }
      ImGui::SetNextItemWidth(112.f);
      if (ImGui::InputText("##value", buffer.data(), buffer.size(),
                           ImGuiInputTextFlags_EnterReturnsTrue)) {
        uint64_t value = 0;
        if (cheat::ParseValue(entry.type, buffer.data(), &value)) {
          if (engine_->SetCheatValue(entry.id, value)) {
            SetStatus(fmt::format("Set {} to {}", entry.name,
                                  cheat::FormatValue(entry.type, value, hex_)));
          }
        } else {
          SetStatus("Not a valid number for this type", true);
        }
      }

      // 地址上现在的值:和要写的值不一样说明游戏在往回改。
      ImGui::TableNextColumn();
      if (!entry.current_readable) {
        ImGui::TextDisabled("n/a");
      } else {
        const std::string now =
            cheat::FormatValue(entry.type, entry.current, hex_);
        if (entry.enabled && entry.current != entry.value) {
          ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.f, 0.85f, 0.3f, 1.f));
          ImGui::TextUnformatted(now.c_str());
          ImGui::PopStyleColor();
        } else {
          ImGui::TextUnformatted(now.c_str());
        }
      }

      ImGui::TableNextColumn();
      bool frozen = entry.frozen;
      if (ImGui::Checkbox("##frozen", &frozen)) {
        engine_->SetCheatFrozen(entry.id, frozen);
      }

      ImGui::TableNextColumn();
      if (ImGui::SmallButton("Write")) {
        if (engine_->WriteCheatNow(entry.id)) {
          SetStatus(fmt::format("Wrote {}", entry.name));
        } else {
          SetStatus(fmt::format("{} - the address is not writable", entry.name),
                    true);
        }
      }
      ImGui::SameLine();
      if (ImGui::SmallButton("Edit")) {
        LoadCheatForm(entry);
      }
      ImGui::SameLine();
      if (ImGui::SmallButton("Del")) {
        engine_->RemoveCheat(entry.id);
        row_value_texts_.erase(entry.id);
        row_value_sources_.erase(entry.id);
        if (editing_ && edit_target_.id == entry.id) {
          editing_ = false;
        }
        SetStatus(fmt::format("Removed {}", entry.name));
      }
      ImGui::PopID();
    }
    ImGui::EndTable();
  }
}

}  // namespace app
}  // namespace xe
