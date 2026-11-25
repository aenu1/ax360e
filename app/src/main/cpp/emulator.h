// SPDX-License-Identifier: WTFPL

#ifndef APS3E_EMULATOR_H
#define APS3E_EMULATOR_H

#include <android/native_window_jni.h>
#include <string>

namespace ae{
    constexpr int BOOT_TYPE_WITH_PATH=1;
    constexpr int BOOT_TYPE_WITH_FD=2;
    constexpr int BOOT_TYPE_WITH_URI=3;
    extern int boot_type;

    extern std::string boot_game_path;
    extern int boot_game_fd;
    extern std::string boot_game_uri;

    extern ANativeWindow* window;
    extern int window_width;
    extern int window_height;

    // Safe surface teardown (implemented in ax360e_emu.cpp):
    // retire the swapchain on the xenia UI thread, park the CP worker and
    // only then release the ANativeWindow; deferred while a state op runs.
    extern void detach_surface_safe();
    // Attach counterpart: un-gate paints and un-park the CP if the detach
    // path parked it (and nothing else owns the lifecycle).
    extern void attach_surface_ready();

    extern void main_thr();
    extern void key_event(int key_code,bool pressed,int value);
    extern void surface_changed();
    extern bool is_running();
    extern bool is_paused();
    extern void pause();
    extern void resume();
    extern void quit();
    // savestate
    extern bool save_state(const std::string& path);
    extern int state_phase();
    extern bool load_state(const std::string& path);
}
#endif //APS3E_EMULATOR_H
