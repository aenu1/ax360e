/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_EMULATOR_H_
#define XENIA_EMULATOR_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "xenia/apu/audio_media_player.h"
#include "xenia/base/delegate.h"
#include "xenia/base/exception_handler.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/game_info_database.h"
#include "xenia/kernel/util/xlast.h"
#include "xenia/memory.h"
#include "xenia/patcher/patcher.h"
#include "xenia/patcher/plugin_loader.h"
#include "xenia/ui/immediate_drawer.h"
#include "xenia/vfs/device.h"
#include "xenia/vfs/virtual_file_system.h"
#include "xenia/xbox.h"

#if XE_PLATFORM_AX360E
#include "../document_file.h"
#include "../xe_saf_xex_device.h"
#include "../xe_saf_stfs_device.h"
#include "../xe_saf_disc_image_device.h"
#include "../xe_saf_disc_archive_device.h"
#endif

namespace xe {
namespace apu {
class AudioSystem;
}  // namespace apu
namespace cheat {
class CheatEngine;
}  // namespace cheat
namespace cpu {
class ExportResolver;
class Processor;
class ThreadState;
}  // namespace cpu
namespace gpu {
class GraphicsSystem;
}  // namespace gpu
namespace hid {
class InputDriver;
class InputSystem;
}  // namespace hid
namespace ui {
class ImGuiDrawer;
class Window;
}  // namespace ui
}  // namespace xe

namespace xe {

constexpr fourcc_t kEmulatorSaveSignature = make_fourcc("XSAV");
static constexpr std::string_view kDefaultGameSymbolicLink = "GAME:";
static constexpr std::string_view kDefaultPartitionSymbolicLink = "D:";
static constexpr std::string_view kDefaultUpdateSymbolicLink = "UPDATE:";

// Outcome of a savestate operation. Replaces the old bool so callers
// (JNI/UI/tests) can tell "busy" and "old-format slot" apart from hard errors
// without parsing log lines.
enum class SavestateResult {
  kSuccess = 0,     // saved/loaded fine
  kBusy,            // another state operation (pause/save/load) holds the
                    // serialized lifecycle
  kDialogOpen,      // refused: an ImGui/Xam dialog is open (save only)
  kQuiesceFailed,   // audio/GPU subsystem workers did not settle in time
  kFreezeFailed,    // guest threads failed to park/freeze
  kFileError,       // file open/read/write/mmap (or decompress) failed
  kBadFormat,       // wrong signature or format version (old-build save)
  kSerializeFailed, // a subsystem failed to serialize during SaveState
  kRestoreFailed,   // a subsystem failed to restore during LoadState
};
// Stable short name for logs and the JNI bridge ("kSuccess", "kBusy", ...).
const char* SavestateResultName(SavestateResult result);

// The main type that runs the whole emulator.
// This is responsible for initializing and managing all the various subsystems.
class Emulator {
 public:
  // This is the class for the top-level callbacks. They may be called in an
  // undefined order, so among them there must be no dependencies on each other,
  // especially hierarchical ones. If hierarchical handling is needed, for
  // instance, if a specific implementation of a subsystem needs to handle
  // changes, but the entire implementation must be reloaded, the implementation
  // in this example _must not_ register / unregister its own callback - rather,
  // the proper ordering and hierarchy should be constructed in a single
  // callback (in this example, for the whole subsystem).
  //
  // All callbacks must be created and destroyed in the UI thread only (or the
  // thread that takes its place in the architecture of the specific app if
  // there's no UI), as they are invoked in the UI thread.
  class GameConfigLoadCallback {
   public:
    GameConfigLoadCallback(Emulator& emulator);
    GameConfigLoadCallback(const GameConfigLoadCallback& callback) = delete;
    GameConfigLoadCallback& operator=(const GameConfigLoadCallback& callback) =
        delete;
    virtual ~GameConfigLoadCallback();

    // The callback is invoked in the UI thread (or the thread that takes its
    // place in the architecture of the specific app if there's no UI).
    virtual void PostGameConfigLoad() = 0;

   protected:
    Emulator& emulator() const { return emulator_; }

   private:
    Emulator& emulator_;
  };

  explicit Emulator(const std::filesystem::path& command_line,
                    const std::filesystem::path& storage_root,
                    const std::filesystem::path& content_root,
                    const std::filesystem::path& cache_root);
  ~Emulator();

  // Full command line used when launching the process.
  const std::filesystem::path& command_line() const { return command_line_; }

  // Folder persistent internal emulator data is stored in.
  const std::filesystem::path& storage_root() const { return storage_root_; }

  // Folder guest content is stored in.
  const std::filesystem::path& content_root() const { return content_root_; }

  // Folder files safe to remove without significant side effects are stored in.
  const std::filesystem::path& cache_root() const { return cache_root_; }

  // Name of the title in the default language.
  const std::string& title_name() const { return title_name_; }

  // Version of the title as a string.
  const std::string& title_version() const { return title_version_; }

  // Currently running title ID
  uint32_t title_id() const {
    return !title_id_.has_value() ? 0 : title_id_.value();
  }

  // Are we currently running a title?
  bool is_title_open() const { return title_id_.has_value(); }

  // Window used for displaying graphical output. Can be null.
  ui::Window* display_window() const { return display_window_; }

  // ImGui drawer for various kinds of dialogs requested by the guest. Can be
  // null.
  ui::ImGuiDrawer* imgui_drawer() const { return imgui_drawer_; }

  // Guest memory system modelling the RAM (both virtual and physical) of the
  // system.
  Memory* memory() const { return memory_.get(); }

  // Virtualized processor that can execute PPC code.
  cpu::Processor* processor() const { return processor_.get(); }

  // Audio hardware emulation for decoding and playback.
  apu::AudioSystem* audio_system() const { return audio_system_.get(); }

  // Xbox media player (XMP) emulation for WMA and MP3 playback.
  apu::AudioMediaPlayer* audio_media_player() const {
    return audio_media_player_.get();
  }

  // GPU emulation for command list processing.
  gpu::GraphicsSystem* graphics_system() const {
    return graphics_system_.get();
  }

  // Human-interface Device (HID) adapters for controllers.
  hid::InputSystem* input_system() const { return input_system_.get(); }

  // Kernel function export table used to resolve exports when JITing code.
  cpu::ExportResolver* export_resolver() const {
    return export_resolver_.get();
  }

  // File systems mapped to disc images, folders, etc for games and save data.
  vfs::VirtualFileSystem* file_system() const { return file_system_.get(); }

  // The 'kernel', tracking all kernel objects and other state.
  // This is effectively the guest operating system.
  kernel::KernelState* kernel_state() const { return kernel_state_.get(); }

  patcher::Patcher* patcher() const { return patcher_.get(); }

  patcher::PluginLoader* plugin_loader() const { return plugin_loader_.get(); }

  kernel::util::GameInfoDatabase* game_info_database() const {
    return game_info_database_.get();
  }

  // 金手指(内存搜索/写入/锁定),Setup 之后可用。线程安全,任何线程都能调。
  cheat::CheatEngine* cheat_engine() const { return cheat_engine_.get(); }
  // Initializes the emulator and configures all components.
  // The given window is used for display and the provided functions are used
  // to create subsystems as required.
  // Once this function returns a game can be launched using one of the Launch
  // functions.
  X_STATUS Setup(
      ui::Window* display_window, ui::ImGuiDrawer* imgui_drawer,
      bool require_cpu_backend,
      std::function<std::unique_ptr<apu::AudioSystem>(cpu::Processor*)>
          audio_system_factory,
      std::function<std::unique_ptr<gpu::GraphicsSystem>()>
          graphics_system_factory,
      std::function<std::vector<std::unique_ptr<hid::InputDriver>>(ui::Window*)>
          input_driver_factory);

  // Terminates the currently running title.
  X_STATUS TerminateTitle();

  const std::unique_ptr<vfs::Device> CreateVfsDevice(
      const std::filesystem::path& path, const std::string_view mount_path);

  X_STATUS MountPath(const std::filesystem::path& path,
                     const std::string_view mount_path);

  enum class FileSignatureType {
    XEX0,
    XEXQ,
    XEXH,
    XEX25,
    XEX1,
    XEX2,
    ELF,
    CON,
    LIVE,
    PIRS,
    XISO,
    XBE,
    ZAR,
    EXE,
    Unknown
  };

  // Determine the executable signature
  FileSignatureType GetFileSignature(const std::filesystem::path& path);

  // Launches a game from the given file path.
  // This will attempt to infer the type of the given file (such as an iso, etc)
  // using heuristics.
  X_STATUS LaunchPath(const std::filesystem::path& path);

  // Launches a game from a .xex file by mounting the containing folder as if it
  // was an extracted STFS container.
  X_STATUS LaunchXexFile(const std::filesystem::path& path);

  // Launches a game from a disc image file (.iso, etc).
  X_STATUS LaunchDiscImage(const std::filesystem::path& path);

  // Launches a game from a disc archive file (.zar, etc).
  X_STATUS LaunchDiscArchive(const std::filesystem::path& path);

  // Launches a game from an STFS container file.
  X_STATUS LaunchStfsContainer(const std::filesystem::path& path);

  X_STATUS LaunchDefaultModule(const std::filesystem::path& path);

#if XE_PLATFORM_AX360E
  const std::unique_ptr<vfs::Device> CreateVfsDevice(
      std::unique_ptr<DocumentFile> path,
      std::unique_ptr<DocumentFile> data_dir, FileSignatureType type,
      const std::string_view mount_path);
  X_STATUS MountPath(std::unique_ptr<DocumentFile> path,
                     std::unique_ptr<DocumentFile> data_dir,
                     FileSignatureType type,
                     const std::string_view mount_path);
  X_STATUS LaunchXexFile(std::unique_ptr<DocumentFile> xex_path);
  X_STATUS LaunchDiscImage(std::unique_ptr<DocumentFile> path);
  X_STATUS LaunchDiscArchive(std::unique_ptr<DocumentFile> path);
  X_STATUS LaunchStfsContainer(std::unique_ptr<DocumentFile> path,
                               std::unique_ptr<DocumentFile> data_dir);
#endif

  enum class InstallState : uint8_t {
    preparing,
    pending,
    installing,
    installed,
    failed
  };

  constexpr static std::string_view installStateStringName[5] = {
      "Preparing", "Pending", "Installing", "Success", "Failed"};

  struct ContentInstallEntry {
    ContentInstallEntry(std::filesystem::path path) : path_(path) {};

    std::string name_{};
    std::filesystem::path path_;
    std::filesystem::path filename_;
    std::filesystem::path data_installation_path_;
    std::filesystem::path header_installation_path_;

    uint64_t content_size_ = 0;
    uint64_t currently_installed_size_ = 0;
    XContentType content_type_{};

    InstallState installation_state_{};
    X_STATUS installation_result_{};
    std::string installation_error_message_{};

    std::unique_ptr<ui::ImmediateTexture> icon_;
  };

  // Migrates data from content to content/xuid with respect to common data.
  X_STATUS DataMigration(const uint64_t xuid);

  X_STATUS ProcessContentPackageHeader(const std::filesystem::path& path,
                                       ContentInstallEntry& installation_info);

  // Extract content of package to content specific directory.
  X_STATUS InstallContentPackage(const std::filesystem::path& path,
                                 ContentInstallEntry& installation_info);

  X_STATUS ExtractContentPackage(const std::filesystem::path& path,
                                 ContentInstallEntry& installation_info);

  // Extract content of zar package to desired directory.
  X_STATUS ExtractZarchivePackage(const std::filesystem::path& path,
                                  const std::filesystem::path& extract_dir);

  // Pack contents of a folder into a zar package.
  X_STATUS CreateZarchivePackage(const std::filesystem::path& inputDirectory,
                                 const std::filesystem::path& outputFile);

  struct PackContext {
    std::filesystem::path outputFilePath;
    std::ofstream currentOutputFile;
    bool hasError{false};
  };

  void Pause();
  void Resume();
  bool is_paused() const { return paused_; }
  // Savestate lifecycle phase (0 idle, 1 pausing, 2 frozen,
  // 3 saving, 4 restoring, 5 resuming) for the UI. 全平台可用
  // (金手指回写线程靠它避开存读档)。
  static int SavestatePhase();
#if XE_PLATFORM_AX360E
  // Platform hook: returns false while the Android render surface
  // is torn down (app backgrounded). The savestate save/restore thaw defers
  // its final resume while false - un-parking the CP worker into a released
  // swapchain wedges it permanently (observed: a save that finished while
  // the app was backgrounded left the vblank pipeline dead for good).
  static bool (*surface_available)();
  static bool SurfaceAvailable() {
    return surface_available == nullptr || surface_available();
  }
  // Safe Android surface teardown support: park the CP worker (the
  // game present path) before the ANativeWindow is released; the attach path
  // un-parks it again unless the pause machinery / a state op owns it.
  bool QuiesceForSurfaceDetach();
  void UnquiesceAfterSurfaceAttach();
  bool detach_parked_ = false;
#endif

  // Instant save/load state - the ORCHESTRATED entry points used by
  // the JNI/UI/test paths: they pause the subsystem workers, freeze the
  // guest threads (Android park freeze / desktop suspend pause) around the
  // pure core below, and thaw afterwards.
  SavestateResult SaveToFile(const std::filesystem::path& path);
  SavestateResult RestoreFromFile(const std::filesystem::path& path);

  // Instant save/load state - the PURE serialization core,
  // deliberately separated from the pause/resume machinery: these perform NO
  // pausing, freezing or resuming of their own. Contract: the caller has
  // already frozen every guest thread and quiesced the subsystem workers
  // (e.g. via the savestate freeze helpers), and thaws/unpauses afterwards.
  // SaveState serializes into a scratch file and compresses it into `path`
  // (AXSSZL01 container); LoadState decompresses if needed, validates the
  // header, terminates the current title, restores every subsystem, and
  // leaves the restored threads resumed (they run once the caller thaws).
  SavestateResult SaveState(const std::filesystem::path& path);
  SavestateResult LoadState(const std::filesystem::path& path);

  // The game can request another title to be loaded.
  const std::filesystem::path GetNewDiscPath(std::string window_message = "");
  // Builds and runs the picker itself. UI thread only.
  const std::filesystem::path ShowDiscPicker(std::string window_message);

  void WaitUntilExit();

 public:
  xe::Delegate<uint32_t, const std::string_view> on_launch;
  xe::Delegate<bool> on_shader_storage_initialization;
  xe::Delegate<> on_patch_apply;
  xe::Delegate<> on_terminate;
  xe::Delegate<> on_exit;

 private:
  enum : uint64_t { EmulatorFlagDisclaimerAcknowledged = 1ULL << 0 };
  static uint64_t GetPersistentEmulatorFlags();
  static void SetPersistentEmulatorFlags(uint64_t new_flags);
  static bool ExceptionCallbackThunk(Exception* ex, void* data);
  bool ExceptionCallback(Exception* ex);

  void AddGameConfigLoadCallback(GameConfigLoadCallback* callback);
  void RemoveGameConfigLoadCallback(GameConfigLoadCallback* callback);

  std::string FindLaunchModule();

  X_STATUS CompleteLaunch(const std::filesystem::path& path,
                          const std::string_view module_path);

  std::filesystem::path command_line_;
  std::filesystem::path storage_root_;
  std::filesystem::path content_root_;
  std::filesystem::path cache_root_;

  std::string title_name_;
  std::string title_version_;

  ui::Window* display_window_ = nullptr;
  ui::ImGuiDrawer* imgui_drawer_ = nullptr;

  std::unique_ptr<Memory> memory_;

  // 比各子系统晚建、比它们先拆(它有自己的回写线程)。
  std::unique_ptr<cheat::CheatEngine> cheat_engine_;

  std::unique_ptr<cpu::Processor> processor_;
  std::unique_ptr<apu::AudioSystem> audio_system_;
  std::unique_ptr<apu::AudioMediaPlayer> audio_media_player_;
  std::unique_ptr<gpu::GraphicsSystem> graphics_system_;
  std::unique_ptr<hid::InputSystem> input_system_;

  std::unique_ptr<cpu::ExportResolver> export_resolver_;
  std::unique_ptr<vfs::VirtualFileSystem> file_system_;
  std::unique_ptr<patcher::Patcher> patcher_;
  std::unique_ptr<patcher::PluginLoader> plugin_loader_;

  std::unique_ptr<kernel::KernelState> kernel_state_;

  // Accessible only from the thread that invokes those callbacks (the UI thread
  // if the UI is available).
  std::vector<GameConfigLoadCallback*> game_config_load_callbacks_;
  // Using an index, not an iterator, because after the erasure, the adjustment
  // must be done for the vector element indices that would be in the iterator
  // range that would be invalidated.
  // SIZE_MAX if not currently in the game config load callback loop.
  size_t game_config_load_callback_loop_next_index_ = SIZE_MAX;

  kernel::object_ref<kernel::XThread> main_thread_;
  kernel::object_ref<kernel::XHostThread> plugin_loader_thread_;
  std::optional<uint32_t> title_id_;  // Currently running title ID
  std::unique_ptr<kernel::util::GameInfoDatabase> game_info_database_;

  std::atomic<bool> paused_{false};
  // (Windows 修复) 桌面 Pause() 本次实际挂起的线程句柄;Resume() 只放飞
  // 这些,绝不碰游戏自己保持挂起(created-suspended / SuspendThread)的线程
  // —— 旧 Resume 对 !is_running() 线程也强制恢复,把刚创建的 worker 提前
  // 放飞,读未初始化表项直接 AV(存档后 100% 复现的 ImGui 崩溃框)。
  std::vector<uint32_t> pause_suspended_handles_;
  bool restoring_;
  threading::Fence restore_fence_;  // Fired on restore finish.
};

}  // namespace xe

#endif  // XENIA_EMULATOR_H_
