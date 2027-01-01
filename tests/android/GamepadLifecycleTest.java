// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.view.InputDevice;

/** Verifies Gamepad pair source checks for both halves of a fused Joy-Con pair. */
public final class GamepadLifecycleTest {
    private static void check(boolean value, String message) {
        if (!value) throw new AssertionError(message);
    }

    public static void main(String[] args) {
        int pad = InputDevice.SOURCE_GAMEPAD | InputDevice.SOURCE_JOYSTICK;
        int padMouse = pad | InputDevice.SOURCE_MOUSE | InputDevice.SOURCE_MOUSE_RELATIVE;
        int padTouch = pad | InputDevice.SOURCE_TOUCHPAD;

        check(Gamepad.samePairSources(pad, pad, false, 0, 0),
                "solo pad unchanged");
        check(Gamepad.samePairSources(pad, padMouse, false, 0, 0),
                "solo pad ignores mouse source churn");
        check(!Gamepad.samePairSources(pad, padTouch, false, 0, 0),
                "solo pad detects source change");

        check(Gamepad.samePairSources(pad, pad, true, pad, pad),
                "fused pair unchanged");
        check(Gamepad.samePairSources(pad, padMouse, true, pad, padMouse),
                "fused pair ignores mouse source churn on both halves");
        check(!Gamepad.samePairSources(padTouch, pad, true, pad, pad),
                "fused pair detects left source change");
        check(!Gamepad.samePairSources(pad, pad, true, pad, padTouch),
                "fused pair detects right source change");
        check(!Gamepad.samePairSources(pad, pad, true, padTouch, pad),
                "fused pair detects right source removal");
        check(Gamepad.samePairSources(pad, pad, false, pad, padTouch),
                "solo pad ignores unused right sources");

        System.out.println("GamepadLifecycleTest: ok");
    }
}
