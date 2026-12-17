/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2023 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <algorithm>
#include <chrono>
#include <functional>
#include <mutex>
#include <unordered_set>
#include <cstdio>
#include <filesystem>
#include <ranges>
#include <thread>
#include <vector>

#include "xenia/emulator.h"

#include "config.h"
#include "third_party/fmt/include/fmt/format.h"
#include "third_party/zlib-ng/zlib-ng.h"
#include "third_party/tabulate/single_include/tabulate/tabulate.hpp"
#include "third_party/zarchive/include/zarchive/zarchivecommon.h"
#include "third_party/zarchive/include/zarchive/zarchivewriter.h"
#include "third_party/zarchive/src/sha_256.h"
#include "xenia/apu/audio_system.h"
#include "xenia/base/assert.h"
#include "xenia/base/byte_stream.h"
#include "xenia/base/clock.h"
#include "xenia/base/cvar.h"
#include "xenia/base/debugging.h"
#include "xenia/base/exception_handler.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/literals.h"
#include "xenia/base/logging.h"
#include "xenia/base/mapped_memory.h"
#include "xenia/base/platform.h"
#include "xenia/base/string.h"
#include "xenia/base/system.h"
#include "xenia/cheat_engine.h"
#include "xenia/cpu/backend/code_cache.h"
#include "xenia/cpu/backend/null_backend.h"
#include "xenia/cpu/cpu_flags.h"
#include "xenia/cpu/thread_state.h"
#include "xenia/gpu/command_processor.h"
#include "xenia/gpu/graphics_system.h"
#include "xenia/hid/input_driver.h"
#include "xenia/hid/input_system.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/title_id_utils.h"
#include "xenia/kernel/user_module.h"
#include "xenia/kernel/xam/achievement_manager.h"
#include "xenia/kernel/xam/xam_module.h"
#include "xenia/kernel/xam/xdbf/spa_info.h"
#include "xenia/kernel/xbdm/xbdm_module.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_module.h"
#include "xenia/memory.h"
#include "xenia/ui/file_picker.h"
#include "xenia/ui/imgui_dialog.h"
#include "xenia/ui/imgui_drawer.h"
#include "xenia/ui/imgui_host_notification.h"
#include "xenia/ui/window.h"
#include "xenia/ui/windowed_app_context.h"
#include "xenia/vfs/device.h"
#include "xenia/vfs/devices/disc_image_device.h"
#include "xenia/vfs/devices/disc_zarchive_device.h"
#include "xenia/vfs/devices/host_path_device.h"
#include "xenia/vfs/devices/null_device.h"
#include "xenia/vfs/devices/xcontent_container_device.h"
#include "xenia/vfs/virtual_file_system.h"

#if XE_ARCH_AMD64
#include "xenia/cpu/backend/x64/x64_backend.h"
#elif XE_ARCH_ARM64
#include "xenia/cpu/backend/a64/a64_backend.h"
#endif  // XE_ARCH

DEFINE_double(time_scalar, 1.0,
              "Scalar used to speed or slow time (1x, 2x, 1/2x, etc).",
              "General");

DEFINE_string(
    launch_module, "",
    "Executable to launch from the .iso or the package instead of default.xex "
    "or the module specified by the game. Leave blank to launch the default "
    "module.",
    "General");

DEFINE_bool(allow_game_relative_writes, false,
            "Not useful to non-developers. Allows code to write to paths "
            "relative to game://. Used for "
            "generating test data to compare with original hardware. ",
            "General");

DECLARE_bool(allow_plugins);

DEFINE_int32(priority_class, 0,
             "Forces Xenia to use different process priority than default one. "
             "It might affect performance and cause unexpected bugs. Possible "
             "values: 0 - Normal, 1 - Above normal, 2 - High",
             "General");

DECLARE_int32(console_type);

namespace xe {
using namespace xe::literals;

Emulator::GameConfigLoadCallback::GameConfigLoadCallback(Emulator& emulator)
    : emulator_(emulator) {
  emulator_.AddGameConfigLoadCallback(this);
}

Emulator::GameConfigLoadCallback::~GameConfigLoadCallback() {
  emulator_.RemoveGameConfigLoadCallback(this);
}

Emulator::Emulator(const std::filesystem::path& command_line,
                   const std::filesystem::path& storage_root,
                   const std::filesystem::path& content_root,
                   const std::filesystem::path& cache_root)
    : on_launch(),
      on_terminate(),
      on_exit(),
      command_line_(command_line),
      storage_root_(storage_root),
      content_root_(content_root),
      cache_root_(cache_root),
      title_name_(),
      title_version_(),
      display_window_(nullptr),
      memory_(),
      audio_system_(),
      audio_media_player_(),
      graphics_system_(),
      input_system_(),
      export_resolver_(),
      file_system_(),
      kernel_state_(),
      main_thread_(),
      title_id_(std::nullopt),
      game_info_database_(),
      paused_(false),
      restoring_(false),
      restore_fence_() {
  if (cvars::priority_class != 0) {
    if (SetProcessPriorityClass(cvars::priority_class)) {
      XELOGI("Higher priority class request: Successful. New priority: {}",
             cvars::priority_class);
    }
  }

#if XE_PLATFORM_WIN32 == 1
  // Show a disclaimer that links to the quickstart
  // guide the first time they ever open the emulator
  uint64_t persistent_flags = GetPersistentEmulatorFlags();
  if (!(persistent_flags & EmulatorFlagDisclaimerAcknowledged)) {
    if ((MessageBoxW(
             nullptr,
             L"DISCLAIMER: Xenia is not for enabling illegal activity, and "
             "support is unavailable for illegally obtained software.\n\n"
             "Please respect this policy as no further reminders will be "
             "given.\n\nThe quickstart guide explains how to use digital or "
             "physical games from your Xbox 360 console.\n\nWould you like "
             "to open it?",
             L"Xenia", MB_YESNO | MB_ICONQUESTION) == IDYES)) {
      LaunchWebBrowser(
          "https://github.com/xenia-canary/xenia-canary/wiki/"
          "Quickstart#how-to-rip-games");
    }
    SetPersistentEmulatorFlags(persistent_flags |
                               EmulatorFlagDisclaimerAcknowledged);
  }
#endif
}

Emulator::~Emulator() {
  // Note that we delete things in the reverse order they were initialized.

  // 先停金手指的回写线程,再去动内存和各子系统。
  cheat_engine_.reset();

  // Give the systems time to shutdown before we delete them.
  if (graphics_system_) {
    graphics_system_->Shutdown();
  }
  if (audio_system_) {
    audio_system_->Shutdown();
  }

  input_system_.reset();
  graphics_system_.reset();
  audio_system_.reset();
  audio_media_player_.reset();

  kernel_state_.reset();
  file_system_.reset();

  processor_.reset();

  export_resolver_.reset();

  ExceptionHandler::Uninstall(Emulator::ExceptionCallbackThunk, this);
}

X_STATUS Emulator::Setup(
    ui::Window* display_window, ui::ImGuiDrawer* imgui_drawer,
    bool require_cpu_backend,
    std::function<std::unique_ptr<apu::AudioSystem>(cpu::Processor*)>
        audio_system_factory,
    std::function<std::unique_ptr<gpu::GraphicsSystem>()>
        graphics_system_factory,
    std::function<std::vector<std::unique_ptr<hid::InputDriver>>(ui::Window*)>
        input_driver_factory) {
  X_STATUS result = X_STATUS_UNSUCCESSFUL;

  display_window_ = display_window;
  imgui_drawer_ = imgui_drawer;

  // Initialize clock.
  // 360 uses a 50MHz clock.
  Clock::set_guest_tick_frequency(50000000);
  // We could reset this with save state data/constant value to help replays.
  Clock::set_guest_system_time_base(Clock::QueryHostSystemTime());
  // This can be adjusted dynamically, as well.
  Clock::set_guest_time_scalar(cvars::time_scalar);

  // Before we can set thread affinity we must enable the process to use all
  // logical processors.
  xe::threading::EnableAffinityConfiguration();

  XELOGI("{}: Initializing Memory...", __func__);
  // Create memory system first, as it is required for other systems.
  memory_ = std::make_unique<Memory>();
  if (!memory_->Initialize()) {
    XELOGE("{}: Cannot initalize memory!", __func__);
    return result;
  }

  XELOGI("{}: Initializing Exports...", __func__);
  // Shared export resolver used to attach and query for HLE exports.
  export_resolver_ = std::make_unique<xe::cpu::ExportResolver>();

  std::unique_ptr<xe::cpu::backend::Backend> backend;
#if XE_ARCH_AMD64
  if (cvars::cpu == "x64") {
    backend.reset(new xe::cpu::backend::x64::X64Backend());
  }
#elif XE_ARCH_ARM64
  if (cvars::cpu == "a64") {
    backend.reset(new xe::cpu::backend::a64::A64Backend());
  }
#endif  // XE_ARCH
  if (cvars::cpu == "any") {
    if (!backend) {
#if XE_ARCH_AMD64
      backend.reset(new xe::cpu::backend::x64::X64Backend());
#elif XE_ARCH_ARM64
      backend.reset(new xe::cpu::backend::a64::A64Backend());
#endif  // XE_ARCH
    }
  }
  if (!backend && !require_cpu_backend) {
    backend.reset(new xe::cpu::backend::NullBackend());
  }

  XELOGI("{}: Initializing Processor...", __func__);
  // Initialize the CPU.
  processor_ = std::make_unique<xe::cpu::Processor>(memory_.get(),
                                                    export_resolver_.get());
  if (!processor_->Setup(std::move(backend))) {
    XELOGE("{}: Cannot initalize processor!", __func__);
    return X_STATUS_UNSUCCESSFUL;
  }

  XELOGI("{}: Initializing Audio...", __func__);
  // Initialize the APU.
  if (audio_system_factory) {
    audio_system_ = audio_system_factory(processor_.get());
    if (!audio_system_) {
      XELOGE("{}: Cannot initalize audio_system!", __func__);
      return X_STATUS_NOT_IMPLEMENTED;
    }
  }

  XELOGI("{}: Initializing Graphics...", __func__);
  // Initialize the GPU.
  graphics_system_ = graphics_system_factory();
  if (!graphics_system_) {
    XELOGE("{}: Cannot initalize graphics_system!", __func__);
    return X_STATUS_NOT_IMPLEMENTED;
  }

  XELOGI("{}: Initializing HID...", __func__);
  // Initialize the HID.
  input_system_ = std::make_unique<xe::hid::InputSystem>(display_window_);
  if (!input_system_) {
    XELOGE("{}: Cannot initalize input_system!", __func__);
    return X_STATUS_NOT_IMPLEMENTED;
  }
  if (input_driver_factory) {
    auto input_drivers = input_driver_factory(display_window_);
    for (size_t i = 0; i < input_drivers.size(); ++i) {
      input_system_->AddDriver(std::move(input_drivers[i]));
    }
  }

  result = input_system_->Setup();
  if (result) {
    return result;
  }

  // Add inputSystem to UI
  imgui_drawer_->LoadInputSystem(input_system_.get());

  XELOGI("{}: Initializing VFS...", __func__);
  // Bring up the virtual filesystem used by the kernel.
  file_system_ = std::make_unique<xe::vfs::VirtualFileSystem>();

  patcher_ = std::make_unique<xe::patcher::Patcher>(storage_root_);

  XELOGI("{}: Initializing Kernel...", __func__);
  // Shared kernel state.
  kernel_state_ = std::make_unique<xe::kernel::KernelState>(this);
#define LOAD_KERNEL_MODULE(t) \
  static_cast<void>(kernel_state_->LoadKernelModule<kernel::t>())
  // HLE kernel modules.
  LOAD_KERNEL_MODULE(xboxkrnl::XboxkrnlModule);
  LOAD_KERNEL_MODULE(xam::XamModule);

  // 415608C3 anti-cheat checks if XDBM is loaded.
  if (cvars::console_type >= 0) {
    LOAD_KERNEL_MODULE(xbdm::XbdmModule);
  }
#undef LOAD_KERNEL_MODULE
  plugin_loader_ = std::make_unique<xe::patcher::PluginLoader>(
      kernel_state_.get(), storage_root() / "plugins");

  XELOGI("{}: Starting graphics_system...", __func__);
  // Setup the core components.
  result = graphics_system_->Setup(
      processor_.get(), kernel_state_.get(),
      display_window_ ? &display_window_->app_context() : nullptr,
      display_window_ != nullptr);
  if (result) {
    XELOGE("{}: Failed to setup graphics_system!", __func__);
    return result;
  }

  if (audio_system_) {
    XELOGI("{}: Starting audio_system...", __func__);
    result = audio_system_->Setup(kernel_state_.get());
    if (result) {
      XELOGE("{}: Failed to setup audio_system!", __func__);
      return result;
    }
    audio_media_player_ = std::make_unique<apu::AudioMediaPlayer>(
        audio_system_.get(), kernel_state_.get());
    audio_media_player_->Setup();
  }

  // Initialize emulator fallback exception handling last.
  ExceptionHandler::Install(Emulator::ExceptionCallbackThunk, this);

  // 金手指引擎放最后建:它的回写线程一起来就会访问内存和存读档阶段。
  cheat_engine_ = std::make_unique<cheat::CheatEngine>(this, storage_root_);

  return result;
}

X_STATUS Emulator::TerminateTitle() {
  if (!is_title_open()) {
    return X_STATUS_UNSUCCESSFUL;
  }

  kernel_state_->TerminateTitle();
  title_id_ = std::nullopt;
  title_name_ = "";
  title_version_ = "";
  if (cheat_engine_) {
    cheat_engine_->NotifyTitle(0, "");
  }
  on_terminate();
  return X_STATUS_SUCCESS;
}

const std::unique_ptr<vfs::Device> Emulator::CreateVfsDevice(
    const std::filesystem::path& path, const std::string_view mount_path) {
  // Must check if the type has changed e.g. XamSwapDisc
  switch (GetFileSignature(path)) {
    case FileSignatureType::XEX0:
    case FileSignatureType::XEXQ:
    case FileSignatureType::XEXH:
    case FileSignatureType::XEX25:
    case FileSignatureType::XEX1:
    case FileSignatureType::XEX2:
    case FileSignatureType::ELF: {
      auto parent_path = path.parent_path();
      return std::make_unique<vfs::HostPathDevice>(
          mount_path, parent_path, !cvars::allow_game_relative_writes);
    } break;
    case FileSignatureType::LIVE:
    case FileSignatureType::CON:
    case FileSignatureType::PIRS: {
      return kernel_state_->content_manager()->MountPackageUnregistered(
          mount_path, kernel_state_->content_manager()->OpenPackage(path));
    } break;
    case FileSignatureType::XISO: {
      return std::make_unique<vfs::DiscImageDevice>(mount_path, path);
    } break;
    case FileSignatureType::ZAR: {
      return std::make_unique<vfs::DiscZarchiveDevice>(mount_path, path);
    } break;
    case FileSignatureType::XBE:
    case FileSignatureType::EXE:
    case FileSignatureType::Unknown:
    default:
      return nullptr;
      break;
  }
}

uint64_t Emulator::GetPersistentEmulatorFlags() {
#if XE_PLATFORM_WIN32 == 1
  uint64_t value = 0;
  DWORD value_size = sizeof(value);
  HKEY xenia_hkey = nullptr;
  LSTATUS lstat =
      RegOpenKeyA(HKEY_CURRENT_USER, "SOFTWARE\\Xenia", &xenia_hkey);
  if (!xenia_hkey) {
    // let the Set function create the key and initialize it to 0
    SetPersistentEmulatorFlags(0ULL);
    return 0ULL;
  }

  lstat = RegQueryValueExA(xenia_hkey, "XEFLAGS", 0, NULL,
                           reinterpret_cast<LPBYTE>(&value), &value_size);
  RegCloseKey(xenia_hkey);
  if (lstat) {
    return 0ULL;
  }
  return value;
#else
  return EmulatorFlagDisclaimerAcknowledged;
#endif
}
void Emulator::SetPersistentEmulatorFlags(uint64_t new_flags) {
#if XE_PLATFORM_WIN32 == 1
  uint64_t value = new_flags;
  DWORD value_size = sizeof(value);
  HKEY xenia_hkey = nullptr;
  LSTATUS lstat =
      RegOpenKeyA(HKEY_CURRENT_USER, "SOFTWARE\\Xenia", &xenia_hkey);
  if (!xenia_hkey) {
    lstat = RegCreateKeyA(HKEY_CURRENT_USER, "SOFTWARE\\Xenia", &xenia_hkey);
  }

  lstat = RegSetValueExA(xenia_hkey, "XEFLAGS", 0, REG_QWORD,
                         reinterpret_cast<const BYTE*>(&value), 8);
  RegFlushKey(xenia_hkey);
  RegCloseKey(xenia_hkey);
#endif
}

X_STATUS Emulator::MountPath(const std::filesystem::path& path,
                             const std::string_view mount_path) {
  auto device = CreateVfsDevice(path, mount_path);
  if (!device || !device->Initialize()) {
    XELOGE(
        "Unable to mount the selected file, it is an unsupported format or "
        "corrupted.");
    return X_STATUS_NO_SUCH_FILE;
  }

  const std::string mpath = std::string(device->mount_path());

  if (!file_system_->RegisterDevice(std::move(device))) {
    XELOGE("Unable to register the input file to {}.", mount_path);
    return X_STATUS_NO_SUCH_FILE;
  }

  file_system_->UnregisterSymbolicLink(kDefaultPartitionSymbolicLink);
  file_system_->UnregisterSymbolicLink(kDefaultGameSymbolicLink);
  file_system_->UnregisterSymbolicLink("plugins:");

  // Create symlinks to the device.
  file_system_->RegisterSymbolicLink(kDefaultGameSymbolicLink, mpath);
  file_system_->RegisterSymbolicLink(kDefaultPartitionSymbolicLink, mpath);

  return X_STATUS_SUCCESS;
}

Emulator::FileSignatureType Emulator::GetFileSignature(
    const std::filesystem::path& path) {
  FILE* file = xe::filesystem::OpenFile(path, "rb");

  if (!file) {
    return FileSignatureType::Unknown;
  }

  const uint64_t file_size = std::filesystem::file_size(path);
  constexpr int64_t header_size = 4;

  if (file_size < header_size) {
    return FileSignatureType::Unknown;
  }

  char file_magic[header_size];
  fread(file_magic, sizeof(file_magic), 1, file);

  fourcc_t magic_value =
      make_fourcc(file_magic[0], file_magic[1], file_magic[2], file_magic[3]);

  fclose(file);

  switch (magic_value) {
    case xe::cpu::kXEX0Signature:
      return FileSignatureType::XEX0;
    case xe::cpu::kXEXQSignature:
      return FileSignatureType::XEXQ;
    case xe::cpu::kXEXHSignature:
      return FileSignatureType::XEXH;
    case xe::cpu::kXEX25Signature:
      return FileSignatureType::XEX25;
    case xe::cpu::kXEX1Signature:
      return FileSignatureType::XEX1;
    case xe::cpu::kXEX2Signature:
      return FileSignatureType::XEX2;
    case xe::vfs::kCONSignature:
      return FileSignatureType::CON;
    case xe::vfs::kLIVESignature:
      return FileSignatureType::LIVE;
    case xe::vfs::kPIRSSignature:
      return FileSignatureType::PIRS;
    case xe::vfs::kXSFSignature:
      return FileSignatureType::XISO;
    case xe::cpu::kXBESignature:
      return FileSignatureType::XBE;
    case xe::cpu::kElfSignature:
      return FileSignatureType::ELF;
    default:
      break;
  }

  magic_value = make_fourcc(file_magic[0], file_magic[1], 0, 0);

  if (xe::kernel::kEXESignature == magic_value) {
    return FileSignatureType::EXE;
  }

  file = xe::filesystem::OpenFile(path, "rb");
  xe::filesystem::Seek(file, -header_size, SEEK_END);
  fread(file_magic, 1, header_size, file);
  fclose(file);

  magic_value =
      make_fourcc(file_magic[0], file_magic[1], file_magic[2], file_magic[3]);

  if (xe::vfs::kZarMagic == magic_value) {
    return FileSignatureType::ZAR;
  }

  // Check if XISO
  std::unique_ptr<vfs::Device> device =
      std::make_unique<vfs::DiscImageDevice>("", path);

  XELOGI("Checking for XISO");

  if (device->Initialize()) {
    return FileSignatureType::XISO;
  }

  XELOGE("{}: {} ({:08X})", __func__, path.extension(), magic_value);
  return FileSignatureType::Unknown;
}

X_STATUS Emulator::LaunchPath(const std::filesystem::path& path) {
  X_STATUS mount_result = X_STATUS_SUCCESS;

  switch (GetFileSignature(path)) {
    case FileSignatureType::XEX0:
    case FileSignatureType::XEXQ:
    case FileSignatureType::XEXH:
    case FileSignatureType::XEX25:
    case FileSignatureType::XEX1:
    case FileSignatureType::XEX2:
    case FileSignatureType::ELF: {
      mount_result = MountPath(path, "\\Device\\Harddisk0\\Partition1");
      return mount_result ? mount_result : LaunchXexFile(path);
    } break;
    case FileSignatureType::LIVE:
    case FileSignatureType::CON:
    case FileSignatureType::PIRS: {
      mount_result = MountPath(path, "\\Device\\Package_0");
      return mount_result ? mount_result : LaunchStfsContainer(path);
    } break;
    case FileSignatureType::XISO: {
      mount_result = MountPath(path, "\\Device\\Cdrom0");
      return mount_result ? mount_result : LaunchDiscImage(path);
    } break;
    case FileSignatureType::XBE: {
      XELOGE("OG Xbox games are not supported");
      return X_STATUS_NOT_SUPPORTED;
    } break;
    case FileSignatureType::ZAR: {
      mount_result = MountPath(path, "\\Device\\Cdrom0");
      return mount_result ? mount_result : LaunchDiscArchive(path);
    } break;
    case FileSignatureType::EXE:
    case FileSignatureType::Unknown:
    default:
      return X_STATUS_NOT_SUPPORTED;
      break;
  }
}

X_STATUS Emulator::LaunchXexFile(const std::filesystem::path& path) {
  // We create a virtual filesystem pointing to its directory and symlink
  // that to the game filesystem.
  // e.g., /my/files/foo.xex will get a local fs at:
  // \\Device\\Harddisk0\\Partition1
  // and then get that symlinked to game:\, so
  // -> game:\foo.xex
  // Get just the filename (foo.xex).
  auto file_name = path.filename();

  // Launch the game.
  auto fs_path = fmt::format("{}\\", kDefaultGameSymbolicLink) +
                 xe::path_to_utf8(file_name);
  X_STATUS result = CompleteLaunch(path, fs_path);

  if (XFAILED(result)) {
    return result;
  }

  kernel_state_->deployment_type_ = XDeploymentType::kInstalledToHDD;

  if (!kernel::IsSystemTitle(kernel_state_->title_id())) {
    return result;
  }

  const std::string mount_path =
      utf8::find_base_guest_path(kernel_state_->GetExecutableModule()->path());

  // System related symlinks. This should point to dashboard location in the
  // future.
  file_system_->RegisterSymbolicLink("\\SystemRoot", mount_path);

  auto module = kernel_state_->LoadUserModule("xam.xex");

  if (!module) {
    module = kernel_state_->LoadUserModule("$flash_xam.xex");
  }

  if (module) {
    result = kernel_state_->FinishLoadingUserModule(module, false);
  }

  return result;
}

X_STATUS Emulator::LaunchDiscImage(const std::filesystem::path& path) {
  std::string module_path = FindLaunchModule();
  X_STATUS result = CompleteLaunch(path, module_path);

  if (result == X_STATUS_NOT_FOUND && !cvars::launch_module.empty()) {
    return LaunchDefaultModule(path);
  }
  kernel_state_->deployment_type_ = XDeploymentType::kOpticalDisc;
  return result;
}

X_STATUS Emulator::LaunchDiscArchive(const std::filesystem::path& path) {
  std::string module_path = FindLaunchModule();
  X_STATUS result = CompleteLaunch(path, module_path);

  if (result == X_STATUS_NOT_FOUND && !cvars::launch_module.empty()) {
    return LaunchDefaultModule(path);
  }
  kernel_state_->deployment_type_ = XDeploymentType::kOpticalDisc;
  return result;
}

X_STATUS Emulator::LaunchStfsContainer(const std::filesystem::path& path) {
  std::string module_path = FindLaunchModule();
  X_STATUS result = CompleteLaunch(path, module_path);

  if (result == X_STATUS_NOT_FOUND && !cvars::launch_module.empty()) {
    return LaunchDefaultModule(path);
  }
  kernel_state_->deployment_type_ = XDeploymentType::kDownload;
  return result;
}

X_STATUS Emulator::LaunchDefaultModule(const std::filesystem::path& path) {
  cvars::launch_module = "";
  std::string module_path = FindLaunchModule();
  X_STATUS result = CompleteLaunch(path, module_path);

  if (XSUCCEEDED(result)) {
    kernel_state_->deployment_type_ = XDeploymentType::kInstalledToHDD;
    auto title_id = kernel_state_->title_id();
    if (!kernel::IsSystemTitle(title_id)) {
      // Assumption that any loaded game is loaded as a disc.
      kernel_state_->deployment_type_ = XDeploymentType::kOpticalDisc;
    }
  }
  return result;
}

#if XE_PLATFORM_AX360E

const std::unique_ptr<vfs::Device> Emulator::CreateVfsDevice(
    std::unique_ptr<DocumentFile> path,
    std::unique_ptr<DocumentFile> data_dir, FileSignatureType type,
    const std::string_view mount_path) {
  // Must check if the type has changed e.g. XamSwapDisc
  switch (type) {
    case FileSignatureType::XEX1:
    case FileSignatureType::XEX2:
    case FileSignatureType::ELF: {
      auto parent_path = path->getParentFile();
      return std::make_unique<vfs::SAF_XexDevice>(mount_path,
                                                   std::move(parent_path));
    } break;
    case FileSignatureType::LIVE:
    case FileSignatureType::CON:
    case FileSignatureType::PIRS: {
      return std::make_unique<vfs::SAF_StfsDevice>(mount_path,
                                                    std::move(path),
                                                    std::move(data_dir));
    } break;
    case FileSignatureType::XISO: {
      return std::make_unique<vfs::SAF_DiscImageDevice>(mount_path,
                                                       std::move(path));
    } break;
    case FileSignatureType::ZAR: {
      return std::make_unique<vfs::SAF_DiscZarchiveDevice>(mount_path,
                                                            std::move(path));
    } break;
    case FileSignatureType::EXE:
    case FileSignatureType::Unknown:
    default:
      return nullptr;
      break;
  }
}

X_STATUS Emulator::MountPath(std::unique_ptr<DocumentFile> path,
                             std::unique_ptr<DocumentFile> data_dir,
                             FileSignatureType type,
                             const std::string_view mount_path) {
  auto device =
      CreateVfsDevice(std::move(path), std::move(data_dir), type, mount_path);
  if (!device || !device->Initialize()) {
    XELOGE("Unable to mount the selected file, it is an unsupported format or "
           "corrupted.");
    return X_STATUS_NO_SUCH_FILE;
  }
  if (!file_system_->RegisterDevice(std::move(device))) {
    XELOGE("Unable to register the input file to {}.", mount_path);
    return X_STATUS_NO_SUCH_FILE;
  }

  file_system_->UnregisterSymbolicLink(kDefaultPartitionSymbolicLink);
  file_system_->UnregisterSymbolicLink(kDefaultGameSymbolicLink);
  file_system_->UnregisterSymbolicLink("plugins:");

  file_system_->RegisterSymbolicLink(kDefaultGameSymbolicLink, mount_path);
  file_system_->RegisterSymbolicLink(kDefaultPartitionSymbolicLink, mount_path);

  return X_STATUS_SUCCESS;
}

X_STATUS Emulator::LaunchXexFile(std::unique_ptr<DocumentFile> xex_path) {
  auto file_name = xex_path->getName();

  X_STATUS result = MountPath(std::move(xex_path), nullptr,
                              FileSignatureType::XEX1,
                              "\\Device\\Harddisk0\\Partition1");
  if (XFAILED(result)) {
    return result;
  }

  auto fs_path = fmt::format("{}\\", kDefaultGameSymbolicLink) +
                 xe::path_to_utf8(file_name);
  result = CompleteLaunch("", fs_path);

  if (XFAILED(result)) {
    return result;
  }

  kernel_state_->deployment_type_ = XDeploymentType::kInstalledToHDD;

  if (!kernel::IsSystemTitle(kernel_state_->title_id())) {
    return result;
  }

  const std::string mount_path =
      utf8::find_base_guest_path(
          kernel_state_->GetExecutableModule()->path());

  file_system_->RegisterSymbolicLink("\\SystemRoot", mount_path);

  auto module = kernel_state_->LoadUserModule("xam.xex");
  if (!module) {
    module = kernel_state_->LoadUserModule("$flash_xam.xex");
  }
  if (module) {
    result = kernel_state_->FinishLoadingUserModule(module, false);
  }
  return result;
}

X_STATUS Emulator::LaunchDiscImage(std::unique_ptr<DocumentFile> path) {
  X_STATUS result = MountPath(std::move(path), nullptr,
                              FileSignatureType::XISO, "\\Device\\Cdrom0");
  if (XFAILED(result)) {
    return result;
  }
  std::string module_path = FindLaunchModule();
  result = CompleteLaunch("", module_path);

  if (result == X_STATUS_NOT_FOUND && !cvars::launch_module.empty()) {
    return LaunchDefaultModule("");
  }
  kernel_state_->deployment_type_ = XDeploymentType::kOpticalDisc;
  return result;
}

X_STATUS Emulator::LaunchDiscArchive(std::unique_ptr<DocumentFile> path) {
  X_STATUS result = MountPath(std::move(path), nullptr,
                              FileSignatureType::ZAR, "\\Device\\Cdrom0");
  if (XFAILED(result)) {
    return result;
  }
  std::string module_path = FindLaunchModule();
  result = CompleteLaunch("", module_path);

  if (result == X_STATUS_NOT_FOUND && !cvars::launch_module.empty()) {
    return LaunchDefaultModule("");
  }
  kernel_state_->deployment_type_ = XDeploymentType::kOpticalDisc;
  return result;
}

X_STATUS Emulator::LaunchStfsContainer(std::unique_ptr<DocumentFile> path,
                                       std::unique_ptr<DocumentFile> data_dir) {
  X_STATUS result = MountPath(std::move(path), std::move(data_dir),
                             FileSignatureType::LIVE, "\\Device\\Cdrom0");
  if (XFAILED(result)) {
    return result;
  }
  std::string module_path = FindLaunchModule();
  result = CompleteLaunch("", module_path);

  if (result == X_STATUS_NOT_FOUND && !cvars::launch_module.empty()) {
    return LaunchDefaultModule("");
  }
  kernel_state_->deployment_type_ = XDeploymentType::kDownload;
  return result;
}

#endif  // XE_PLATFORM_AX360E

X_STATUS Emulator::DataMigration(const uint64_t xuid) {
  uint32_t failure_count = 0;
  const std::string xuid_string = fmt::format("{:016X}", xuid);
  const std::string common_xuid_string = fmt::format("{:016X}", 0);
  const std::filesystem::path path_to_profile_data =
      content_root_ / xuid_string / "FFFE07D1" / "00010000" / xuid_string;
  // Filter directories inside. First we need to find any content type
  // directories.
  // Savefiles must go to user specific directory
  // Everything else goes to common
  const auto titles_to_move = xe::filesystem::FilterByName(
      xe::filesystem::ListDirectories(content_root_),
      std::regex("[A-Fa-f0-9]{8}"));

  for (const auto& title : titles_to_move) {
    if (xe::path_to_utf8(title.name) == "FFFE07D1" ||
        xe::path_to_utf8(title.name) == "00000000") {
      // SKip any dashboard/profile related data that was previously installed
      continue;
    }

    const auto content_type_dirs = xe::filesystem::FilterByName(
        xe::filesystem::ListDirectories(title.path / title.name),
        std::regex("[A-Fa-f0-9]{8}"));

    for (const auto& content_type : content_type_dirs) {
      const std::string used_xuid =
          xe::path_to_utf8(content_type.name) == "00000001"
              ? xuid_string
              : common_xuid_string;

      const auto previous_path = content_root_ / title.name / content_type.name;
      const auto path = content_root_ / used_xuid / title.name;

      if (!std::filesystem::exists(path)) {
        std::filesystem::create_directories(path);
      }

      std::error_code ec;
      std::filesystem::rename(previous_path, path / content_type.name, ec);

      if (ec) {
        failure_count++;
        XELOGW("{}: Moving from: {} to: {} failed! Error message: {} ({:08X})",
               __func__, previous_path, path / content_type.name, ec.message(),
               ec.value());
      }
    }
    // Other directories:
    // Headers - Just copy everything to both common and xuid locations
    // profile - ?
    if (std::filesystem::exists(title.path / title.name / "Headers")) {
      const auto xuid_path =
          content_root_ / xuid_string / title.name / "Headers";

      std::filesystem::create_directories(xuid_path);

      std::error_code ec;
      // Copy to specific user
      std::filesystem::copy(title.path / title.name / "Headers", xuid_path,
                            std::filesystem::copy_options::recursive |
                                std::filesystem::copy_options::skip_existing,
                            ec);
      if (ec) {
        failure_count++;
        XELOGW("{}: Copying from: {} to: {} failed! Error message: {} ({:08X})",
               __func__, title.path / title.name / "Headers", xuid_path,
               ec.message(), ec.value());
      }

      const auto header_types =
          xe::filesystem::ListDirectories(title.path / title.name / "Headers");

      if (!(header_types.size() == 1 &&
            header_types.at(0).name == "00000001")) {
        const auto common_path =
            content_root_ / common_xuid_string / title.name / "Headers";

        std::filesystem::create_directories(common_path);

        // Copy to common, skip cases where only savefile header is available
        std::filesystem::copy(title.path / title.name / "Headers", common_path,
                              std::filesystem::copy_options::recursive |
                                  std::filesystem::copy_options::skip_existing,
                              ec);
        if (ec) {
          failure_count++;
          XELOGW(
              "{}: Copying from: {} to: {} failed! Error message: {} ({:08X})",
              __func__, title.path / title.name / "Headers", common_path,
              ec.message(), ec.value());
        }
      }

      if (!ec) {
        // Remove previous directory
        std::error_code ec;
        std::filesystem::remove_all(title.path / title.name / "Headers", ec);
      }
    }

    if (std::filesystem::exists(title.path / title.name / "profile")) {
      // Find directory with previous username. There should be only one!
      const auto old_profile_data =
          xe::filesystem::ListDirectories(title.path / title.name / "profile");

      xe::filesystem::FileInfo entry_to_copy = xe::filesystem::FileInfo();
      if (old_profile_data.size() != 1) {
        for (const auto& entry : old_profile_data) {
          if (entry.name == "User") {
            entry_to_copy = entry;
          }
        }
      } else {
        entry_to_copy = old_profile_data.front();
      }

      const auto path_from =
          title.path / title.name / "profile" / entry_to_copy.name;
      std::error_code ec;
      // Move files from inside to outside for convenience
      std::filesystem::rename(path_from, path_to_profile_data / title.name, ec);
      if (ec) {
        failure_count++;
        XELOGW("{}: Moving from: {} to: {} failed! Error message: {} ({:08X})",
               __func__, path_from, path_to_profile_data / title.name,
               ec.message(), ec.value());
      } else {
        std::error_code ec;
        std::filesystem::remove_all(title.path / title.name / "profile", ec);
      }
    }

    const auto remaining_file_list =
        xe::filesystem::ListDirectories(title.path / title.name);

    if (remaining_file_list.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(title.path / title.name, ec);
    }
  }

  std::string migration_status_message =
      fmt::format("Migration finished with {} {}.", failure_count,
                  failure_count == 1 ? "error" : "errors");

  if (failure_count) {
    migration_status_message.append(
        " For more information check xenia.log file.");
  }
  new xe::ui::HostNotificationWindow(imgui_drawer_, "Migration Status",
                                     migration_status_message, 0);
  return X_STATUS_SUCCESS;
}

X_STATUS Emulator::ProcessContentPackageHeader(
    const std::filesystem::path& path, ContentInstallEntry& installation_info) {
  installation_info.name_ = "Invalid Content Package!";
  installation_info.content_type_ = XContentType::kInvalid;
  installation_info.data_installation_path_ = xe::path_to_utf8(path.filename());

  auto package = kernel_state_->content_manager()->OpenPackage(path);
  if (!package) {
    installation_info.installation_state_ = InstallState::failed;
    installation_info.installation_result_ = X_STATUS_INVALID_PARAMETER;
    installation_info.installation_error_message_ = "Cannot open package!";
    return X_STATUS_INVALID_PARAMETER;
  }

  const auto header = package->GetContainerHeader();

  if (!header || !header->content_header.is_magic_valid()) {
    installation_info.installation_state_ = InstallState::failed;
    installation_info.installation_result_ = X_STATUS_INVALID_PARAMETER;
    installation_info.installation_error_message_ = "Invalid Package Type!";
    return X_STATUS_INVALID_PARAMETER;
  }

  // Always install savefiles to user signed to slot 0.
  const auto profile =
      kernel_state_->xam_state()->profile_manager()->GetProfile(
          static_cast<uint8_t>(0));

  uint64_t xuid = header->content_metadata.profile_id;
  if (header->content_metadata.content_type == XContentType::kSavedGame &&
      profile) {
    xuid = profile->xuid();
  }

  installation_info.filename_ = path.filename();
  installation_info.data_installation_path_ =
      content_root() /
      fmt::format(
          "{:016X}/{:08X}/{:08X}/", xuid,
          header->content_metadata.execution_info.title_id.get(),
          static_cast<uint32_t>(header->content_metadata.content_type.get()));

  installation_info.header_installation_path_ =
      content_root() /
      fmt::format(
          "{:016X}/{:08X}/Headers/{:08X}/{}.header", xuid,
          header->content_metadata.execution_info.title_id.get(),
          static_cast<uint32_t>(header->content_metadata.content_type.get()),
          path.filename());

  installation_info.name_ =
      xe::to_utf8(header->content_metadata.display_name(XLanguage::kEnglish));
  installation_info.name_.append(
      fmt::format(" (filename: {})", installation_info.filename_));

  installation_info.content_type_ =
      static_cast<XContentType>(header->content_metadata.content_type);
  installation_info.content_size_ = package->GetPackageSize();
  installation_info.installation_state_ = InstallState::pending;

  installation_info.icon_ = imgui_drawer_->LoadImGuiIcon(
      std::span<const uint8_t>(header->content_metadata.title_thumbnail,
                               header->content_metadata.title_thumbnail_size));

  return X_STATUS_SUCCESS;
}

X_STATUS Emulator::InstallContentPackage(
    const std::filesystem::path& path, ContentInstallEntry& installation_info) {
  installation_info.installation_state_ = InstallState::preparing;

  auto package =
      kernel_state_->content_manager()->OpenAndMountPackage(path, "");

  if (!package) {
    installation_info.installation_state_ = InstallState::failed;
    installation_info.installation_error_message_ =
        "Device initialization failed!";
    installation_info.installation_result_ = X_STATUS_ACCESS_DENIED;
    XELOGE("Failed to initialize device");
    return X_STATUS_INVALID_PARAMETER;
  }

  if (!std::filesystem::exists(content_root())) {
    const std::error_code ec = xe::filesystem::CreateFolder(content_root());
    if (ec) {
      installation_info.installation_state_ = InstallState::failed;
      installation_info.installation_error_message_ = ec.message();
      installation_info.installation_result_ = X_STATUS_ACCESS_DENIED;
      kernel_state_->content_manager()->CloseContentByDeviceName(
          package->GetDevicePath());
      return X_STATUS_ACCESS_DENIED;
    }
  }

  const auto disk_space = std::filesystem::space(content_root());
  if (disk_space.available < installation_info.content_size_ * 1.1f) {
    installation_info.installation_state_ = InstallState::failed;
    installation_info.installation_error_message_ = "Insufficient disk space!";
    installation_info.installation_result_ = X_STATUS_DISK_FULL;
    kernel_state_->content_manager()->CloseContentByDeviceName(
        package->GetDevicePath());
    return X_STATUS_DISK_FULL;
  }

  if (std::filesystem::exists(installation_info.data_installation_path_)) {
    // TODO(Gliniak): Popup
    // Do you want to overwrite already existing data?
  } else {
    std::error_code error_code =
        xe::filesystem::CreateFolder(installation_info.data_installation_path_);
    if (error_code) {
      installation_info.installation_state_ = InstallState::failed;
      installation_info.installation_error_message_ =
          "Cannot Create Content Directory!";
      installation_info.installation_result_ = error_code.value();
      kernel_state_->content_manager()->CloseContentByDeviceName(
          package->GetDevicePath());
      return error_code.value();
    }
  }

  installation_info.installation_state_ = InstallState::installing;

  X_STATUS error_code = kernel_state_->content_manager()->InstallContentPackage(
      package,
      installation_info.data_installation_path_ / installation_info.filename_,
      installation_info.header_installation_path_,
      installation_info.currently_installed_size_);

  if (error_code != X_ERROR_SUCCESS) {
    installation_info.installation_state_ = InstallState::failed;
    installation_info.installation_error_message_ =
        "Cannot install package file!";
    installation_info.installation_result_ = error_code;
  } else {
    installation_info.installation_state_ = InstallState::installed;
    installation_info.currently_installed_size_ =
        installation_info.content_size_;
  }

  kernel_state()->BroadcastNotification(kXNotificationLiveContentInstalled, 0);

  kernel_state_->content_manager()->CloseContentByDeviceName(
      package->GetDevicePath());

  if (installation_info.content_type_ == XContentType::kProfile) {
    kernel_state_->xam_state()->profile_manager()->ReloadProfiles();
  }

  return error_code;
}

X_STATUS Emulator::ExtractContentPackage(
    const std::filesystem::path& path, ContentInstallEntry& installation_info) {
  installation_info.installation_state_ = InstallState::preparing;

  auto package =
      kernel_state_->content_manager()->OpenAndMountPackage(path, "");

  if (!package) {
    installation_info.installation_state_ = InstallState::failed;
    installation_info.installation_error_message_ = "Cannot mount package!";
    return X_STATUS_INVALID_PARAMETER;
  }

  const auto disk_space =
      std::filesystem::space(installation_info.data_installation_path_);
  if (disk_space.available < installation_info.content_size_ * 1.1f) {
    installation_info.installation_state_ = InstallState::failed;
    installation_info.installation_error_message_ = "Insufficient disk space!";
    installation_info.installation_result_ = X_STATUS_DISK_FULL;
    kernel_state_->content_manager()->CloseContentByDeviceName(
        package->GetDevicePath());
    return X_STATUS_DISK_FULL;
  }

  installation_info.installation_state_ = InstallState::installing;

  X_STATUS error_code = kernel_state_->content_manager()->InstallContentPackage(
      package,
      installation_info.data_installation_path_ / installation_info.filename_,
      installation_info.header_installation_path_,
      installation_info.currently_installed_size_, true);

  installation_info.installation_result_ = error_code;
  installation_info.installation_state_ = error_code == X_STATUS_SUCCESS
                                              ? InstallState::installed
                                              : InstallState::failed;

  if (installation_info.currently_installed_size_ < package->GetPackageSize() &&
      error_code == X_STATUS_SUCCESS) {
    installation_info.currently_installed_size_ = package->GetPackageSize();
  }

  kernel_state_->content_manager()->CloseContentByDeviceName(
      package->GetDevicePath());

  return error_code;
}

X_STATUS Emulator::ExtractZarchivePackage(
    const std::filesystem::path& path,
    const std::filesystem::path& extract_dir) {
  std::unique_ptr<vfs::Device> device =
      std::make_unique<vfs::DiscZarchiveDevice>("", path);
  if (!device->Initialize()) {
    XELOGE("Failed to initialize device");
    return X_STATUS_INVALID_PARAMETER;
  }

  if (std::filesystem::exists(extract_dir)) {
    // TODO(Gliniak): Popup
    // Do you want to overwrite already existing data?
  } else {
    std::error_code error_code;
    std::filesystem::create_directories(extract_dir, error_code);
    if (error_code) {
      return error_code.value();
    }
  }

  uint64_t progress = 0;
  return vfs::VirtualFileSystem::ExtractDeviceFiles(device.get(), extract_dir,
                                                    progress);
}

X_STATUS Emulator::CreateZarchivePackage(
    const std::filesystem::path& inputDirectory,
    const std::filesystem::path& outputFile) {
  std::vector<uint8_t> buffer;
  buffer.resize(64 * 1024);

  std::error_code ec;
  PackContext packContext;
  packContext.outputFilePath = outputFile;

  ZArchiveWriter zWriter(
      [](int32_t partIndex, void* ctx) {
        PackContext* packContext = reinterpret_cast<PackContext*>(ctx);
        packContext->currentOutputFile =
            std::ofstream(packContext->outputFilePath, std::ios::binary);

        if (!packContext->currentOutputFile.is_open()) {
          XELOGI("Failed to create output file: {}\n",
                 packContext->outputFilePath.string());
          packContext->hasError = true;
        }
      },
      [](const void* data, size_t length, void* ctx) {
        PackContext* packContext = reinterpret_cast<PackContext*>(ctx);
        packContext->currentOutputFile.write(
            reinterpret_cast<const char*>(data), length);
      },
      &packContext);

  if (packContext.hasError) {
    return X_STATUS_UNSUCCESSFUL;
  }

  for (auto const& dirEntry :
       std::filesystem::recursive_directory_iterator(inputDirectory)) {
    std::filesystem::path pathEntry =
        std::filesystem::relative(dirEntry.path(), inputDirectory, ec);

    if (ec) {
      XELOGI("Failed to get relative path {}\n", pathEntry.string());
      return X_STATUS_UNSUCCESSFUL;
    }

    if (dirEntry.is_directory()) {
      if (!zWriter.MakeDir(pathEntry.generic_string().c_str(), false)) {
        XELOGI("Failed to create directory {}\n", pathEntry.string());
        return X_STATUS_UNSUCCESSFUL;
      }
    } else if (dirEntry.is_regular_file()) {
      // Don't pack itself to prevent infinite packing.
      if (dirEntry == outputFile) {
        continue;
      }

      XELOGI("Adding file: {}\n", pathEntry.string());

      if (!zWriter.StartNewFile(pathEntry.generic_string().c_str())) {
        XELOGI("Failed to create archive file {}\n", pathEntry.string());
        return X_STATUS_UNSUCCESSFUL;
      }

      std::filesystem::path file_to_pack_path = inputDirectory / pathEntry;
      FILE* file = xe::filesystem::OpenFile(file_to_pack_path, "rb");

      if (!file) {
        XELOGI("Failed to open input file {}\n", pathEntry.string());
        return X_STATUS_UNSUCCESSFUL;
      }

      const uint64_t file_size = std::filesystem::file_size(file_to_pack_path);
      uint64_t total_bytes_read = 0;

      while (total_bytes_read < file_size) {
        uint64_t bytes_read = fread(buffer.data(), 1, buffer.size(), file);

        total_bytes_read += bytes_read;

        zWriter.AppendData(buffer.data(), bytes_read);
      }

      fclose(file);
    }

    if (packContext.hasError) {
      return X_STATUS_UNSUCCESSFUL;
    }
  }

  zWriter.Finalize();

  return X_STATUS_SUCCESS;
}

#if XE_PLATFORM_AX360E || XE_PLATFORM_WIN32
// ---------------------------------------------------------------------
// Savestate orchestration (Android 协作停靠 + Windows/x64 同款)。
//
// There is no win32-style stack walker on Android, so threads cannot be
// stepped to a guest safe point from the outside. Instead every guest thread
// is frozen at one of these points:
//   1. Parked at a guest-to-host thunk entry: the thunk spills the live JIT
//      register state into the backend context and self-suspends when the
//      global park flag is set (A64Backend::SavestateParkHost /
//      X64Backend::SavestateParkHost).
//   2. Suspended while inside host code entered via the thunk
//      (host_call_depth > 0): the thunk has already spilled the register
//      state, and holding the global lock while suspending guarantees the
//      thread is not inside a critical region.
// (Windows) x64 后端实现了同构的停靠(经 Backend 虚接口),桌面存/读档在
// 后端支持时走这条协作路径,取代有"步进期间跑真实 guest 代码"固有风险的
// 挂起+步进路径(压测实测会崩,见 t/stress_savestate.sh 记录)。
namespace {

struct FrozenThreads {
  std::vector<kernel::XThread*> parked;
  std::vector<kernel::XThread*> host_suspended;
};

// Pause the subsystem workers for a savestate, retrying while the
// audio worker executes long guest callbacks (FMV mix): a single 3s miss
// must not abort the save/restore - during playback it can occupy the
// worker for seconds at a stretch, which made boot-from-save silently
// behave like a fresh launch.
bool PauseSubsystemsForSavestate(Emulator* emulator) {
  // FMV audio callbacks can run for a long stretch; keep retrying for up to
  // ~60s (the UI shows a progress dialog meanwhile).
  for (int attempt = 0; attempt < 20; ++attempt) {
    if (emulator->audio_system()->Pause()) {
      if (emulator->graphics_system()->Pause()) {
        return true;
      }
      emulator->graphics_system()->Resume();
      emulator->audio_system()->Resume();
    }
    XELOGW("savestate: subsystem workers busy (attempt {}/20); retrying",
           attempt + 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(3000));
  }
  return false;
}

#if XE_PLATFORM_AX360E
// /proc/self/maps 的一次快照：把宿主地址写成“映射的文件名+文件内偏移”
// （拿带符号的库离线就能对上函数），并判断一段地址此刻是否可读。存档
// 诊断可能在别的线程被挂着时跑，所以不用 dladdr、pthread_getattr_np
// 这些要等加载器锁的办法。
class HostMemoryMap {
 public:
  HostMemoryMap() {
    std::FILE* maps = std::fopen("/proc/self/maps", "r");
    if (!maps) {
      return;
    }
    char line[1024];
    while (std::fgets(line, sizeof(line), maps)) {
      Entry entry{};
      unsigned long long start = 0, end = 0, offset = 0;
      int path_start = 0;
      if (std::sscanf(line, "%llx-%llx %7s %llx %x:%x %lu %n", &start, &end,
                     entry.perms, &offset, &entry.dev_major, &entry.dev_minor,
                     &entry.inode, &path_start) < 7) {
        continue;
      }
      entry.start = start;
      entry.end = end;
      entry.offset = offset;
      entry.readable = entry.perms[0] == 'r';
      std::string path = path_start > 0 ? std::string(line + path_start) : "";
      while (!path.empty() && (path.back() == '\n' || path.back() == '\r' ||
                               path.back() == ' ')) {
        path.pop_back();
      }
      const size_t slash = path.rfind('/');
      entry.name = slash == std::string::npos ? path : path.substr(slash + 1);
      entries_.push_back(entry);
    }
    std::fclose(maps);
  }

  std::string Describe(uint64_t address) const {
    const Entry* entry = Find(address, 1);
    if (!entry) {
      return fmt::format("{:016X} (unmapped)", address);
    }
    return fmt::format("{}+{:X}", entry->name, address - entry->start +
                                                 entry->offset);
  }

  // [address, address+size) 整段都能读。
  bool Readable(uint64_t address, size_t size) const {
    if (address > UINT64_MAX - size) {
      return false;
    }
    return Find(address, size) != nullptr;
  }

 private:
  struct Entry {
    uint64_t start = 0;
    uint64_t end = 0;
    uint64_t offset = 0;
    unsigned int dev_major = 0;
    unsigned int dev_minor = 0;
    unsigned long inode = 0;
    char perms[8] = {0};
    bool readable = false;
    std::string name;
  };

  const Entry* Find(uint64_t address, size_t size) const {
    for (const Entry& entry : entries_) {
      if (address >= entry.start && address < entry.end) {
        if (address + size <= entry.end && entry.readable) {
          return &entry;
        }
        return nullptr;
      }
    }
    return nullptr;
  }

  std::vector<Entry> entries_;
};

// 被挂起线程的宿主栈：从它被打断时的帧指针沿链取各层的返回地址（a64
// 帧布局：[x29] 是上一层的 x29，[x29+8] 是返回地址），从里向外排。每一步
// 都先确认那两个字节能读、指针只往栈顶方向走，链一断就停，所以读到
// JIT 代码（没有帧指针）或坏链也不会出事。|frame_pointer| 是 0 时只返回
// 空串。
std::string HostBacktrace(const HostMemoryMap& map, uint64_t frame_pointer,
                          size_t max_frames) {
  std::string out;
  uint64_t fp = frame_pointer;
  for (size_t i = 0; i < max_frames; ++i) {
    if (fp < 16 || (fp & 15) || !map.Readable(fp, 16)) {
      break;
    }
    const uint64_t next_fp = *reinterpret_cast<const uint64_t*>(fp);
    const uint64_t return_address = *reinterpret_cast<const uint64_t*>(fp + 8);
    fmt::format_to(std::back_inserter(out), " <-{}",
                   map.Describe(return_address));
    // 单个栈帧不会超过 16MB；越界的“上一层”是坏链。
    if (next_fp <= fp || next_fp - fp > (uint64_t(1) << 24)) {
      break;
    }
    fp = next_fp;
  }
  return out;
}

void ThawGuestThreads(cpu::backend::a64::A64Backend* a64_backend,
                            kernel::KernelState* kernel_state,
                            FrozenThreads& frozen);
void AbortPark(
    const std::vector<xe::kernel::object_ref<xe::kernel::XThread>>& threads);

bool FreezeGuestThreads(cpu::backend::a64::A64Backend* a64_backend,
                              kernel::KernelState* kernel_state,
                              FrozenThreads& frozen,
                              global_unique_lock_type& out_lock,
                              kernel::XThread* exclude_thread = nullptr) {
  auto* park_flag = &cpu::backend::a64::A64Backend::g_savestate_park_flag;

  const auto now = [] { return std::chrono::steady_clock::now(); };

  // A thread suspended while running pure guest code has no valid register
  // spill (spills only happen at thunk entries), so the whole freeze must be
  // retried. Suspension is signal-based and asynchronous: after Suspend()
  // returns the thread may still run for a moment (and leave the thunk,
  // dropping host_call_depth to 0) before it actually freezes. Detect the
  // real freeze via the PC the suspend signal handler records, then re-check
  // the spill state of the now-frozen thread.
  for (int attempt = 0; attempt < 6; ++attempt) {
    park_flag->store(1, std::memory_order_release);
    // New park generation: late arrivals from the previous freeze
    // (flag read before the last clear) are rejected by SavestateParkHost.
    cpu::backend::a64::A64Backend::g_savestate_park_gen.fetch_add(
        1, std::memory_order_acq_rel);

    auto threads =
        kernel_state->object_table()->GetObjectsByType<kernel::XThread>(
            kernel::XObject::Type::Thread);

    const auto park_deadline = now() + std::chrono::seconds(6);

    // Phase 1: wait until every running guest thread is either parked at a
    // thunk entry or inside host code entered via the thunk.
    bool phase1_ok = false;
    while (true) {
      bool all_ok = true;
      for (auto thread : threads) {
        if (!thread->is_guest_thread() || !thread->is_running()) {
          continue;
        }
        // The caller may itself be a guest thread (Emulator::Pause
        // from the exception callback): it is already stopped in host code
        // and must not be waited for.
        if (exclude_thread && thread.get() == exclude_thread) {
          continue;
        }
        auto* bc = a64_backend->BackendContextForGuestContext(
            thread->thread_state()->context());
        if (bc->savestate_parked.load(std::memory_order_acquire)) {
          continue;
        }
        if (bc->host_call_depth != 0) {
          continue;
        }
        all_ok = false;
        break;
      }
      if (all_ok) {
        phase1_ok = true;
        break;
      }
      if (now() > park_deadline) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (!phase1_ok) {
      for (auto thread : threads) {
        if (!thread->is_guest_thread() || !thread->is_running()) {
          continue;
        }
        auto* dbc = a64_backend->BackendContextForGuestContext(
            thread->thread_state()->context());
        const bool parked =
            dbc->savestate_parked.load(std::memory_order_acquire) != 0;
        XELOGE(
            "unparked thread {:08X} '{}' parked={} depth={} "
            "ctx_lr={:08X}",
            thread->handle(), thread->name(), parked, dbc->host_call_depth,
            static_cast<uint32_t>(thread->thread_state()->context()->lr));
        // Diagnostic: a thread stuck in pure guest code (depth==0,
        // not parked) never reaches a guest->host thunk. Briefly suspend it to
        // capture the interrupted host PC and map it back to a guest PC so we
        // can see exactly which guest code is spinning.
        if (!parked && dbc->host_call_depth == 0) {
          auto* host_thread = thread->thread();
          const uint32_t old_seq = host_thread->suspended_interrupt_seq();
          uint32_t previous_suspend_count = 0;
          host_thread->Suspend(&previous_suspend_count);
          const auto diag_deadline = now() + std::chrono::seconds(2);
          while (previous_suspend_count == 0 &&
                 host_thread->suspended_interrupt_seq() == old_seq &&
                 now() < diag_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
          }
          const uint64_t host_pc = host_thread->suspended_interrupted_pc();
          const uint32_t guest_pc =
              a64_backend->SavestateHostLrToGuestPc(host_pc);
          // 线程还挂着，现在沿它的帧指针链取宿主栈。
          HostMemoryMap host_map;
          const std::string host_stack = HostBacktrace(
              host_map, host_thread->suspended_interrupted_fp(), 24);
          XELOGE(
              "stuck thread {:08X} '{}' host_pc={} host_lr={} "
              "guest_pc={:08X} ctx_lr={:08X} host_stack={}",
              thread->handle(), thread->name(), host_map.Describe(host_pc),
              host_map.Describe(host_thread->suspended_interrupted_lr()),
              guest_pc,
              static_cast<uint32_t>(thread->thread_state()->context()->lr),
              host_stack.empty() ? "(no frame chain)" : host_stack);
          host_thread->Resume(nullptr);
        }
      }
      if (kernel_state->scheduler()) {
        kernel_state->scheduler()->DumpForDiagnostics("savestate park timeout");
      }
      AbortPark(threads);
      if (attempt + 1 < 6) {
        // A guest thread is spinning in pure JIT code (a guest-side
        // wait loop) and never reaches a guest->host thunk while its peers are
        // parked. Resume everything, let the title run freely for a moment so
        // the spinner's wait is satisfied and it moves on, then retry the park.
        XELOGW(
            "savestate: park timeout on attempt {}, running the game "
            "and retrying",
            attempt);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        continue;
      }
      XELOGE(
          "savestate: timed out waiting for guest threads to park");
      return false;
    }

    // Phase 2: grab the global lock (making sure nobody holds it), then freeze
    // every guest thread that did not park itself. Holding the lock guarantees
    // those threads are not inside a critical region.
    XELOGI("freeze attempt {}: phase1 parked, acquiring global lock",
           attempt);
    auto lock = global_critical_region::AcquireDeferred();
    const auto lock_deadline = now() + std::chrono::seconds(30);
    while (!lock.try_lock()) {
      if (now() > lock_deadline) {
        AbortPark(threads);
        XELOGE("savestate: timed out acquiring the global lock");
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    XELOGI("freeze attempt {}: global lock acquired, suspending threads",
           attempt);
    bool unsafe_freeze = false;
    for (auto thread : threads) {
      if (!thread->is_running()) {
        continue;
      }
      // Host threads that execute guest code (Kernel Dispatch
      // running deferred overlapped callbacks, the GPU frame limiter, ...)
      // must ALSO stop during the freeze: they would otherwise mutate guest
      // state concurrently with the frozen snapshot (observed as an instant,
      // pause-length-independent corruption during FMV/loading - black
      // screen at the next transition).
      if (!thread->is_guest_thread()) {
        if (thread->can_debugger_suspend() &&
            thread.get() != exclude_thread) {
          auto* host_thread = thread->thread();
          if (host_thread) {
            host_thread->Suspend(nullptr);
            frozen.host_suspended.push_back(thread.get());
          }
        }
        continue;
      }
      if (exclude_thread && thread.get() == exclude_thread) {
        continue;
      }
      auto* bc = a64_backend->BackendContextForGuestContext(
          thread->thread_state()->context());
      if (bc->savestate_parked.load(std::memory_order_acquire)) {
        frozen.parked.push_back(thread.get());
        continue;
      }
      auto* host_thread = thread->thread();
      // 等挂起信号处理函数真的跑过（线程确实停下来了）要比较这个序号：
      // 线程两次冻结时多半停在同一个等待里，被打断的 PC 根本不会变，
      // 拿 PC 比较的话每条线程都要白等到超时（读档因此多等二三十秒）。
      const uint32_t old_seq = host_thread->suspended_interrupt_seq();
      uint32_t previous_suspend_count = 0;
      host_thread->Suspend(&previous_suspend_count);
      if (previous_suspend_count == 0) {
        const auto freeze_deadline = now() + std::chrono::seconds(2);
        while (host_thread->suspended_interrupt_seq() == old_seq &&
               now() < freeze_deadline) {
          std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
      }
      // Now the thread is frozen (or the wait timed out): re-check its spill
      // state. Only host-side freezes carry a valid register spill.
      if (bc->savestate_parked.load(std::memory_order_acquire) ||
          bc->host_call_depth != 0) {
        frozen.host_suspended.push_back(thread.get());
      } else {
        XELOGW(
            "thread {:08X} '{}' froze in pure guest code; retrying "
            "freeze",
            thread->handle(), thread->name());
        frozen.host_suspended.push_back(thread.get());
        unsafe_freeze = true;
      }
    }

    // Post-freeze verification: threads created while the creator
    // was frozen mid-XThread::Create (host thread already launched) run wild
    // during the frozen world and corrupt state. Re-scan and treat any
    // running guest thread that is neither parked nor recorded as frozen as
    // an unsafe freeze (retry).
    {
      auto verify = kernel_state->object_table()
                        ->GetObjectsByType<kernel::XThread>(
                            kernel::XObject::Type::Thread);
      std::unordered_set<const kernel::XThread*> frozen_set;
      for (auto t : frozen.parked) frozen_set.insert(t);
      for (auto t : frozen.host_suspended) frozen_set.insert(t);
      for (auto thread : verify) {
        if (!thread->is_guest_thread() || !thread->is_running() ||
            !thread->thread_state()) {
          continue;
        }
        if (frozen_set.count(thread.get())) {
          continue;
        }
        auto* vbc = a64_backend->BackendContextForGuestContext(
            thread->thread_state()->context());
        if (!vbc->savestate_parked.load(std::memory_order_acquire) &&
            vbc->host_call_depth == 0) {
          // Running pure guest code, un-frozen (a newcomer) - retry.
          XELOGW("freeze verify: uncaught running thread {:08X}; "
                 "retrying",
                 thread->handle());
          unsafe_freeze = true;
          break;
        }
        // Inside host code but unrecorded: freeze it now.
        if (!vbc->savestate_parked.load(std::memory_order_acquire)) {
          thread->thread()->Suspend(nullptr);
          frozen.host_suspended.push_back(thread.get());
        }
      }
    }

    if (unsafe_freeze) {
      // Undo everything and let the game run again so the offending threads
      // can reach a thunk entry on the next attempt.
      lock.unlock();
      ThawGuestThreads(a64_backend, kernel_state, frozen);
      frozen.parked.clear();
      frozen.host_suspended.clear();
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      continue;
    }

    out_lock = std::move(lock);
    XELOGI("freeze attempt {}: all threads frozen", attempt);
    return true;
  }

  park_flag->store(0, std::memory_order_release);
  XELOGE("savestate: could not freeze guest threads safely");
  return false;
}

// Autopsy for a wedged game: when a pause aborts (subsystem worker
// stuck in a guest callback => game logic dead), briefly suspend every
// running guest thread, map its PC back to a guest address and log it.
void DumpGuestThreadPCs(cpu::backend::a64::A64Backend* a64_backend,
                              kernel::KernelState* kernel_state) {
  auto threads = kernel_state->object_table()->GetObjectsByType<kernel::XThread>(
      kernel::XObject::Type::Thread);
  for (auto thread : threads) {
    if (!thread->is_guest_thread()) {
      continue;
    }
    if (!thread->is_running()) {
      // Dead-but-registered threads: a producer that exited without
      // signaling its consumers would wedge the whole game.
      XELOGW("ax360e dump: thread {:08X} EXITED (guest)", thread->handle());
      continue;
    }
    if (!thread->thread()) {
      continue;
    }
    auto* host_thread = thread->thread();
    const uint64_t old_pc = host_thread->suspended_interrupted_pc();
    // Guest-side context: lr = which guest call site we're inside, r3 often
    // carries the handle/object the wait is on.
    uint32_t guest_lr = 0, guest_r3 = 0, guest_r4 = 0, guest_r5 = 0;
    if (thread->thread_state() && thread->thread_state()->context()) {
      guest_lr = static_cast<uint32_t>(
          thread->thread_state()->context()->lr);
      guest_r3 = static_cast<uint32_t>(
          thread->thread_state()->context()->r[3]);
      guest_r4 = static_cast<uint32_t>(
          thread->thread_state()->context()->r[4]);
      guest_r5 = static_cast<uint32_t>(
          thread->thread_state()->context()->r[5]);
    }
    host_thread->Suspend(nullptr);
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    const uint64_t pc = host_thread->suspended_interrupted_pc();
    host_thread->Resume(nullptr);
    const uint32_t guest_pc = a64_backend->SavestateHostLrToGuestPc(pc);
    // Resolve r3 when it looks like a kernel handle: what object is this
    // thread (likely) waiting on?
#if 0
    const char* wait_obj = "";
    if (guest_r3 >= 0xF8000000) {
      auto obj = kernel_state->object_table()->LookupObject<kernel::XObject>(
          guest_r3, true);
      if (obj) {
        static const char* kTypeNames[] = {
            "Undefined", "Enumerator", "Event",     "File",
            "IOCompletion", "Module",   "Mutant",    "NotifyListener",
            "Semaphore",  "Session",   "Socket",    "SymbolicLink",
            "Thread",     "Timer",     "Device"};
        unsigned t = static_cast<unsigned>(obj->type());
        wait_obj = t < 15 ? kTypeNames[t] : "?";
        // For events: is the object signaled RIGHT NOW? A signaled
        // event with a still-waiting waiter = lost wakeup in the host wait;
        // unsignaled = nobody ever set it (producer wedged/dead).
        if (obj->type() == kernel::XObject::Type::Event) {
          auto* ev = static_cast<kernel::XEvent*>(obj.get());
          wait_obj = ev->IsHostSignaled() ? "Event[SIG]" : "Event[clear]";
        }
      } else {
        wait_obj = "<dead handle>";
      }
    }
    // Also resolve r4 as a handle when it looks like one.
    const char* wait_obj4 = "";
    if (guest_r4 >= 0xF8000000) {
      auto obj4 = kernel_state->object_table()->LookupObject<kernel::XObject>(
          guest_r4, true);
      wait_obj4 = obj4 ? "<r4 obj>" : "";
    }
    XELOGW("ax360e dump: thread {:08X}{} host_pc={:016X} guest_pc={:08X} "
           "ctx_lr={:08X} r3={:08X} r4={:08X} r5={:08X} {}{}",
           thread->handle(), thread->is_guest_thread() ? "" : " <host>",
           pc, guest_pc, guest_lr, guest_r3, guest_r4, guest_r5, wait_obj,
           wait_obj4);
#endif
    // PCR -> KTHREAD chain sanity for this thread: the game reads
    // r13=PCR, [PCR+0x100]=KTHREAD, then KTHREAD+0x58 (tick/clock used by
    // spin-waiters) and +0x14C (thread id). A stale chain after restore
    // freezes guest spin-wait clocks.
    if (thread->pcr_ptr()) {
      const auto* pcr_u32 = kernel_state->memory()->TranslateVirtual<
          const uint32_t*>(thread->pcr_ptr() + 0x100);
      if (pcr_u32) {
        const uint32_t kthread_ptr = xe::load_and_swap<uint32_t>(pcr_u32);
        const auto* kt = kernel_state->memory()->TranslateVirtual<const uint8_t*>(
            kthread_ptr);
        if (kt) {
          const uint32_t tid = xe::load_and_swap<uint32_t>(kt + 0x14C);
          const uint32_t clock = xe::load_and_swap<uint32_t>(kt + 0x58);
          XELOGW("ax360e dump: thread {:08X} pcr={:08X} pcr.cur_thread={:08X} "
                 "guest_object={:08X} kthread.tid={:X} kthread.clock58={:X}",
                 thread->handle(), thread->pcr_ptr(), kthread_ptr,
                 thread->guest_object(), tid, clock);
        } else {
          XELOGW("ax360e dump: thread {:08X} pcr={:08X} pcr.cur_thread={:08X} "
                 "-> UNMAPPED",
                 thread->handle(), thread->pcr_ptr(), kthread_ptr);
        }
      }
    }
  }
}
void ThawGuestThreads(cpu::backend::a64::A64Backend* a64_backend,
                            kernel::KernelState* kernel_state,
                            FrozenThreads& frozen) {
  // Clear the park flag BEFORE resuming anything: a host-suspended
  // thread resumed while the flag is still set would run to the next
  // guest-to-host thunk, see the flag, self-park AGAIN - after this function
  // already walked the parked list - and stay suspended forever (observed as
  // an instant, timing-dependent game wedge after any pause: one stranded
  // producer leaves every consumer waiting on clear events).
  cpu::backend::a64::A64Backend::g_savestate_park_flag.store(
      0, std::memory_order_release);
  // Bump the generation AFTER clearing the flag: any thread still
  // holding flag=1 of the old generation now fails the gen check and never
  // suspends.
  cpu::backend::a64::A64Backend::g_savestate_park_gen.fetch_add(
      1, std::memory_order_acq_rel);
  for (auto thread : frozen.host_suspended) {
    thread->thread()->Resume(nullptr);
  }
  for (auto thread : frozen.parked) {
    thread->thread()->Resume(nullptr);
  }

  // A thread that read the park flag (=1) just before the clear
  // above may self-park right AFTER the two list walks - stranding itself.
  // Sweep until no guest thread is left in the parked state; with the flag
  // now clear, every woken thread leaves SavestateParkHost without
  // re-parking, so the sweep converges.
  for (int sweep = 0; sweep < 50; ++sweep) {
    bool any_parked = false;
    auto threads =
        kernel_state->object_table()->GetObjectsByType<kernel::XThread>(
            kernel::XObject::Type::Thread);
    for (auto thread : threads) {
      // Arm the one-shot grace for every guest thread at thaw.
      thread->reset_thaw_grace();
      if (!thread->is_guest_thread() || !thread->is_running() ||
          !thread->thread_state() || !thread->thread()) {
        continue;
      }
      auto* bc = a64_backend->BackendContextForGuestContext(
          thread->thread_state()->context());
      if (bc->savestate_parked.load(std::memory_order_acquire)) {
        any_parked = true;
        thread->thread()->Resume(nullptr);
      }
    }
    if (!any_parked) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(4));
  }

  // Open the thaw grace window. ONE-SHOT per thread (see
  // XThread::consume_thaw_grace): the first timed wait of each thread
  // after the thaw returns TIMEOUT at once - one fast poll iteration for
  // realignment. A continuous window let queue-worker threads burn their
  // work queues at full speed and exit (audio producers terminated right
  // after restore, leaving every game silent).
  kernel::thaw_grace_deadline_host_ms.store(
      static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now().time_since_epoch())
              .count()) +
          3000,
      std::memory_order_release);
}

// Failure-path cleanup: threads that already parked themselves must
// be woken again even when the freeze aborts, otherwise they stay suspended
// forever and the game loses them (audio/vsync/main threads).
void AbortPark(
    const std::vector<xe::kernel::object_ref<xe::kernel::XThread>>& threads) {
  cpu::backend::a64::A64Backend::g_savestate_park_flag.store(
      0, std::memory_order_release);
  cpu::backend::a64::A64Backend::g_savestate_park_gen.fetch_add(
      1, std::memory_order_acq_rel);
  for (auto thread : threads) {
    if (!thread->is_guest_thread() || !thread->is_running()) {
      continue;
    }
    if (thread->thread_state() &&
        thread->thread_state()->context()) {
      // A parked thread is self-suspended inside SavestateParkHost; resume it.
      // Resuming a non-parked thread here would be wrong, so check the flag
      // first (it is cleared by the park host only after waking up, so a
      // still-parked thread reads 1).
      auto* bc = static_cast<cpu::backend::a64::A64Backend*>(
                     thread->emulator()->processor()->backend())
                     ->BackendContextForGuestContext(
                         thread->thread_state()->context());
      if (bc->savestate_parked.load(std::memory_order_acquire)) {
        thread->thread()->Resume(nullptr);
      }
    }
  }
}

#endif  // XE_PLATFORM_AX360E

#if XE_PLATFORM_WIN32
// (Windows) x64 协作停靠式冻结编排(经 Backend 虚接口,镜像上方 A64 版):
// 阶段 1 置停靠旗标并等待所有运行中的 guest 线程停靠(thunk/函数入口)
// 或进入宿主代码(host_call_depth>0);阶段 2 拿全局锁后挂起宿主代码中的
// 线程与相关宿主 worker。x64 的 SuspendThread 立即生效(无 A64 信号异步
// 窗口),挂起后直接复查停靠状态即可。

void ThawGuestThreadsGeneric(cpu::backend::Backend* backend,
                                   kernel::KernelState* kernel_state,
                                   FrozenThreads& frozen) {
  // 先清旗标再唤醒:旗标仍置位时被唤醒的线程会跑到下一个 thunk 又自停靠,
  // 错过本函数的唤醒列表后永远挂起(A64 实测的定时性整机卡死)。
  backend->savestate_park_flag()->store(0, std::memory_order_release);
  backend->savestate_park_gen()->fetch_add(1, std::memory_order_acq_rel);
  for (auto thread : frozen.host_suspended) {
    if (thread->thread()) {
      thread->thread()->Resume(nullptr);
    }
  }
  for (auto thread : frozen.parked) {
    if (thread->thread()) {
      thread->thread()->Resume(nullptr);
    }
  }
  // 刚读到旗标=1 的线程可能在清零后、列表遍历后才到达停靠点:反复清扫,
  // 直到没有 guest 线程处于停靠态(旗标已清,唤醒后不会再停靠,收敛)。
  for (int sweep = 0; sweep < 50; ++sweep) {
    bool any_parked = false;
    auto threads =
        kernel_state->object_table()->GetObjectsByType<kernel::XThread>(
            kernel::XObject::Type::Thread);
    for (auto thread : threads) {
      if (!thread->is_guest_thread() || !thread->is_running() ||
          !thread->thread_state() || !thread->thread()) {
        continue;
      }
      auto st = backend->savestate_thread(thread->thread_state()->context());
      if (st.parked && st.parked->load(std::memory_order_acquire)) {
        any_parked = true;
        thread->thread()->Resume(nullptr);
      }
    }
    if (!any_parked) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(4));
  }
}

void AbortParkGeneric(
    cpu::backend::Backend* backend,
    const std::vector<xe::kernel::object_ref<xe::kernel::XThread>>& threads) {
  backend->savestate_park_flag()->store(0, std::memory_order_release);
  backend->savestate_park_gen()->fetch_add(1, std::memory_order_acq_rel);
  for (auto thread : threads) {
    if (!thread->is_guest_thread() || !thread->is_running()) {
      continue;
    }
    if (thread->thread_state() && thread->thread_state()->context() &&
        thread->thread()) {
      auto st = backend->savestate_thread(thread->thread_state()->context());
      if (st.parked && st.parked->load(std::memory_order_acquire)) {
        thread->thread()->Resume(nullptr);
      }
    }
  }
}

bool FreezeGuestThreadsGeneric(cpu::backend::Backend* backend,
                                     kernel::KernelState* kernel_state,
                                     FrozenThreads& frozen,
                                     global_unique_lock_type& out_lock) {
  auto* park_flag = backend->savestate_park_flag();
  auto* park_gen = backend->savestate_park_gen();
  const auto now = [] { return std::chrono::steady_clock::now(); };

  // 纯 guest 代码中被挂起的线程没有有效寄存器溢出(溢出只在 thunk 入口发
  // 生),必须整轮重试:短暂放开让游戏跑一会儿,自旋等待得到满足后再停。
  for (int attempt = 0; attempt < 6; ++attempt) {
    park_flag->store(1, std::memory_order_release);
    park_gen->fetch_add(1, std::memory_order_acq_rel);

    auto threads =
        kernel_state->object_table()->GetObjectsByType<kernel::XThread>(
            kernel::XObject::Type::Thread);
    const auto park_deadline = now() + std::chrono::seconds(6);

    // 阶段 1:等待每个运行中的 guest 线程停靠或进入宿主代码。
    bool phase1_ok = false;
    while (true) {
      bool all_ok = true;
      for (auto thread : threads) {
        if (!thread->is_guest_thread() || !thread->is_running() ||
            !thread->thread_state()) {
          continue;
        }
        auto st = backend->savestate_thread(thread->thread_state()->context());
        if (st.parked && st.parked->load(std::memory_order_acquire)) {
          continue;
        }
        if (st.host_call_depth && *st.host_call_depth != 0) {
          continue;
        }
        all_ok = false;
        break;
      }
      if (all_ok) {
        phase1_ok = true;
        break;
      }
      if (now() > park_deadline) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (!phase1_ok) {
      for (auto thread : threads) {
        if (!thread->is_guest_thread() || !thread->is_running() ||
            !thread->thread_state()) {
          continue;
        }
        auto st = backend->savestate_thread(thread->thread_state()->context());
        XELOGW(
            "(x64 freeze) unparked thread {:08X} '{}' parked={} depth={}",
            thread->handle(), thread->name(),
            st.parked && st.parked->load(std::memory_order_acquire),
            st.host_call_depth ? *st.host_call_depth : -1);
      }
      if (kernel_state->scheduler()) {
        kernel_state->scheduler()->DumpForDiagnostics("savestate park timeout");
      }
      AbortParkGeneric(backend, threads);
      if (attempt + 1 < 6) {
        XELOGW(
            "(x64 freeze) park timeout on attempt {}, running the game and "
            "retrying",
            attempt);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        continue;
      }
      XELOGE("(x64 freeze) timed out waiting for guest threads to park");
      return false;
    }

    // 阶段 2:拿全局锁(保证没人持有),挂起未自停靠的线程。
    auto lock = global_critical_region::AcquireDeferred();
    const auto lock_deadline = now() + std::chrono::seconds(30);
    while (!lock.try_lock()) {
      if (now() > lock_deadline) {
        AbortParkGeneric(backend, threads);
        XELOGE("(x64 freeze) timed out acquiring the global lock");
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    bool unsafe_freeze = false;
    for (auto thread : threads) {
      if (!thread->is_running()) {
        continue;
      }
      // 会执行 guest 代码的宿主 worker(Kernel Dispatch 等)也必须停:
      // 否则它们会在冻结快照期间并发修改 guest 状态。
      if (!thread->is_guest_thread()) {
        if (thread->can_debugger_suspend() && thread->thread()) {
          thread->thread()->Suspend(nullptr);
          frozen.host_suspended.push_back(thread.get());
        }
        continue;
      }
      auto st = backend->savestate_thread(thread->thread_state()->context());
      if (st.parked && st.parked->load(std::memory_order_acquire)) {
        frozen.parked.push_back(thread.get());
        continue;
      }
      thread->thread()->Suspend(nullptr);
      // 挂起后复查:仅"停靠或宿主代码中"的冻结携带有效寄存器溢出。
      st = backend->savestate_thread(thread->thread_state()->context());
      if ((st.parked && st.parked->load(std::memory_order_acquire)) ||
          (st.host_call_depth && *st.host_call_depth != 0)) {
        frozen.host_suspended.push_back(thread.get());
      } else {
        XELOGW(
            "(x64 freeze) thread {:08X} '{}' froze in pure guest code; "
            "retrying freeze",
            thread->handle(), thread->name());
        frozen.host_suspended.push_back(thread.get());
        unsafe_freeze = true;
      }
    }

    // 冻结后校验:冻结期间新出现且未被记录的运行中线程 → 整轮重试。
    {
      auto verify = kernel_state->object_table()
                        ->GetObjectsByType<kernel::XThread>(
                            kernel::XObject::Type::Thread);
      std::unordered_set<const kernel::XThread*> frozen_set;
      for (auto t : frozen.parked) frozen_set.insert(t);
      for (auto t : frozen.host_suspended) frozen_set.insert(t);
      for (auto thread : verify) {
        if (!thread->is_guest_thread() || !thread->is_running() ||
            !thread->thread_state()) {
          continue;
        }
        if (frozen_set.count(thread.get())) {
          continue;
        }
        auto st = backend->savestate_thread(thread->thread_state()->context());
        const bool parked =
            st.parked && st.parked->load(std::memory_order_acquire);
        if (!parked && (!st.host_call_depth || *st.host_call_depth == 0)) {
          XELOGW("(x64 freeze) verify: uncaught running thread {:08X}; retry",
                 thread->handle());
          unsafe_freeze = true;
          break;
        }
        if (!parked && thread->thread()) {
          thread->thread()->Suspend(nullptr);
          frozen.host_suspended.push_back(thread.get());
        }
      }
    }

    if (unsafe_freeze) {
      lock.unlock();
      ThawGuestThreadsGeneric(backend, kernel_state, frozen);
      frozen = {};
      if (attempt + 1 < 6) {
        continue;
      }
      XELOGE("(x64 freeze) repeated unsafe freezes; giving up");
      return false;
    }

    out_lock = std::move(lock);
    return true;
  }
  return false;
}

#endif  // XE_PLATFORM_WIN32

}  // namespace
#endif  // XE_PLATFORM_AX360E || XE_PLATFORM_WIN32
// ----------------------------------------------------------------------------

// Explicit savestate lifecycle. Every state-changing operation
// (menu pause/resume, save, load, boot-restore) walks a visible phase so
// (a) concurrent requests are rejected as busy instead of silently queueing
// on the mutex, and (b) the UI can show what the emulator is doing.
//   Idle -> Pausing -> Frozen -> (Saving|Restoring|Resuming) -> Idle
// (Windows 修复)SaveToFile/RestoreFromFile 的忙碌拒绝在所有平台共用,
// 这组状态机必须放在 XE_PLATFORM_AX360E 之外,否则桌面端编译失败。
namespace {
enum class StatePhase {
  kIdle = 0,
  kPausing = 1,
  kFrozen = 2,
  kSaving = 3,
  kRestoring = 4,
  kResuming = 5,
};
std::atomic<int> g_state_phase{int(StatePhase::kIdle)};

// Serializes every freeze/thaw orchestration (menu pause, menu
// resume, savestate save, savestate restore). Without it two operations can
// freeze concurrently and one thaw can resurrect threads the other is
// terminating mid-restore (observed crash: SIGTRAP in a restored thread).
// (Windows) 桌面协作冻结路径同样使用。
std::mutex g_stateop_mtx;

int StatePhaseNow() {
  return g_state_phase.load(std::memory_order_acquire);
}
}  // namespace

// Whether the XenDroid-style soft pause currently holds (audio and
// CP workers parked, guest threads still running). Consumers that must stay
// frozen across a pause - like the KTHREAD+0x58 per-thread tick, see
// KernelState::UpdateKeTimestampBundle - read this instead of inferring from
// subsystem state. Defined at xe scope (outside the anonymous namespace
// above) so kernel_state.cc can link against it.
// (Windows 修复)kernel_state.cc 跨平台引用此函数,定义必须放在
// XE_PLATFORM_AX360E 之外;桌面端在存档/读档的冻结阶段同样返回 true。
bool SoftPauseActive() {
  // 2 == StatePhase::kFrozen (the enum is anonymous-namespace-local).
  return StatePhaseNow() == 2;
}

// 放在平台条件编译之外:Windows 上金手指的回写线程也要靠它避开存读档。
int Emulator::SavestatePhase() { return StatePhaseNow(); }

#if XE_PLATFORM_AX360E
// Android pause state. Raw SuspendThread-based pausing (upstream
// Emulator::Pause) freezes guest threads at arbitrary points - possibly
// mid-critical-region or mid-JIT-emission - which crashes some titles when
// resumed. The menu pause therefore reuses the savestate freeze: every guest
// thread is parked at a safe transition point, provably holding no locks.
namespace {
// A savestate op that finished while the Android surface was torn
// down hands its frozen guest threads here instead of thawing into a dead
// swapchain; the next Emulator::Resume() (or surface reattach) thaws them.
FrozenThreads g_pause_frozen;
bool g_pause_frozen_valid = false;
}  // namespace

bool (*Emulator::surface_available)() = nullptr;

bool Emulator::QuiesceForSurfaceDetach() {
  // The pause machinery or a running save/restore already has the CP parked.
  if (is_paused() || !graphics_system_ ||
      StatePhaseNow() != int(StatePhase::kIdle)) {
    return true;
  }
  std::unique_lock<std::mutex> lock(g_stateop_mtx, std::try_to_lock);
  if (!lock.owns_lock()) {
    return true;  // a state op is mid-flight; it owns the lifecycle
  }
  if (!graphics_system_->Pause()) {
    XELOGW("surface detach: CP pause failed; releasing anyway");
    return false;
  }
  graphics_system_->SuspendVblanks();
  detach_parked_ = true;
  XELOGI("surface detach: CP parked");
  return true;
}

void Emulator::UnquiesceAfterSurfaceAttach() {
  if (!detach_parked_) return;
  detach_parked_ = false;
  if (is_paused() || !graphics_system_ ||
      StatePhaseNow() != int(StatePhase::kIdle)) {
    // The pause machinery / a state op owns the lifecycle; its Resume()
    // un-parks the CP.
    return;
  }
  std::lock_guard<std::mutex> lock(g_stateop_mtx);
  graphics_system_->ResumeVblanks();
  graphics_system_->Resume();
  XELOGI("surface attach: CP un-parked");
}

void Emulator::Pause() {
  // Soft pause (XenDroid): park the audio and GPU progress
  // sources only - guest threads settle on their own waits, nothing is
  // suspended mid-execution. Resume is therefore instant (no freeze/thaw
  // machinery, no park replay, no clock games). The savestate save/load
  // ops run their own short-lived guest freeze; they do not go through
  // here.
  if (!graphics_system_ || !audio_system_) {
    // Lifecycle pause during the boot splash; nothing to park yet.
    return;
  }
  if (paused_) {
    return;
  }
  // Fully serialized against resume/save/restore: a concurrent
  // Resume (or a savestate freeze) interleaving with this pause wedges it.
  std::lock_guard<std::mutex> stateop_lock(g_stateop_mtx);
  paused_ = true;
  g_state_phase.store(int(StatePhase::kPausing),
                             std::memory_order_release);
  // Audio first so an in-flight guest audio callback drains while the CP
  // and vblank are still live. A worker stuck inside a guest callback
  // aborts the pause (staying running beats a half-paused wedge).
  if (!audio_system_->Pause()) {
    g_state_phase.store(int(StatePhase::kIdle),
                               std::memory_order_release);
    XELOGE("ax360e pause: audio worker did not quiesce; aborting pause");
    paused_ = false;
    return;
  }
  if (!graphics_system_->Pause()) {
    g_state_phase.store(int(StatePhase::kIdle),
                               std::memory_order_release);
    XELOGE("ax360e pause: CP worker did not quiesce; aborting pause");
    graphics_system_->Resume();
    audio_system_->Resume();
    paused_ = false;
    return;
  }
  g_state_phase.store(int(StatePhase::kFrozen),
                             std::memory_order_release);
  XELOGI("! EMULATOR PAUSED !");
}

void Emulator::Resume() {
  if (!graphics_system_ || !audio_system_) {
    return;
  }
  if (!paused_) {
    return;
  }
  // Fully serialized against pause/save/restore.
  std::lock_guard<std::mutex> stateop_lock(g_stateop_mtx);
  paused_ = false;
  g_state_phase.store(int(StatePhase::kResuming),
                             std::memory_order_release);
  XELOGI("! EMULATOR RESUMED !");

  // Reverse of Pause(): CP first inside graphics (the first ISR after
  // resume must see a live command processor), then audio. ResumeVblanks
  // un-gates the vblank pipeline for the savestate ops too - their
  // deferred-thaw handoff branch leaves vblanks suspended (and the normal
  // soft pause never suspends them, so this is a no-op there).
  graphics_system_->ResumeVblanks();
  graphics_system_->Resume();
  audio_system_->Resume();
  // A savestate op that deferred its thaw (surface torn down
  // mid-save/restore) parked its frozen guests in g_pause_frozen;
  // resume is the point where the surface is guaranteed live again, so
  // finish that thaw here (guest clock included).
  if (g_pause_frozen_valid) {
    ThawGuestThreads(
        static_cast<cpu::backend::a64::A64Backend*>(processor_->backend()),
        kernel_state_.get(), g_pause_frozen);
    g_pause_frozen = {};
    g_pause_frozen_valid = false;
    Clock::ResumeGuestClock();
    XELOGI("ax360e resume: thawed deferred savestate freeze");
  }
  g_state_phase.store(int(StatePhase::kIdle),
                             std::memory_order_release);
}
#else
void Emulator::Pause() {
  // Soft pause (XenDroid): park the audio and GPU progress
  // sources only - guest threads settle on their own waits, nothing is
  // suspended mid-execution. Resume is therefore instant (no freeze/thaw
  // machinery, no park replay, no clock games).
  if (!graphics_system_ || !audio_system_) {
    // Lifecycle pause during the boot splash; nothing to park yet.
    return;
  }
  paused_ = true;

  // Don't hold the lock on this (so any waits follow through)
  XELOGI("savestate: pause: pausing graphics...");
  graphics_system_->Pause();
  XELOGI("savestate: pause: pausing audio...");
  audio_system_->Pause();
  XELOGI("savestate: pause: acquiring global lock...");
  auto lock = global_critical_region::AcquireDirect();
  XELOGI("savestate: pause: global lock acquired, suspending threads...");
  auto threads =
      kernel_state()->object_table()->GetObjectsByType<kernel::XThread>(
          kernel::XObject::Type::Thread);
  auto current_thread = kernel::XThread::IsInThread()
                            ? kernel::XThread::GetCurrentThread()
                            : nullptr;
  for (auto thread : threads) {
    // Don't pause ourself or host threads.
    if (thread == current_thread || !thread->can_debugger_suspend()) {
      continue;
    }

    if (thread->is_running()) {
      XELOGI("savestate: pause: suspending thread {:08X}...", thread->handle());
      thread->thread()->Suspend(nullptr);
      XELOGI("savestate: pause: thread {:08X} suspended", thread->handle());
      // (Windows 修复) 记录本次实际挂起的线程:Resume 只能放飞这些。
      // 游戏自己保持宿主挂起的线程(created-suspended / SuspendThread,
      // is_running()==false)不在其中,绝不能碰。
      pause_suspended_handles_.push_back(
          static_cast<uint32_t>(thread->handle()));
    }
  }

  XELOGI("savestate: pause: all threads suspended");
  XELOGD("! EMULATOR PAUSED !");
}

void Emulator::Resume() {
  if (!graphics_system_ || !audio_system_) {
    return;
  }
  if (!paused_.exchange(false)) {
    return;
  }
  XELOGI("! EMULATOR RESUMED !");

  // Reverse of Pause().
  graphics_system_->Resume();
  audio_system_->Resume();

  // (Windows 修复) 只放飞 Pause() 实际挂起的线程。旧实现遍历当前线程表,
  // 对 !is_running() 的线程也强制恢复宿主挂起计数 —— 但那些线程
  // (created-suspended 等)从未被 Pause 挂起,是游戏自己保持挂起的:
  // 强行恢复等于让它们提前执行,读到未初始化的游戏状态(实测:存档后
  // 新起的 worker 线程读 NULL 表项 AV,弹 ImGui 崩溃框,100% 复现)。
  // 句柄可能已失效(如读档流程终止了旧线程),LookupObject 拿不到就跳过。
  // 注意 LookupObject 内部要拿全局锁:存档重试解冻窗口里全局锁可能被
  // 卡住(LOST PLANET 2 实测死锁),这里用 TryAcquire 批量查询 + 有界
  // 重试,拿不到就告警放弃剩余句柄,把"永久挂死"变成"有告警的降级"。
  {
    for (int attempt = 0;
         attempt < 50 && !pause_suspended_handles_.empty(); ++attempt) {
      auto global_lock = global_critical_region::TryAcquire();
      if (!global_lock.owns_lock()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        continue;
      }
      for (uint32_t handle_value : pause_suspended_handles_) {
        auto thread =
            kernel_state()->object_table()->LookupObject<kernel::XThread>(
                static_cast<X_HANDLE>(handle_value), true /*already locked*/);
        if (!thread || !thread->can_debugger_suspend() || !thread->thread()) {
          continue;
        }
        // Drain the suspend count: breakpoint stepping (and its
        // timeout path) can leave extra suspends on top of Emulator::Pause's;
        // a single Resume would leave the thread frozen forever.
        uint32_t suspend_count = 1;
        while (suspend_count) {
          thread->thread()->Resume(&suspend_count);
        }
      }
      pause_suspended_handles_.clear();
      break;
    }
    if (!pause_suspended_handles_.empty()) {
      XELOGE(
          "savestate: Resume: could not acquire the global lock to drain {} "
          "suspended threads (held by a wedged owner); giving up to avoid a "
          "hang",
          pause_suspended_handles_.size());
      pause_suspended_handles_.clear();
    }
  }
}
#endif
// ----------------------------------------------------------------------------

namespace {

// Savestate compression. The serialized stream is written to a
// scratch file first (it needs pwrite-able backpatches while being built),
// then deflate-compressed into the final .sav:
//   [8B magic "AXSSZL01"][8B little-endian uncompressed size][zlib stream]
// zlib-ng (third_party/zlib-ng, zng_* API) is already part of the build.
// Level 1: savestates are dominated by guest RAM, which compresses well even
// at the fastest level, and quicksave latency matters more than the last few
// percent of ratio.
constexpr uint64_t kSavestateZlibMagic = 0x31304C5A53535841ull;  // "AXSSZL01"
constexpr size_t kSavestateZlibChunk = 4 * 1024 * 1024;

bool IsCompressedSavestate(const std::filesystem::path& path) {
  std::FILE* f = std::fopen(path.string().c_str(), "rb");
  if (!f) {
    return false;
  }
  uint64_t magic = 0;
  size_t n = std::fread(&magic, 1, sizeof(magic), f);
  std::fclose(f);
  return n == sizeof(magic) && magic == kSavestateZlibMagic;
}

bool CompressFile(const std::filesystem::path& src,
                        const std::filesystem::path& dst, uint64_t src_size) {
  std::FILE* in = std::fopen(src.string().c_str(), "rb");
  if (!in) {
    XELOGE("savestate compress: cannot open src {}", src.string());
    return false;
  }
  std::FILE* out = std::fopen(dst.string().c_str(), "wb");
  if (!out) {
    XELOGE("savestate compress: cannot open dst {}", dst.string());
    std::fclose(in);
    return false;
  }
  std::error_code fec;
  const uint64_t src_on_disk = std::filesystem::file_size(src, fec);
  if (fec) {
    XELOGE("savestate compress: cannot stat src: {}", fec.message());
    std::fclose(in);
    std::fclose(out);
    return false;
  }
  if (src_on_disk < src_size) {
    XELOGE("savestate compress: src is {} bytes on disk, expected {}",
           src_on_disk, src_size);
    std::fclose(in);
    std::fclose(out);
    return false;
  }

  const auto write_all = [&](const void* p, size_t len) {
    return std::fwrite(p, 1, len, out) == len;
  };

  bool ok = false;
  std::vector<uint8_t> in_buf(kSavestateZlibChunk);
  std::vector<uint8_t> out_buf(kSavestateZlibChunk);
  zng_stream zs{};
  const int init_ret = zng_deflateInit(&zs, 1);
  if (init_ret != Z_OK) {
    XELOGE("savestate compress: deflateInit failed ({})", init_ret);
    std::fclose(in);
    std::fclose(out);
    return false;
  }
  do {
    const uint64_t hdr[2] = {kSavestateZlibMagic, src_size};
    if (!write_all(hdr, sizeof(hdr))) {
      break;
    }
    zs.next_out = out_buf.data();
    zs.avail_out = static_cast<unsigned>(out_buf.size());
    uint64_t remaining = src_size;
    bool io_ok = true;
    while (true) {
      if (zs.avail_in == 0 && remaining > 0) {
        const size_t want =
            size_t(std::min<uint64_t>(remaining, in_buf.size()));
        const size_t got = std::fread(in_buf.data(), 1, want, in);
        if (got != want) {
          XELOGE("savestate compress: short read {} of {} at {} bytes",
                 got, want, src_size - remaining);
          io_ok = false;
          break;
        }
        remaining -= want;
        zs.next_in = in_buf.data();
        zs.avail_in = static_cast<unsigned>(want);
      }
      const int flush = remaining ? Z_NO_FLUSH : Z_FINISH;
      const int ret = zng_deflate(&zs, flush);
      if (zs.avail_out == 0 || ret == Z_STREAM_END) {
        const size_t have = out_buf.size() - zs.avail_out;
        if (have && !write_all(out_buf.data(), have)) {
          XELOGE("savestate compress: short write at {} bytes",
                 src_size - remaining);
          io_ok = false;
          break;
        }
        zs.next_out = out_buf.data();
        zs.avail_out = static_cast<unsigned>(out_buf.size());
      }
      if (!io_ok || ret == Z_STREAM_END) {
        break;
      }
      if (ret != Z_OK) {
        XELOGE("savestate compress: deflate returned {}", ret);
        io_ok = false;
        break;
      }
    }
    ok = io_ok && std::fflush(out) == 0;
    if (ok) {
      XELOGI("savestate compress: {} -> {} bytes", src_size,
             zs.total_out + sizeof(uint64_t) * 2);
    }
  } while (false);
  zng_deflateEnd(&zs);
  std::fclose(in);
  std::fclose(out);
  if (!ok) {
    std::error_code ec;
    std::filesystem::remove(dst, ec);
  }
  return ok;
}

bool DecompressFile(const std::filesystem::path& src,
                          const std::filesystem::path& dst) {
  std::FILE* in = std::fopen(src.string().c_str(), "rb");
  if (!in) {
    return false;
  }
  std::FILE* out = std::fopen(dst.string().c_str(), "wb");
  if (!out) {
    std::fclose(in);
    return false;
  }

  bool ok = false;
  uint64_t want_size = 0;
  uint64_t hdr[2] = {0, 0};
  if (std::fread(hdr, 1, sizeof(hdr), in) != sizeof(hdr) ||
      hdr[0] != kSavestateZlibMagic) {
    std::fclose(in);
    std::fclose(out);
    return false;
  }
  want_size = hdr[1];

  std::vector<uint8_t> in_buf(kSavestateZlibChunk);
  std::vector<uint8_t> out_buf(kSavestateZlibChunk);
  zng_stream zs{};
  if (zng_inflateInit(&zs) != Z_OK) {
    std::fclose(in);
    std::fclose(out);
    return false;
  }
  do {
    uint64_t written = 0;
    bool io_ok = true;
    zs.next_out = out_buf.data();
    zs.avail_out = static_cast<unsigned>(out_buf.size());
    while (true) {
      if (zs.avail_in == 0 && !std::feof(in)) {
        const size_t got = std::fread(in_buf.data(), 1, in_buf.size(), in);
        if (!got && std::ferror(in)) {
          io_ok = false;
          break;
        }
        zs.next_in = in_buf.data();
        zs.avail_in = static_cast<unsigned>(got);
      }
      const int ret = zng_inflate(&zs, Z_NO_FLUSH);
      if (zs.avail_out == 0 || ret == Z_STREAM_END) {
        const size_t have = out_buf.size() - zs.avail_out;
        if (have && std::fwrite(out_buf.data(), 1, have, out) != have) {
          io_ok = false;
          break;
        }
        written += have;
        zs.next_out = out_buf.data();
        zs.avail_out = static_cast<unsigned>(out_buf.size());
      }
      if (!io_ok || ret == Z_STREAM_END) {
        io_ok = io_ok && ret == Z_STREAM_END;
        break;
      }
      if (ret != Z_OK) {
        io_ok = false;
        break;
      }
    }
    ok = io_ok && written == want_size && std::fflush(out) == 0;
  } while (false);
  zng_inflateEnd(&zs);
  std::fclose(in);
  std::fclose(out);
  if (!ok) {
    std::error_code ec;
    std::filesystem::remove(dst, ec);
  }
  return ok;
}

// Deletes a path on scope exit if armed. Used to clean up the
// decompressed restore scratch file (deletion of a still-mapped file fails
// on Windows and is ignored; the next restore overwrites it in place).
struct ScopedDelete {
  std::filesystem::path path;
  bool armed = false;
  ~ScopedDelete() {
    if (armed) {
      std::error_code ec;
      std::filesystem::remove(path, ec);
    }
  }
};

}  // namespace

const char* SavestateResultName(SavestateResult result) {
  switch (result) {
    case SavestateResult::kSuccess:
      return "kSuccess";
    case SavestateResult::kBusy:
      return "kBusy";
    case SavestateResult::kDialogOpen:
      return "kDialogOpen";
    case SavestateResult::kQuiesceFailed:
      return "kQuiesceFailed";
    case SavestateResult::kFreezeFailed:
      return "kFreezeFailed";
    case SavestateResult::kFileError:
      return "kFileError";
    case SavestateResult::kBadFormat:
      return "kBadFormat";
    case SavestateResult::kSerializeFailed:
      return "kSerializeFailed";
    case SavestateResult::kRestoreFailed:
      return "kRestoreFailed";
  }
  return "kUnknown";
}

SavestateResult Emulator::SaveToFile(const std::filesystem::path& path) {
  // ORCHESTRATED save: pause the subsystem workers, freeze the
  // guests, run the pure SaveState core, thaw. The pause/freeze half is
  // deliberately kept OUT of SaveState itself (see the header contract).
  //
  // Busy-reject: another state operation (pause transition, save, load)
  // already holds the serialized lifecycle - report busy instead of queueing
  // invisibly behind the mutex.
  if (StatePhaseNow() != int(StatePhase::kIdle) &&
      StatePhaseNow() != int(StatePhase::kFrozen)) {
    XELOGE("savestate: save rejected - state operation in progress (phase {})",
           StatePhaseNow());
    return SavestateResult::kBusy;
  }
  // Xam UIs (achievements / signin / messages / ...) are ImGui
  // dialogs; while one is open, guest threads sit parked inside the
  // dialog-pumping exports and the drawer reads kernel state from the UI
  // thread every frame. Refuse to save then instead of fighting it.
  if (imgui_drawer() && imgui_drawer()->IsAnyDialogOpen()) {
    XELOGE("savestate: refusing to save while an ImGui/Xam dialog is open: {}",
           imgui_drawer()->DebugDialogTypeNames());
    return SavestateResult::kDialogOpen;
  }
  g_state_phase.store(int(StatePhase::kSaving),
                             std::memory_order_release);
  struct PhaseReset {
    ~PhaseReset() {
      g_state_phase.store(int(StatePhase::kIdle),
                                 std::memory_order_release);
    }
  } phase_reset;

#if XE_PLATFORM_AX360E
  // Android cooperative freeze, see above. Hold the state-op mutex
  // across the whole freeze/serialize/thaw so a menu pause/resume cannot
  // interleave with it.
  std::lock_guard<std::mutex> stateop_lock(g_stateop_mtx);
  auto* a64_backend =
      static_cast<cpu::backend::a64::A64Backend*>(processor_->backend());

  // Pause the subsystems BEFORE freezing guest threads (desktop order) so the
  // audio worker can finish any in-flight guest callback and release its
  // per-client mutex instead of blocking on the global lock the freeze takes.
  // Retrying subsystem pause (audio first) - see
  // PauseSubsystemsForSavestate.
  XELOGI("savestate: pausing audio/graphics...");
  if (!PauseSubsystemsForSavestate(this)) {
    XELOGE("savestate: subsystem workers did not quiesce; aborting save");
    return SavestateResult::kQuiesceFailed;
  }
  graphics_system_->SuspendVblanks();
  graphics_system_->WaitForVblankDispatchDrained(std::chrono::milliseconds(
      2000));
  XELOGI("savestate: paused, freezing guest threads...");

  // Undo the pause preamble (vblank suspension + subsystem pauses)
  // on every early exit, or the frame limiter stays gated forever and the
  // screen freezes solid.
  struct PreambleGuard {
    std::function<void()> undo;
    bool armed = true;
    ~PreambleGuard() {
      if (armed && undo) {
        undo();
      }
    }
  } preamble_guard{[this]() {
    graphics_system_->ResumeVblanks();
    graphics_system_->Resume();
    audio_system_->Resume();
  }};

  FrozenThreads frozen;
  global_unique_lock_type global_lock;
  if (!FreezeGuestThreads(a64_backend, kernel_state_.get(), frozen,
                                global_lock)) {
    return SavestateResult::kFreezeFailed;  // preamble_guard undoes the pause
  }

  // Pause the guest clock for the freeze window: the 1ms host
  // timestamp timer keeps querying (and thus advancing) the guest clock even
  // while every guest thread is parked, so without this the multi-second
  // serialize would burn down deadlines frozen guests computed before the
  // freeze (observed as an instant "GPU is hung" D3D dump right after
  // restore). The no-surface handoff below re-pauses for its own path.
  Clock::PauseGuestClock();
  struct GuestClockGuard {
    bool armed = true;
    ~GuestClockGuard() {
      if (armed) {
        Clock::ResumeGuestClock();
      }
    }
  } guest_clock_guard;

  // Pure core: serialize + compress while frozen (the compression
  // of a ~400MB savestate costs a few seconds of extra freeze; the guests
  // cannot observe it - their clock and threads are stopped).
  const SavestateResult core_result = SaveState(path);
  if (core_result != SavestateResult::kSuccess) {
    ThawGuestThreads(a64_backend, kernel_state_.get(), frozen);
    return core_result;  // preamble_guard undoes the pause preamble
  }
  guest_clock_guard.armed = false;  // explicit resume below

  preamble_guard.armed = false;  // the explicit undo below covers it
  if (SurfaceAvailable()) {
    XELOGI("savestate: thaw begin (vblanks)");
    graphics_system_->ResumeVblanks();
    XELOGI("savestate: thaw graphics");
    graphics_system_->Resume();
    XELOGI("savestate: thaw audio");
    audio_system_->Resume();
    XELOGI("savestate: thaw guests");
    Clock::ResumeGuestClock();
    ThawGuestThreads(a64_backend, kernel_state_.get(), frozen);
    XELOGI("savestate: thaw done");
    // Post-save control dump, 5s in: the same autopsy the restore
    // path takes - diffing the two shows what the restore broke.
    {
      auto* dump_backend = a64_backend;
      auto* dump_kernel = kernel_state_.get();
      std::thread([dump_backend, dump_kernel]() {
        std::this_thread::sleep_for(std::chrono::seconds(5));
        XELOGI("ax360e dump: post-save thread autopsy begin");
        DumpGuestThreadPCs(dump_backend, dump_kernel);
        XELOGI("ax360e dump: post-save thread autopsy end");
      }).detach();
    }
  } else {
    // The surface was torn down mid-save (app backgrounded):
    // resuming the CP worker into a released swapchain wedges it for good.
    // Hand the frozen state to the pause machinery instead - it stays a
    // consistent fully-paused state, and the next Resume() (which only
    // happens after surfaceCreated reinstalled a window) thaws it whole.
    XELOGW("savestate: surface gone during save; handing off to pause");
    g_pause_frozen = std::move(frozen);
    g_pause_frozen_valid = true;
    paused_ = true;
    Clock::PauseGuestClock();
  }
  return SavestateResult::kSuccess;
#else
  // (Windows) 后端支持协作停靠(x64)时走与 Android 同构的冻结路径;仅当
  // 后端不支持时回退到旧的挂起+步进路径。
  if (processor_->backend()->supports_savestate_park()) {
    std::lock_guard<std::mutex> stateop_lock(g_stateop_mtx);
    auto* backend = processor_->backend();

    XELOGI("savestate: pausing audio/graphics...");
    if (!PauseSubsystemsForSavestate(this)) {
      XELOGE("savestate: subsystem workers did not quiesce; aborting save");
      return SavestateResult::kQuiesceFailed;
    }
    graphics_system_->SuspendVblanks();
    graphics_system_->WaitForVblankDispatchDrained(
        std::chrono::milliseconds(2000));
    XELOGI("savestate: paused, freezing guest threads (cooperative)...");

    struct PreambleGuard {
      std::function<void()> undo;
      bool armed = true;
      ~PreambleGuard() {
        if (armed && undo) {
          undo();
        }
      }
    } preamble_guard{[this]() {
      graphics_system_->ResumeVblanks();
      graphics_system_->Resume();
      audio_system_->Resume();
    }};

    FrozenThreads frozen;
    global_unique_lock_type global_lock;
    if (!FreezeGuestThreadsGeneric(backend, kernel_state_.get(), frozen,
                                         global_lock)) {
      return SavestateResult::kFreezeFailed;  // preamble_guard undoes the pause
    }

    // 冻结窗口停走 guest 时钟(与 Android 一致:序列化+压缩耗时数秒,时钟
    // 继续走会烧掉游戏冻结前算好的 deadline)。
    Clock::PauseGuestClock();
    struct GuestClockGuard {
      bool armed = true;
      ~GuestClockGuard() {
        if (armed) {
          Clock::ResumeGuestClock();
        }
      }
    } guest_clock_guard;

    const SavestateResult core_result = SaveState(path);
    if (core_result != SavestateResult::kSuccess) {
      ThawGuestThreadsGeneric(backend, kernel_state_.get(), frozen);
      return core_result;  // preamble_guard undoes the pause preamble
    }
    guest_clock_guard.armed = false;
    preamble_guard.armed = false;

    XELOGI("savestate: thaw begin");
    graphics_system_->ResumeVblanks();
    graphics_system_->Resume();
    audio_system_->Resume();
    Clock::ResumeGuestClock();
    ThawGuestThreadsGeneric(backend, kernel_state_.get(), frozen);
    XELOGI("savestate: thaw done");
    return SavestateResult::kSuccess;
  }

  // Desktop fallback: suspend pause, then the pure core. A guest
  // thread blocked on another frozen thread cannot be stepped to a safe
  // point; when that happens (SaveState fails) thaw briefly so the blocker
  // can progress, re-freeze and restart the serialization from scratch - the
  // same retry idea as the Android park loop in FreezeGuestThreads.
  XELOGI("savestate: SaveToFile pausing...");
  Pause();
  XELOGI("savestate: paused");
  // (Windows 修复) 与 Android 分支一致:冻结期间停走 guest 时钟。
  Clock::PauseGuestClock();
  SavestateResult saved = SaveState(path);
  for (int attempt = 1;
       saved != SavestateResult::kSuccess && attempt < 5; ++attempt) {
    XELOGW("savestate: thawing the game for a save retry (attempt {})",
           attempt + 1);
    // 重试的解冻窗口里游戏要跑,时钟必须跟着走。
    Clock::ResumeGuestClock();
    Resume();
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    XELOGI("savestate: re-freezing");
    Pause();
    Clock::PauseGuestClock();
    saved = SaveState(path);
  }
  Clock::ResumeGuestClock();
  XELOGI("savestate: resuming");
  Resume();
  XELOGI("savestate: resumed");
  return saved;
#endif
}

SavestateResult Emulator::SaveState(const std::filesystem::path& path) {
  // PURE serialization core - performs NO pausing or resuming. The
  // caller has frozen every guest thread and quiesced the subsystem workers
  // (see the contract in emulator.h); it thaws/unpauses after this returns.
  //
  // Serializes into an uncompressed scratch file first, then
  // deflate-compresses it into `path` (the scratch must stay pwrite-able for
  // count backpatches while being built). If compression fails, the
  // uncompressed scratch is promoted to the save file (the restore path
  // auto-detects the format).
  std::filesystem::path scratch = path;
  scratch += ".tmp";
  uint64_t uncompressed_size = 0;

#if XE_PLATFORM_AX360E
  // Write through a buffered sequential file stream. The desktop
  // mmap path reserves a 2GiB window and pages it in on demand, which is
  // pathologically slow on nearly-full flash filesystems (every guest page
  // takes a block-allocation page fault; ~0.8MB/s observed on a 96%-full
  // f2fs partition vs ~1GB/s sequential write on the same storage).
  XELOGI("savestate: creating file");
  auto stream = ByteStream::OpenFileWriter(scratch);
  if (!stream) {
    XELOGE("savestate: file open for write failed");
    return SavestateResult::kFileError;
  }
#define AX360E_SAVE_STREAM stream.get()
#else
  XELOGI("savestate: creating file");
  filesystem::CreateEmptyFile(scratch);
  auto map = MappedMemory::Open(scratch, MappedMemory::Mode::kReadWrite, 0,
                                2_GiB);
  if (!map) {
    XELOGE("savestate: mmap failed");
    return SavestateResult::kFileError;
  }
  ByteStream mmap_stream(map->data(), map->size());
  ByteStream* stream_ptr = &mmap_stream;
#define AX360E_SAVE_STREAM stream_ptr
#endif

  // Save the emulator state to the stream.
  AX360E_SAVE_STREAM->Write(kEmulatorSaveSignature);
  // Format version: bump whenever a change makes old saves
  // semantically stale (they restore into a wedged game instead of failing
  // cleanly). v2: KTHREAD+0.58 now ticks as a live per-thread clock. v3:
  // the guest clock (tick count + interrupt time) is part of the save and
  // rewound on restore; saves without it restore into burned deadlines.
  constexpr uint32_t kSavestateFormatVersion = 3;
  AX360E_SAVE_STREAM->Write(kSavestateFormatVersion);
  AX360E_SAVE_STREAM->Write(title_id_.has_value());
  if (title_id_.has_value()) {
    AX360E_SAVE_STREAM->Write(title_id_.value());
  }
  // Guest clock: rewind on restore or every time-based wait the
  // game froze with (D3D fence watchdogs, animation deadlines) sees the
  // whole save->load play session as elapsed time and expires instantly.
  {
    uint64_t guest_clock_ticks = 0;
    uint64_t guest_interrupt_time = 0;
    const bool clock_saved =
        Clock::SaveGuestClockTicks(&guest_clock_ticks, &guest_interrupt_time);
    AX360E_SAVE_STREAM->Write(clock_saved);
    if (clock_saved) {
      AX360E_SAVE_STREAM->Write(guest_clock_ticks);
      AX360E_SAVE_STREAM->Write(guest_interrupt_time);
    }
  }

  XELOGI("savestate: saving processor");
  processor_->Save(AX360E_SAVE_STREAM);
  XELOGI("savestate: saved processor, saving graphics");
  graphics_system_->Save(AX360E_SAVE_STREAM);
  XELOGI("savestate: saved graphics, saving audio");
  audio_system_->Save(AX360E_SAVE_STREAM);
  XELOGI("savestate: saved audio, saving kernel");
  const bool kernel_saved = kernel_state_->Save(AX360E_SAVE_STREAM);
#if XE_PLATFORM_AX360E
  // Android: FreezeGuestThreads already retried the freeze
  // until every guest thread sat at a safe park point, so the kernel save
  // cannot fail on an unsteppable thread - but if it ever does, still emit a
  // complete stream rather than a truncated one.
  if (!kernel_saved) {
    XELOGE("savestate: kernel save failed");
  }
#else
  if (!kernel_saved) {
    XELOGW("savestate: kernel save failed (a thread was unsteppable)");
    std::error_code ec;
    std::filesystem::remove(scratch, ec);
    return SavestateResult::kFreezeFailed;  // unsteppable thread; the
                                            // orchestrated caller retries
                                            // after a thaw
  }
#endif
  XELOGI("savestate: saved kernel, saving memory");
  memory_->Save(AX360E_SAVE_STREAM);
  XELOGI("savestate: saved memory, closing");

#if XE_PLATFORM_AX360E
  uncompressed_size = stream->FinishFile();
  XELOGI("savestate: file finalized at {} bytes", uncompressed_size);
#undef AX360E_SAVE_STREAM
#else
  uncompressed_size = uint64_t(stream_ptr->offset());
  map->Close(stream_ptr->offset());
#undef AX360E_SAVE_STREAM
#endif

  // Compress the scratch into the final savestate. Runs while the
  // caller still holds the freeze - the few seconds of deflate are invisible
  // to the guests (stopped clock, stopped threads). If compression fails,
  // keep the uncompressed scratch as the save file.
  if (CompressFile(scratch, path, uncompressed_size)) {
    // (Windows 修复) 删除临时文件加重试:压缩完瞬间文件可能仍被句柄/
    // 杀软短暂占用,一次 remove 失败会留下数百 MB 的 .tmp(实测 slot0 残留
    // 416MB)。
    std::error_code ec;
    for (int retry = 0; retry < 5; ++retry) {
      std::filesystem::remove(scratch, ec);
      if (!ec) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (ec) {
      XELOGW("savestate: could not remove the scratch {}: {}",
             scratch.string(), ec.message());
    }
    const auto compressed_size =
        std::filesystem::file_size(path, ec) / (1024 * 1024);
    XELOGI("savestate: compressed {} MiB -> {} MiB, SaveState done",
           uncompressed_size / (1024 * 1024),
           ec ? uintmax_t(-1) : uintmax_t(compressed_size));
  } else {
    XELOGW("savestate: compression failed; keeping uncompressed savestate");
    std::error_code ec;
    std::filesystem::remove(path, ec);
    std::filesystem::rename(scratch, path, ec);
    if (ec) {
      XELOGE("savestate: could not promote scratch to the save file: {}",
             ec.message());
      return SavestateResult::kFileError;
    }
  }
  return SavestateResult::kSuccess;
}

SavestateResult Emulator::RestoreFromFile(const std::filesystem::path& path) {
  // ORCHESTRATED restore: pause the subsystem workers, freeze the
  // guests, run the pure LoadState core, then resume the subsystems (or hand
  // the frozen state off if the surface died mid-restore). The pause/freeze
  // half is deliberately kept OUT of LoadState itself.
  //
  // Busy-reject (see SaveToFile).
  if (StatePhaseNow() != int(StatePhase::kIdle) &&
      StatePhaseNow() != int(StatePhase::kFrozen)) {
    XELOGE("savestate: restore rejected - state operation in progress "
           "(phase {})",
           StatePhaseNow());
    return SavestateResult::kBusy;
  }
  g_state_phase.store(int(StatePhase::kRestoring),
                             std::memory_order_release);
  struct PhaseReset {
    ~PhaseReset() {
      g_state_phase.store(int(StatePhase::kIdle),
                                 std::memory_order_release);
    }
  } phase_reset;
  // Unlike saving, restoring while an ImGui/Xam dialog is open is
  // fine - the dialog belongs to the pre-restore title state, which is about
  // to be terminated wholesale. Close the dialogs so the restored title
  // starts clean (this also makes boot-from-savestate work when the game
  // sits at a sign-in screen).
  if (imgui_drawer() && imgui_drawer()->IsAnyDialogOpen()) {
    XELOGI("savestate: closing open ImGui/Xam dialog(s) before restore");
    imgui_drawer()->ClearDialogs();
  }

#if XE_PLATFORM_AX360E
  // Serialize against menu pause/resume and saves (see SaveToFile).
  std::lock_guard<std::mutex> stateop_lock(g_stateop_mtx);
  // Pause the subsystems BEFORE freezing guest threads, matching the
  // desktop order. The audio worker executes guest callbacks while holding a
  // per-client mutex; if guest threads are frozen first, that callback can
  // block (needing the global lock held by the freeze, or a frozen guest
  // thread) while still holding the client mutex, deadlocking audio
  // Restore's UnregisterClient. Pausing while guest threads still run lets
  // the worker finish its callback and park cleanly.
  auto* a64_backend =
      static_cast<cpu::backend::a64::A64Backend*>(processor_->backend());

  // Retrying subsystem pause - see PauseSubsystemsForSavestate.
  XELOGI("savestate: restore pausing audio/graphics...");
  if (!PauseSubsystemsForSavestate(this)) {
    XELOGE("savestate: subsystem workers did not quiesce; aborting restore");
    return SavestateResult::kQuiesceFailed;
  }
  graphics_system_->SuspendVblanks();
  graphics_system_->WaitForVblankDispatchDrained(std::chrono::milliseconds(
      2000));

  // Undo the pause preamble (vblank suspension + subsystem pauses)
  // on every early exit, or the frame limiter stays gated forever and the
  // screen freezes solid.
  struct PreambleGuard {
    std::function<void()> undo;
    bool armed = true;
    ~PreambleGuard() {
      if (armed && undo) {
        undo();
      }
    }
  } preamble_guard{[this]() {
    graphics_system_->ResumeVblanks();
    graphics_system_->Resume();
    audio_system_->Resume();
  }};

  FrozenThreads frozen;
  global_unique_lock_type global_lock;
  XELOGI("savestate: restore freezing guest threads...");
  if (!FreezeGuestThreads(a64_backend, kernel_state_.get(), frozen,
                                global_lock)) {
    XELOGE("savestate: restore freeze FAILED");
    return SavestateResult::kFreezeFailed;  // preamble_guard undoes the
                                            // pause preamble
  }
  XELOGI("savestate: restore frozen (parked={}, host_suspended={})",
         frozen.parked.size(), frozen.host_suspended.size());

  // Pause the guest clock for the freeze window (see SaveToFile):
  // the 1ms timestamp timer keeps advancing the guest clock while the guests
  // are parked, and the multi-second restore would burn down deadlines the
  // frozen threads computed before the freeze - they resume "already timed
  // out" (observed: instant D3D "GPU is hung" right after restore).
  Clock::PauseGuestClock();
  struct RestoreGuestClockGuard {
    bool armed = true;
    ~RestoreGuestClockGuard() {
      if (armed) {
        Clock::ResumeGuestClock();
      }
    }
  } restore_guest_clock_guard;

  // Pure core: validate + terminate + restore. Runs under this
  // thread's freeze (the global lock nests recursively inside it).
  // Re-arm the wait diagnostics so the post-restore thread waits
  // (poll targets/timeouts) are visible in the log.
  kernel::ResetWaitDiag();
  const SavestateResult core_result = LoadState(path);
  if (core_result != SavestateResult::kSuccess) {
    // Roll the freeze BACK: LoadState validates the header and the mmap
    // BEFORE terminating anything, so most failures (missing/corrupt/old-
    // format slot) leave the title fully intact. Leaving the guests frozen
    // (the old behavior) wedges every later state op - the menu pause then
    // aborts mid-flight and the phase sticks at kPausing, rejecting all
    // saves/loads forever (observed in the ss_loop soak). If the title WAS
    // terminated mid-restore, thawing is still the best-effort recovery.
    XELOGW("savestate: restore failed ({}); rolling the freeze back",
           SavestateResultName(core_result));
    restore_guest_clock_guard.armed = false;
    Clock::ResumeGuestClock();
    ThawGuestThreads(a64_backend, kernel_state_.get(), frozen);
    return core_result;  // preamble_guard resumes the subsystem workers
  }
  restore_guest_clock_guard.armed = false;  // explicit handling below

  // Release the freeze's global lock level so the freshly resumed restored
  // threads (LoadState woke them) can actually run.
  global_lock.unlock();
  preamble_guard.armed = false;  // the explicit undo below covers it
  if (SurfaceAvailable()) {
    graphics_system_->ResumeVblanks();
    graphics_system_->Resume();
    audio_system_->Resume();
    // The restored guests resume on a rewound clock base; only now that the
    // guests actually run does the clock tick again.
    Clock::ResumeGuestClock();
  } else {
    // Surface torn down mid-restore (app backgrounded): the freshly
    // restored threads must not run headless into a parked CP whose
    // swapchain is gone. Re-freeze them (from-running is the supported
    // direction) and hand the frozen state to the pause machinery; the next
    // Resume() - only after surfaceCreated - thaws it whole.
    XELOGW("savestate: surface gone during restore; freezing restored state");
    FrozenThreads refrozen;
    global_unique_lock_type refreeze_lock;
    if (FreezeGuestThreads(a64_backend, kernel_state_.get(), refrozen,
                                 refreeze_lock)) {
      g_pause_frozen = std::move(refrozen);
      g_pause_frozen_valid = true;
      paused_ = true;
      Clock::PauseGuestClock();
    } else {
      // Could not re-freeze: resuming anyway (a running game beats a
      // permanently frozen one) - this is the pre-fix behavior.
      XELOGE("savestate: restore re-freeze failed; resuming anyway");
      graphics_system_->ResumeVblanks();
      graphics_system_->Resume();
      audio_system_->Resume();
      Clock::ResumeGuestClock();
    }
  }

  XELOGI("savestate: restore resumed, RestoreFromFile done");
  // Post-restore thread autopsy, 5s in: dump every guest thread's
  // parked/waiting state and PC - catches replay-convergence failures
  // (spinning pollers, wedged waiters) in the field log.
  {
    auto* dump_backend = a64_backend;
    auto* dump_kernel = kernel_state_.get();
    std::thread([dump_backend, dump_kernel]() {
      // Multi-delay bisection: catch WHICH thread diverges first
      // (exits / leaves its wait) after the replay.
      int elapsed_ms = 0;
      // The longer samples catch user-action hang reproduction
      // (e.g. DW START-after-load): the dump runs while the game is stuck.
      for (int delay_ms : {500, 1000, 1500, 2000, 5000, 15000, 100000}) {
        std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
        elapsed_ms += delay_ms;
        XELOGI("ax360e dump: post-restore autopsy t+{}ms begin", elapsed_ms);
        DumpGuestThreadPCs(dump_backend, dump_kernel);
        XELOGI("ax360e dump: post-restore autopsy t+{}ms end", elapsed_ms);
      }
    }).detach();
  }
  restore_fence_.Signal();
  return SavestateResult::kSuccess;
#else
  // (Windows) 协作停靠路径:与 Android 同构(冻结旧标题 -> TerminateTitle +
  // 重载 -> 唤醒恢复线程 -> 解冻)。
  if (processor_->backend()->supports_savestate_park()) {
    std::lock_guard<std::mutex> stateop_lock(g_stateop_mtx);
    auto* backend = processor_->backend();

    XELOGI("savestate: restore pausing subsystems...");
    if (!PauseSubsystemsForSavestate(this)) {
      XELOGE("savestate: subsystem workers did not quiesce; aborting restore");
      return SavestateResult::kQuiesceFailed;
    }
    graphics_system_->SuspendVblanks();
    graphics_system_->WaitForVblankDispatchDrained(
        std::chrono::milliseconds(2000));

    struct PreambleGuard {
      std::function<void()> undo;
      bool armed = true;
      ~PreambleGuard() {
        if (armed && undo) {
          undo();
        }
      }
    } preamble_guard{[this]() {
      graphics_system_->ResumeVblanks();
      graphics_system_->Resume();
      audio_system_->Resume();
    }};

    FrozenThreads frozen;
    global_unique_lock_type global_lock;
    if (!FreezeGuestThreadsGeneric(backend, kernel_state_.get(), frozen,
                                         global_lock)) {
      return SavestateResult::kFreezeFailed;
    }

    // 冻结窗口停走 guest 时钟(解压+重载耗时数秒)。
    Clock::PauseGuestClock();
    struct RestoreGuestClockGuard {
      bool armed = true;
      ~RestoreGuestClockGuard() {
        if (armed) {
          Clock::ResumeGuestClock();
        }
      }
    } restore_guest_clock_guard;

    const SavestateResult core_result = LoadState(path);
    if (core_result != SavestateResult::kSuccess) {
      // 回滚冻结:LoadState 在校验/终止失败时保持标题完整;已终止则尽力
      // 恢复。留驻冻结会让后续状态操作永远失败。
      XELOGW("savestate: restore failed ({}); rolling the freeze back",
             SavestateResultName(core_result));
      restore_guest_clock_guard.armed = false;
      Clock::ResumeGuestClock();
      ThawGuestThreadsGeneric(backend, kernel_state_.get(), frozen);
      return core_result;  // preamble_guard resumes the subsystem workers
    }
    restore_guest_clock_guard.armed = false;

    // 释放冻结的全局锁层级,恢复出的线程(LoadState 唤醒)才能真正跑。
    global_lock.unlock();
    preamble_guard.armed = false;

    // (Windows 修复) LoadState 已 TerminateTitle 销毁全部旧线程,frozen 里
    // 的 XThread* 全部悬空 —— 绝不能再遍历 thaw(实测 D7931DE1 等读档后
    // use-after-free 崩)。旧线程已被 TerminateThread 杀死,无需唤醒;这里
    // 只清停靠旗标+翻代数,确保接下来唤醒的恢复线程不会在 thunk 处自停靠。
    backend->savestate_park_flag()->store(0, std::memory_order_release);
    backend->savestate_park_gen()->fetch_add(1, std::memory_order_acq_rel);
    frozen.parked.clear();
    frozen.host_suspended.clear();

    // 清空暂停记账并唤醒恢复出的线程。
    pause_suspended_handles_.clear();
    {
      auto restored =
          kernel_state()->object_table()->GetObjectsByType<kernel::XThread>();
      for (auto thread : restored) {
        if (thread->thread()) {
          thread->thread()->Resume(nullptr);
        }
      }
    }
    graphics_system_->ResumeVblanks();
    graphics_system_->Resume();
    audio_system_->Resume();
    Clock::ResumeGuestClock();
    XELOGI("savestate: restore resumed, RestoreFromFile done");
    restore_fence_.Signal();
    return SavestateResult::kSuccess;
  }

  // Desktop fallback: suspend pause, then the pure core.
  XELOGI("savestate: restore pausing...");
  Pause();
  XELOGI("savestate: restore paused");
  // (Windows 修复) 与 SaveToFile 一致:解压+重载耗时数秒,冻结期间停走
  // guest 时钟,避免恢复出来的线程带着"已超时"的 deadline 运行。
  Clock::PauseGuestClock();
  const SavestateResult desktop_result = LoadState(path);
  if (desktop_result != SavestateResult::kSuccess) {
    // Parity with the pre-split behavior: stay paused on failure (the title
    // is gone); the caller decides what to do with the session. 时钟保持
    // 平衡:恢复走钟,避免后续会话的时间冻结。
    Clock::ResumeGuestClock();
    return desktop_result;
  }
  Clock::ResumeGuestClock();
  // (Windows 修复) LoadState 恢复出的线程是挂起态,这里显式唤醒(对齐
  // Android 路径的 wake 循环)。原先桌面端依赖 Emulator::Resume() 对
  // !is_running() 线程的强制放飞分支兜底,该分支已删除。暂停时记录的
  // 旧线程句柄已随 LoadState 的 TerminateTitle 全部失效,直接清空。
  pause_suspended_handles_.clear();
  {
    auto restored =
        kernel_state()->object_table()->GetObjectsByType<kernel::XThread>();
    for (auto thread : restored) {
      if (thread->thread()) {
        thread->thread()->Resume(nullptr);
      }
    }
  }
  XELOGI("savestate: restore resuming");
  Resume();
  XELOGI("savestate: restore resumed, RestoreFromFile done");
  restore_fence_.Signal();
  return SavestateResult::kSuccess;
#endif
}

SavestateResult Emulator::LoadState(const std::filesystem::path& path) {
  // PURE restore core - performs NO pausing or resuming of the
  // emulator. The caller has frozen every guest thread and quiesced the
  // subsystem workers (see the contract in emulator.h). This decompresses
  // the savestate if needed, validates the header, terminates the current
  // title, restores every subsystem, and wakes the restored threads (they
  // were created suspended; they run once the caller releases its freeze
  // and unpauses the subsystems).

  // Compressed savestates (zlib container, see CompressFile)
  // are decompressed to a scratch file next to the save and restored from
  // there; uncompressed legacy files are mmapped directly.
  std::filesystem::path map_path = path;
  ScopedDelete decompressed_scratch;
  if (IsCompressedSavestate(path)) {
    decompressed_scratch.path = path;
    decompressed_scratch.path += ".tmp";
    decompressed_scratch.armed = true;
    XELOGI("savestate: decompressing {}...", path.string());
    const auto t0 = std::chrono::steady_clock::now();
    if (!DecompressFile(path, decompressed_scratch.path)) {
      XELOGE("savestate: decompression failed");
      return SavestateResult::kFileError;
    }
    XELOGI("savestate: decompressed in {} ms",
           std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - t0)
               .count());
    map_path = decompressed_scratch.path;
  }

  // Restore the emulator state from a file
  auto map = MappedMemory::Open(map_path, MappedMemory::Mode::kReadWrite);
  if (!map) {
    XELOGE("savestate: restore mmap failed");
    return SavestateResult::kFileError;
  }

  // Validate the header BEFORE pausing/terminating anything: a
  // title mismatch must abort harmlessly (games booted from a launcher xex
  // register the real title only later; terminating the bootstrap title
  // before the check used to kill the session on early boot restores).
  {
    ByteStream peek(map->data(), map->size());
    if (peek.Read<uint32_t>() != kEmulatorSaveSignature) {
      XELOGE("savestate: bad signature");
      return SavestateResult::kBadFormat;
    }
    constexpr uint32_t kSavestateFormatVersion = 3;
    const uint32_t saved_format_version = peek.Read<uint32_t>();
    if (saved_format_version != kSavestateFormatVersion) {
      XELOGE("savestate: format version {} != {} (save made by an older "
             "build); create a new savestate",
             saved_format_version, kSavestateFormatVersion);
      return SavestateResult::kBadFormat;
    }
    auto saved_has_title = peek.Read<bool>();
    std::optional<uint32_t> saved_title;
    if (saved_has_title) {
      saved_title = peek.Read<uint32_t>();
    }
    // The guest clock ticks live right after the title id in the
    // main stream; rewind here so the freshly resumed threads (and the 1ms
    // KTHREAD tick writer) see save-time clocks from the very first update.
    const bool saved_clock = peek.Read<bool>();
    if (saved_clock) {
      const uint64_t saved_ticks = peek.Read<uint64_t>();
      const uint64_t saved_irq = peek.Read<uint64_t>();
      Clock::RestoreGuestClockTicks(saved_ticks, saved_irq);
      XELOGI("savestate: guest clock rewound to {} ticks / irq {}", saved_ticks,
             saved_irq);
    }
    if (saved_title.has_value() && title_id_.has_value() &&
        saved_title.value() != title_id_.value()) {
      // The slot file name already encodes the game (URI hash) and
      // the launcher picked it, so a mismatch here is emulator bookkeeping
      // variance (launcher xex / older save), not a wrong-game restore.
      // Continue with the restore.
      XELOGW("savestate: running title {:08X} != saved {:08X}; restoring "
             "anyway (slot belongs to this game)",
             title_id_.value(), saved_title.value());
      title_id_ = saved_title;
    }
  }

  XELOGI("savestate: LoadState begin");
  restoring_ = true;
  struct RestoringReset {
    Emulator* emulator;
    ~RestoringReset() { emulator->restoring_ = false; }
  } restoring_reset{this};

  // The caller's freeze holds a global lock level on Android; the recursive
  // global lock nests safely under it here.
  auto lock = global_critical_region::AcquireDirect();
  ByteStream stream(map->data(), map->size());
  if (stream.Read<uint32_t>() != kEmulatorSaveSignature) {
    return SavestateResult::kBadFormat;
  }
  constexpr uint32_t kSavestateFormatVersion = 3;
  if (stream.Read<uint32_t>() != kSavestateFormatVersion) {
    XELOGE("savestate: format version mismatch (main read)");
    return SavestateResult::kBadFormat;
  }

  auto has_title_id = stream.Read<bool>();
  std::optional<uint32_t> title_id;
  if (!has_title_id) {
    title_id = {};
  } else {
    title_id = stream.Read<uint32_t>();
  }
  // Guest clock field - consumed for stream alignment; the early
  // header peek above already performed the rewind.
  if (stream.Read<bool>()) {
    stream.Read<uint64_t>();
    stream.Read<uint64_t>();
  }
  if (title_id_.has_value() && title_id.has_value() &&
      title_id_.value() != title_id.value()) {
    // See the early header check - continue instead of aborting.
    XELOGW("savestate: title mismatch {:08X} != {:08X}; restoring anyway",
           title_id_.value(), title_id.value());
    title_id_ = title_id;
  }
  if (!title_id_.has_value() && title_id.has_value()) {
    // Early boot-restore: the title id may not be registered yet;
    // adopt the savestate's (terminate+restore rebuilds the title anyway).
    title_id_ = title_id;
  }

  // Terminate any loaded titles.
  XELOGI("savestate: restore terminating title...");
  kernel_state_->TerminateTitle();
  XELOGI("savestate: restore title terminated");

#if XE_PLATFORM_AX360E
  // All old guest threads are gone; release the park request so the restored
  // threads don't immediately park again when they replay their exports.
  cpu::backend::a64::A64Backend::g_savestate_park_flag.store(
      0, std::memory_order_release);
#endif

  if (!processor_->Restore(&stream)) {
    XELOGE("Could not restore processor!");
    return SavestateResult::kRestoreFailed;
  }
  XELOGI("savestate: restored processor");
  if (!graphics_system_->Restore(&stream)) {
    XELOGE("Could not restore graphics system!");
    return SavestateResult::kRestoreFailed;
  }
  XELOGI("savestate: restored graphics");
  if (!audio_system_->Restore(&stream)) {
    XELOGE("Could not restore audio system!");
    return SavestateResult::kRestoreFailed;
  }
  XELOGI("savestate: restored audio");
  if (!kernel_state_->Restore(&stream)) {
    XELOGE("Could not restore kernel state!");
    return SavestateResult::kRestoreFailed;
  }
  XELOGI("savestate: restored kernel");
  if (!memory_->Restore(&stream)) {
    XELOGE("Could not restore memory!");
    return SavestateResult::kRestoreFailed;
  }
  XELOGI("savestate: restored memory");

  // Update the main thread.
  auto threads =
      kernel_state_->object_table()->GetObjectsByType<kernel::XThread>();
  for (auto thread : threads) {
    if (thread->main_thread()) {
      main_thread_ = thread;
      break;
    }
  }

  // 读档可能把游戏换掉了(启动器 xex 的存档、别的游戏的存档):让金手指
  // 引擎按恢复后的游戏重新对一遍。只是记一笔,不在这里读写文件。
  if (cheat_engine_) {
    cheat_engine_->NotifyTitle(title_id_.value_or(0), title_name_);
  }

#if XE_PLATFORM_AX360E
  // Release the global lock before waking the restored threads (they were
  // created suspended). They may still block on the caller's freeze level
  // until it thaws - by design.
  lock.unlock();
  for (auto thread : threads) {
    if (thread->thread()) {
      thread->thread()->Resume(nullptr);
    }
  }
#endif

  return SavestateResult::kSuccess;
}

const std::filesystem::path Emulator::GetNewDiscPath(
    std::string window_message) {
  // GTK only allows widgets to be built on the UI thread, and XamSwapDisc
  // calls this from a guest thread.
  ui::Window* window = display_window();
  if (window && !window->app_context().IsInUIThread()) {
    std::filesystem::path path;
    if (!window->app_context().CallInUIThreadSynchronous(
            [this, &window_message, &path]() {
              path = ShowDiscPicker(window_message);
            })) {
      return std::filesystem::path();
    }
    return path;
  }
  return ShowDiscPicker(window_message);
}

const std::filesystem::path Emulator::ShowDiscPicker(
    std::string window_message) {
  std::filesystem::path path = "";

  auto file_picker = xe::ui::FilePicker::Create();
  file_picker->set_mode(ui::FilePicker::Mode::kOpen);
  file_picker->set_type(ui::FilePicker::Type::kFile);
  file_picker->set_multi_selection(false);
  file_picker->set_title(!window_message.empty() ? window_message
                                                 : "Select Content Package");
  file_picker->set_extensions({
      {"Supported Files", "*.iso;*.xex;*.xcp;*.*"},
      {"Disc Image (*.iso)", "*.iso"},
      {"Xbox Executable (*.xex)", "*.xex"},
      {"All Files (*.*)", "*.*"},
  });

  if (file_picker->Show()) {
    auto selected_files = file_picker->selected_files();
    if (!selected_files.empty()) {
      path = selected_files[0];
    }
  }
  return path;
}

bool Emulator::ExceptionCallbackThunk(Exception* ex, void* data) {
  return reinterpret_cast<Emulator*>(data)->ExceptionCallback(ex);
}

bool Emulator::ExceptionCallback(Exception* ex) {
  // Check to see if the exception occurred in guest code.
  auto code_cache = processor()->backend()->code_cache();
  auto code_base = code_cache->execute_base_address();
  auto code_end = code_base + code_cache->total_size();

  if (!processor()->is_debugger_attached() && debugging::IsDebuggerAttached()) {
    // If Xenia's debugger isn't attached but another one is, pass it to that
    // debugger.
    return false;
  } else if (processor()->is_debugger_attached()) {
    // Let the debugger handle this exception. It may decide to continue past
    // it (if it was a stepping breakpoint, etc).
    return processor()->OnUnhandledException(ex);
  }

  if (!(ex->pc() >= code_base && ex->pc() < code_end)) {
    // Didn't occur in guest code. Let it pass.
    return false;
  }

  // Diagnostic + safety: an exception can arrive on a HOST thread that
  // executes guest code (command-processor / audio worker running a guest
  // callback). For those, XThread::GetCurrentThread() is null and the dump
  // below would dereference it (assert in debug, SIGSEGV in release). Log the
  // fault up-front so release boot crashes are diagnosable.
  auto* current = kernel::XThread::GetCurrentThread();
  XELOGE(
      "guest exception: code={} host_pc={:016X} fault={:016X} "
      "current_thread={:p}",
      static_cast<int>(ex->code()), ex->pc(), ex->fault_address(),
      static_cast<void*>(current));
  if (!current) {
    XELOGE(
        "guest exception on a host thread (no current XThread); "
        "cannot dump/suspend - propagating");
    return false;
  }

  // Within range. Pause the emulator and eat the exception.
  Pause();

  // Dump information into the log.
  auto current_thread = kernel::XThread::GetCurrentThread();
  assert_not_null(current_thread);

  auto guest_function = code_cache->LookupFunction(ex->pc());
  assert_not_null(guest_function);

  auto context = current_thread->thread_state()->context();

  std::string crash_msg;
  crash_msg.append("==== CRASH DUMP ====\n");
  crash_msg.append(fmt::format("Thread ID (Host: 0x{:08X} / Guest: 0x{:08X})\n",
                               current_thread->thread()->system_id(),
                               current_thread->thread_id()));
  crash_msg.append(
      fmt::format("Thread Handle: 0x{:08X}\n", current_thread->handle()));
  crash_msg.append(
      fmt::format("PC: 0x{:08X}\n",
                  guest_function->MapMachineCodeToGuestAddress(ex->pc())));
  if (ex->code() == Exception::Code::kAccessViolation) {
    const char* op_str = "unknown";
    if (ex->access_violation_operation() ==
        Exception::AccessViolationOperation::kRead) {
      op_str = "read";
    } else if (ex->access_violation_operation() ==
               Exception::AccessViolationOperation::kWrite) {
      op_str = "write";
    }
    crash_msg.append(fmt::format("Access Violation: {} at 0x{:016X}\n", op_str,
                                 ex->fault_address()));
  } else if (ex->code() == Exception::Code::kIllegalInstruction) {
    crash_msg.append("Illegal Instruction\n");
  }
  crash_msg.append("Registers:\n");
  for (int i = 0; i < 32; i++) {
    crash_msg.append(fmt::format(" r{:<3} = {:016X}\n", i, context->r[i]));
  }
  for (int i = 0; i < 32; i++) {
    crash_msg.append(fmt::format(" f{:<3} = {:016X} = (double){} = (float){}\n",
                                 i,
                                 *reinterpret_cast<uint64_t*>(&context->f[i]),
                                 context->f[i], *(float*)&context->f[i]));
  }
  for (int i = 0; i < 128; i++) {
    crash_msg.append(
        fmt::format(" v{:<3} = [0x{:08X}, 0x{:08X}, 0x{:08X}, 0x{:08X}]\n", i,
                    context->v[i].u32[0], context->v[i].u32[1],
                    context->v[i].u32[2], context->v[i].u32[3]));
  }
  // Code context: 32B before / 32B after the guest PC, hex - lets
  // the crash be disassembled offline from the log alone.
  {
    const uint32_t crash_guest_pc =
        guest_function->MapMachineCodeToGuestAddress(ex->pc());
    const uint32_t code_start = crash_guest_pc >= 32 ? crash_guest_pc - 32 : 0;
    const auto* code_bytes =
        memory_->TranslateVirtual<const uint8_t*>(code_start);
    if (code_bytes) {
      crash_msg.append(fmt::format("Code around 0x{:08X} (PC=0x{:08X}):\n",
                                   code_start, crash_guest_pc));
      for (int row = 0; row < 4; row++) {
        uint32_t rowva = code_start + row * 16;
        crash_msg.append(fmt::format(
            " {:08X}: {:02X}{:02X}{:02X}{:02X} {:02X}{:02X}{:02X}{:02X} "
            "{:02X}{:02X}{:02X}{:02X} {:02X}{:02X}{:02X}{:02X}\n",
            rowva, code_bytes[row * 16 + 0], code_bytes[row * 16 + 1],
            code_bytes[row * 16 + 2], code_bytes[row * 16 + 3],
            code_bytes[row * 16 + 4], code_bytes[row * 16 + 5],
            code_bytes[row * 16 + 6], code_bytes[row * 16 + 7],
            code_bytes[row * 16 + 8], code_bytes[row * 16 + 9],
            code_bytes[row * 16 + 10], code_bytes[row * 16 + 11],
            code_bytes[row * 16 + 12], code_bytes[row * 16 + 13],
            code_bytes[row * 16 + 14], code_bytes[row * 16 + 15]));
      }
    } else {
      crash_msg.append(
          fmt::format("Code around 0x{:08X}: UNMAPPED\n", code_start));
    }
  }
  XELOGE("{}", crash_msg);
  std::string crash_dlg = fmt::format(
      "The guest has crashed.\n\n"
      "Xenia has now paused itself.\n\n"
      "{}",
      crash_msg);
  // Display a dialog telling the user the guest has crashed.
  if (display_window_ && imgui_drawer_) {
    display_window_->app_context().CallInUIThreadSynchronous([this,
                                                              &crash_dlg]() {
      xe::ui::ImGuiDialog::ShowMessageBox(imgui_drawer_, "Uh-oh!", crash_dlg);
    });
  }

  // Now suspend ourself (we should be a guest thread).
  current_thread->Suspend(nullptr);

  // We should not arrive here!
  assert_always();
  return false;
}

void Emulator::WaitUntilExit() {
  while (true) {
    if (main_thread_) {
      xe::threading::Wait(main_thread_->thread(), false);
    }

    if (restoring_) {
      restore_fence_.Wait();
    } else {
      // Not restoring and the thread exited. We're finished.
      break;
    }
  }

  on_exit();
}

void Emulator::AddGameConfigLoadCallback(GameConfigLoadCallback* callback) {
  assert_not_null(callback);
  // Game config load callbacks handling is entirely in the UI thread.
  assert_true(!display_window_ ||
              display_window_->app_context().IsInUIThread());
  // Check if already added.
  if (std::ranges::find(std::as_const(game_config_load_callbacks_), callback) !=
      game_config_load_callbacks_.cend()) {
    return;
  }
  game_config_load_callbacks_.push_back(callback);
}

void Emulator::RemoveGameConfigLoadCallback(GameConfigLoadCallback* callback) {
  assert_not_null(callback);
  // Game config load callbacks handling is entirely in the UI thread.
  assert_true(!display_window_ ||
              display_window_->app_context().IsInUIThread());
  auto it =
      std::ranges::find(std::as_const(game_config_load_callbacks_), callback);
  if (it == game_config_load_callbacks_.cend()) {
    return;
  }
  if (game_config_load_callback_loop_next_index_ != SIZE_MAX) {
    // Actualize the next callback index after the erasure from the vector.
    size_t existing_index =
        size_t(std::distance(game_config_load_callbacks_.cbegin(), it));
    if (game_config_load_callback_loop_next_index_ > existing_index) {
      --game_config_load_callback_loop_next_index_;
    }
  }
  game_config_load_callbacks_.erase(it);
}

std::string Emulator::FindLaunchModule() {
  std::string path(fmt::format("{}\\", kDefaultGameSymbolicLink));

  auto xam = kernel_state()->GetKernelModule<kernel::xam::XamModule>("xam.xex");

  if (!xam->loader_data().launch_path.empty()) {
    std::string symbolic_link_path;
    if (kernel_state_->file_system()->FindSymbolicLink(kDefaultGameSymbolicLink,
                                                       symbolic_link_path)) {
      std::filesystem::path file_path = symbolic_link_path;
      // Remove previous symbolic links.
      // Some titles can provide root within specific directory.
      kernel_state_->file_system()->UnregisterSymbolicLink(
          kDefaultPartitionSymbolicLink);
      kernel_state_->file_system()->UnregisterSymbolicLink(
          kDefaultGameSymbolicLink);

      file_path /= std::filesystem::path(xam->loader_data().launch_path);
      const auto registered_path =
          xe::path_to_utf8(file_path.parent_path()) + kGuestPathSeparator;

      kernel_state_->file_system()->RegisterSymbolicLink(
          kDefaultPartitionSymbolicLink, registered_path);
      kernel_state_->file_system()->RegisterSymbolicLink(
          kDefaultGameSymbolicLink, registered_path);

      return xe::path_to_utf8(file_path);
    }
  }

  if (!cvars::launch_module.empty()) {
    return path + cvars::launch_module;
  }

  return path + "default.xex";
}

static std::string format_version(xex2_version version) {
  // fmt::format doesn't like bit fields we use + to bypass it
  return fmt::format("{}.{}.{}.{}", +version.major, +version.minor,
                     +version.build, +version.qfe);
}

X_STATUS Emulator::CompleteLaunch(const std::filesystem::path& path,
                                  const std::string_view module_path) {
  // Making changes to the UI (setting the icon) and executing game config
  // load callbacks which expect to be called from the UI thread.
  // If not on UI thread, dispatch to it synchronously.
  if (!display_window_->app_context().IsInUIThread()) {
    X_STATUS result = X_STATUS_UNSUCCESSFUL;
    display_window_->app_context().CallInUIThreadSynchronous(
        [this, &path, &module_path, &result]() {
          result = CompleteLaunch(path, module_path);
        });
    return result;
  }

  // Setup NullDevices for raw HDD partition accesses
  // Cache/STFC code baked into games tries reading/writing to these
  // By using a NullDevice that just returns success to all IO requests it
  // should allow games to believe cache/raw disk was accessed successfully

  // NOTE: this should probably be moved to xenia_main.cc, but right now we
  // need to register the \Device\Harddisk0\ NullDevice _after_ the
  // \Device\Harddisk0\Partition1 HostPathDevice, otherwise requests to
  // Partition1 will go to this. Registering during CompleteLaunch allows us
  // to make sure any HostPathDevices are ready beforehand. (see comment above
  // cache:\ device registration for more info about why)
  auto null_paths = {std::string("\\Partition0"), std::string("\\Cache0"),
                     std::string("\\Cache1")};
  auto null_device =
      std::make_unique<vfs::NullDevice>("\\Device\\Harddisk0", null_paths);
  if (null_device->Initialize()) {
    file_system_->RegisterDevice(std::move(null_device));
  }

  // Reset state.
  title_id_ = std::nullopt;
  title_name_ = "";
  title_version_ = "";
  if (cheat_engine_) {
    // 旧游戏的金手指表先收起来,新游戏的等下面 title id 定了再换上。
    cheat_engine_->NotifyTitle(0, "");
  }
  display_window_->SetIcon(nullptr, 0);

  // Allow xam to request module loads.
  auto xam = kernel_state()->GetKernelModule<kernel::xam::XamModule>("xam.xex");

  XELOGI("Loading module {}", module_path);
  auto module = kernel_state_->LoadUserModule(module_path);
  if (!module) {
    XELOGE("Failed to load user module {}", path);
    return X_STATUS_NOT_FOUND;
  }

  if (!module->is_executable()) {
    kernel_state_->UnloadUserModule(module, false);
    XELOGE("Failed to load user module {}", path);
    return X_STATUS_NOT_SUPPORTED;
  }

  X_RESULT result = kernel_state_->ApplyTitleUpdate(module);
  if (XFAILED(result)) {
    XELOGE("Failed to apply title update! Cannot run module {}", path);
    return result;
  }

  result = kernel_state_->FinishLoadingUserModule(module);
  if (XFAILED(result)) {
    XELOGE("Failed to initialize user module {}", path);
    return result;
  }
  // Grab the current title ID.
  xex2_opt_execution_info* info = nullptr;
  uint32_t workspace_address = 0;
  module->GetOptHeader(XEX_HEADER_EXECUTION_INFO, &info);

  kernel_state_->memory()
      ->LookupHeapByType(false, 0x1000)
      ->Alloc(module->workspace_size(), 0x1000,
              kMemoryAllocationReserve | kMemoryAllocationCommit,
              kMemoryProtectRead | kMemoryProtectWrite, false,
              &workspace_address);

  if (!info) {
    title_id_ = 0;
  } else {
    title_id_ = info->title_id;
    auto title_version = info->version();
    if (title_version.value != 0) {
      title_version_ = format_version(title_version);
    }
  }

  // Try and load the resource database (xex only).
  if (module->title_id()) {
    auto title_id = fmt::format("{:08X}", module->title_id());

    // Load the per-game configuration file and make sure updates are handled
    // by the callbacks.
    config::LoadGameConfig(title_id);
    assert_true(game_config_load_callback_loop_next_index_ == SIZE_MAX);
    game_config_load_callback_loop_next_index_ = 0;
    while (game_config_load_callback_loop_next_index_ <
           game_config_load_callbacks_.size()) {
      game_config_load_callbacks_[game_config_load_callback_loop_next_index_++]
          ->PostGameConfigLoad();
    }
    game_config_load_callback_loop_next_index_ = SIZE_MAX;

    const auto db = kernel_state_->module_xdbf(module);

    game_info_database_ =
        std::make_unique<kernel::util::GameInfoDatabase>(db.get());
    kernel_state_->xam_state()->LoadSpaInfo(db.get());

    kernel_state_->xam_state()->user_tracker()->AddTitleToPlayedList();

    if (game_info_database_->IsValid()) {
      title_name_ = game_info_database_->GetTitleName(static_cast<XLanguage>(
          kernel_state_->xconfig()->ReadSetting<uint32_t>(
              kernel::XCONFIG_USER_CATEGORY, kernel::XCONFIG_USER_LANGUAGE)));
      XELOGI("Title name: {}", title_name_);

      // Show achievments data
      tabulate::Table table;
      table.format().multi_byte_characters(true);
      table.add_row({"ID", "Title", "Description", "Type", "Gamerscore"});

      const std::vector<kernel::util::GameInfoDatabase::Achievement>
          achievement_list = game_info_database_->GetAchievements();
      for (const kernel::util::GameInfoDatabase::Achievement& entry :
           achievement_list) {
        const std::string type = GetAchievementTypeName(
            kernel::xam::GetAchievementType(entry.flags));

        table.add_row({fmt::format("{}", entry.id), entry.label,
                       entry.description, type,
                       fmt::format("{}", entry.gamerscore)});
      }
      XELOGI("\n-------------------- ACHIEVEMENTS --------------------\n{}",
             table.str());

      const std::vector<kernel::util::GameInfoDatabase::Property>
          properties_list = game_info_database_->GetProperties();

      // 4D5307DC SPA contains a lot of properties, limit properties to log.
      const auto properties_list_limit =
          properties_list | std::views::take(150);

      table = tabulate::Table();
      table.format().multi_byte_characters(true);
      table.add_row({"ID", "Name", "Matchmaking", "Data Size"});

      for (const kernel::util::GameInfoDatabase::Property& entry :
           properties_list_limit) {
        std::string label =
            string_util::remove_eol(string_util::trim(entry.description));

        table.add_row({fmt::format("{:08X}", entry.id), label,
                       entry.is_matchmaking ? "True" : "False",
                       fmt::format("{}", entry.data_size)});
      }

      std::string properties_totals;

      if (properties_list.size() > properties_list_limit.size()) {
        properties_totals =
            fmt::format("\nProperties: {}/{}", properties_list_limit.size(),
                        properties_list.size());
      }

      XELOGI("\n-------------------- PROPERTIES --------------------{}\n{}",
             properties_totals.c_str(), table.str());

      const std::vector<kernel::util::GameInfoDatabase::Context> contexts_list =
          game_info_database_->GetContexts();

      table = tabulate::Table();
      table.format().multi_byte_characters(true);
      table.add_row(
          {"ID", "Name", "Matchmaking", "Default Value", "Max Value"});

      for (const kernel::util::GameInfoDatabase::Context& entry :
           contexts_list) {
        std::string label =
            string_util::remove_eol(string_util::trim(entry.description));

        table.add_row({fmt::format("{:08X}", entry.id), label,
                       entry.is_matchmaking ? "True" : "False",
                       fmt::format("{}", entry.default_value),
                       fmt::format("{}", entry.max_value)});
      }
      XELOGI("\n-------------------- CONTEXTS --------------------\n{}",
             table.str());

      const std::vector<kernel::util::GameInfoDatabase::StatsView> stats_views =
          game_info_database_->GetStatsViews();

      // 4D5307EA SPA contains a lot of stats, limit views to log.
      const auto stats_views_limit = stats_views | std::views::take(100);

      table = tabulate::Table();
      table.format().multi_byte_characters(true);
      table.add_row({"ID", "View Type", "Name", "Skilled", "Arbitrated",
                     "Hidden", "Team View", "Online Only"});

      for (const kernel::util::GameInfoDatabase::StatsView& entry :
           stats_views_limit) {
        const std::string name =
            string_util::remove_eol(string_util::trim(entry.view.name));

        const std::string view_type =
            kernel::xam::GetViewTypeName(entry.view.view_type);

        table.add_row({fmt::format("{:08X}", entry.view.id), view_type, name,
                       entry.view.skilled ? "True" : "False",
                       entry.view.arbitrated ? "True" : "False",
                       entry.view.hidden ? "True" : "False",
                       entry.view.team_view ? "True" : "False",
                       entry.view.online_only ? "True" : "False"});
      }

      std::string stats_view_totals;

      if (stats_views.size() > stats_views_limit.size()) {
        stats_view_totals = fmt::format(
            "\nViews: {}/{}", stats_views_limit.size(), stats_views.size());
      }
      XELOGI("\n-------------------- STATS VIEWS --------------------{}\n{}",
             stats_view_totals.c_str(), table.str());

      const std::vector<kernel::util::GameInfoDatabase::PresenceMode>
          presence_modes = game_info_database_->GetPresenceModes();

      table = tabulate::Table();
      table.format().multi_byte_characters(true);
      table.add_row({"Context Value", "Contexts Count", "Properties Count"});

      for (const kernel::util::GameInfoDatabase::PresenceMode& entry :
           presence_modes) {
        table.add_row(
            {fmt::format("{}", entry.context_value),
             fmt::format("{}", entry.property_bag.contexts.size()),
             fmt::format("{}", entry.property_bag.properties.size())});
      }
      XELOGI("\n-------------------- PRESENCE MODES --------------------\n{}",
             table.str());

      auto icon_block = game_info_database_->GetIcon();
      if (!icon_block.empty()) {
        display_window_->SetIcon(icon_block.data(), icon_block.size());
      }
    }
  }

  // Initialize shader storage asynchronously - pipeline compilation happens in
  // background while the game goes through its normal startup (loading screens,
  // intro videos, etc.). With async_shader_compilation enabled, draws are
  // skipped until pipelines are ready, so this is safe. By the time actual
  // gameplay starts, most cached pipelines should be compiled.
  if (graphics_system_) {
    on_shader_storage_initialization(true);
    graphics_system_->InitializeShaderStorage(
        cache_root_, title_id_.value(), false,
        [this]() { on_shader_storage_initialization(false); });
  }

  auto main_thread = kernel_state_->LaunchModule(module);
  if (!main_thread) {
    return X_STATUS_UNSUCCESSFUL;
  }
  main_thread_ = main_thread;
  on_launch(title_id_.value(), title_name_);
  if (cheat_engine_) {
    cheat_engine_->NotifyTitle(title_id_.value(), title_name_);
  }

  // Plugins must be loaded after calling LaunchModule() and
  // FinishLoadingUserModule() which will apply TUs and patching to the main
  // xex.
  if (cvars::allow_plugins) {
    if (plugin_loader_->IsAnyPluginForTitleAvailable(title_id_.value(),
                                                     module->hash().value())) {
      plugin_loader_->LoadTitlePlugins(title_id_.value(),
                                       module->hash().value());
    }
  }

  // Resume the main thread now.
  // If the debugger has requested a suspend this will just decrement the
  // suspend count without resuming it until the debugger wants.
  main_thread_->Resume();

  return X_STATUS_SUCCESS;
}

}  // namespace xe
