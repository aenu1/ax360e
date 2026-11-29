// SPDX-License-Identifier: WTFPL
package aenu.ax360e;

import android.content.Context;
import android.os.Build;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.util.Log;
import android.view.InputDevice;

import java.util.ArrayList;
import java.util.List;

/**
 * 游戏手柄震动：把游戏 XInputSetState 的震动指令映射到
 * 已连接手柄的马达；开启"HID|phone_vibration"后同时用手机马达模拟。
 * 电机速度 0..65535，单马达设备取左右较大值映射振幅 1..255。
 */
public class RumbleManager {

    //native 每 100ms 心跳一次，效果时长取覆盖间隔的脉冲
    static final long RUMBLE_PULSE_MS = 350;

    //设置项 HID|phone_vibration：用手机震动模拟游戏中产生的手柄震动
    static volatile boolean phone_vibration_enabled = false;

    static Vibrator phone_vibrator;

    static void init(Context ctx, boolean phone_vibration) {
        phone_vibration_enabled = phone_vibration;
        try {
            phone_vibrator = (Vibrator) ctx.getSystemService(Context.VIBRATOR_SERVICE);
        } catch (Exception e) {
            phone_vibrator = null;
        }
    }

    static void rumble(int left_motor_speed, int right_motor_speed) {
        int strength = Math.max(left_motor_speed, right_motor_speed);
        if (strength == 0) {
            stop();
            return;
        }
        int amplitude = Math.max(1, (int) Math.round(strength * 255.0 / 65535.0));
        for (Vibrator v : get_gamepad_vibrators())
            vibrate(v, amplitude);
        if (phone_vibration_enabled && phone_vibrator != null)
            vibrate(phone_vibrator, amplitude);
    }

    static void stop() {
        for (Vibrator v : get_gamepad_vibrators())
            v.cancel();
        if (phone_vibrator != null)
            phone_vibrator.cancel();
    }

    static List<Vibrator> get_gamepad_vibrators() {
        List<Vibrator> out = new ArrayList<>();
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice dev = InputDevice.getDevice(id);
            if (dev == null || dev.isVirtual()) continue;
            int sources = dev.getSources();
            if ((sources & (InputDevice.SOURCE_GAMEPAD | InputDevice.SOURCE_JOYSTICK)) == 0)
                continue;
            Vibrator v = get_device_vibrator(dev);
            boolean has = v != null && v.hasVibrator();
            //Switch Pro 等 BT 手柄的震动不走安卓 evdev FF，这里会显示 hasVibrator=false(系统无此能力，非 bug)
            Log.d("ax360e_rumble","gamepad " + dev.getName() + " hasVibrator=" + has);
            if (has)
                out.add(v);
        }
        return out;
    }

    @SuppressWarnings("deprecation")
    static Vibrator get_device_vibrator(InputDevice dev) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            try {
                return dev.getVibratorManager().getDefaultVibrator();
            } catch (Exception ignored) {
            }
        }
        return dev.getVibrator();
    }

    static void vibrate(Vibrator v, int amplitude) {
        try {
            VibrationEffect effect;
            if (v.hasAmplitudeControl())
                effect = VibrationEffect.createOneShot(RUMBLE_PULSE_MS, amplitude);
            else
                effect = VibrationEffect.createOneShot(RUMBLE_PULSE_MS, VibrationEffect.DEFAULT_AMPLITUDE);
            v.vibrate(effect);
        } catch (Exception e) {
            Log.w("ax360e_rumble","vibrate failed: "+e);
        }
    }
}
