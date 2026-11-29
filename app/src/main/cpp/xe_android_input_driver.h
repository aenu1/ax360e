/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef AX360E_XE_ANDROID_INPUT_DRIVER_H
#define AX360E_XE_ANDROID_INPUT_DRIVER_H

#include <queue>

#include <chrono>
#include "xenia/base/mutex.h"
#include "xenia/hid/input_driver.h"
#include "xenia/ui/virtual_key.h"

namespace xe {
    namespace hid {
        namespace android {

            class AndroidInputDriver final : public InputDriver {
            public:
                struct KeyStatus{
                    ui::VirtualKey id;
                    bool pressed;
                    int value;
                };

                xe::global_critical_region global_critical_region_;

                std::array<KeyStatus, 24> key_status_;
                std::array<KeyStatus, 24> prev_key_status_;
                // Sub-frame tap latching: a key press shorter than
                // one poll interval (fast taps, injected input) would fall
                // entirely between GetState polls and be lost forever - the
                // ImGui UI polls at ~60Hz and never saw single A taps, so Xam
                // dialogs could not be confirmed. Each press is held visible
                // for at least kMinKeyHoldMs.
                static constexpr int kMinKeyHoldMs = 50;
                std::array<std::chrono::steady_clock::time_point, 24>
                    key_hold_until_{};
                std::array<bool, 24> key_release_pending_{};

                uint32_t key_status_mask_ = 0;

                uint32_t packet_number_ = 1;

                //Rumble：游戏每帧重发相同震动值，转发给 Java 最多 10Hz，
                //归零通知立即下发以便及时停止震动
                uint16_t last_rumble_left_ = 0;
                uint16_t last_rumble_right_ = 0;
                std::chrono::steady_clock::time_point last_rumble_notify_{};

                explicit AndroidInputDriver(xe::ui::Window* window, size_t window_z_order);
                ~AndroidInputDriver() override;

                X_STATUS Setup() override;

                X_RESULT GetCapabilities(uint32_t user_index, uint32_t flags,X_INPUT_CAPABILITIES* out_caps) override;
                X_RESULT GetState(uint32_t user_index, X_INPUT_STATE* out_state) override;
                X_RESULT SetState(uint32_t user_index, X_INPUT_VIBRATION* vibration) override;
                X_RESULT GetKeystroke(uint32_t user_index, uint32_t flags,X_INPUT_KEYSTROKE* out_keystroke) override;

                InputType GetInputType() const override;
                void OnKey(int key_index, bool pressed, short value);

            };
        }
    }
}

#endif //AX360E_XE_ANDROID_INPUT_DRIVER_H
