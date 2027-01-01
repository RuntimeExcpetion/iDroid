// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

public final class MacKeyMapTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    private static void checkEq(int actual, int expected, String msg) {
        if (actual != expected) {
            throw new AssertionError(msg + ": expected 0x" + Integer.toHexString(expected)
                    + " got 0x" + Integer.toHexString(actual));
        }
    }

    public static void main(String[] args) {
        // Letters A..Z (29..54) -> 0x04..0x1D
        checkEq(MacKeyMap.androidKeyCodeToHid(29), 0x04, "A");
        checkEq(MacKeyMap.androidKeyCodeToHid(54), 0x1D, "Z");

        // Digits 1..9 (8..16) -> 0x1E..0x26, 0 (7) -> 0x27
        checkEq(MacKeyMap.androidKeyCodeToHid(8), 0x1E, "1");
        checkEq(MacKeyMap.androidKeyCodeToHid(16), 0x26, "9");
        checkEq(MacKeyMap.androidKeyCodeToHid(7), 0x27, "0");

        // F1..F12 (131..142) -> 0x3A..0x45, F13..F24 (326..337) -> 0x68..0x73
        checkEq(MacKeyMap.androidKeyCodeToHid(131), 0x3A, "F1");
        checkEq(MacKeyMap.androidKeyCodeToHid(142), 0x45, "F12");
        checkEq(MacKeyMap.androidKeyCodeToHid(326), MacKeyMap.HID_F13, "F13");
        checkEq(MacKeyMap.androidKeyCodeToHid(337), MacKeyMap.HID_F13 + 11, "F24");

        // Numpad
        checkEq(MacKeyMap.androidKeyCodeToHid(143), MacKeyMap.HID_NUM_LOCK, "NumLock");
        checkEq(MacKeyMap.androidKeyCodeToHid(144), MacKeyMap.HID_KP_0, "Numpad 0");
        checkEq(MacKeyMap.androidKeyCodeToHid(145), MacKeyMap.HID_KP_1, "Numpad 1");
        checkEq(MacKeyMap.androidKeyCodeToHid(153), MacKeyMap.HID_KP_1 + 8, "Numpad 9");
        checkEq(MacKeyMap.androidKeyCodeToHid(154), MacKeyMap.HID_KP_DIVIDE, "Numpad /");
        checkEq(MacKeyMap.androidKeyCodeToHid(155), MacKeyMap.HID_KP_MULTIPLY, "Numpad *");
        checkEq(MacKeyMap.androidKeyCodeToHid(156), MacKeyMap.HID_KP_SUBTRACT, "Numpad -");
        checkEq(MacKeyMap.androidKeyCodeToHid(157), MacKeyMap.HID_KP_ADD, "Numpad +");
        checkEq(MacKeyMap.androidKeyCodeToHid(158), MacKeyMap.HID_KP_DOT, "Numpad .");
        checkEq(MacKeyMap.androidKeyCodeToHid(159), MacKeyMap.HID_KP_COMMA, "Numpad ,");
        checkEq(MacKeyMap.androidKeyCodeToHid(160), MacKeyMap.HID_RETURN, "Numpad Enter");
        checkEq(MacKeyMap.androidKeyCodeToHid(161), MacKeyMap.HID_KP_EQUALS, "Numpad =");

        // System / extended keys
        checkEq(MacKeyMap.androidKeyCodeToHid(115), MacKeyMap.HID_CAPS_LOCK, "Caps Lock");
        checkEq(MacKeyMap.androidKeyCodeToHid(124), MacKeyMap.HID_INSERT, "Insert");
        checkEq(MacKeyMap.androidKeyCodeToHid(120), MacKeyMap.HID_SYSRQ, "SysRq");
        checkEq(MacKeyMap.androidKeyCodeToHid(116), MacKeyMap.HID_SCROLL_LOCK, "ScrollLock");
        checkEq(MacKeyMap.androidKeyCodeToHid(121), MacKeyMap.HID_PAUSE, "Pause/Break");
        checkEq(MacKeyMap.androidKeyCodeToHid(82), MacKeyMap.HID_MENU, "Menu");

        // JIS keycodes
        checkEq(MacKeyMap.androidKeyCodeToHid(217), MacKeyMap.HID_JIS_RO, "KEYCODE_RO");
        checkEq(MacKeyMap.androidKeyCodeToHid(215), MacKeyMap.HID_JIS_KANA_HIRAGANA, "KEYCODE_KATAKANA_HIRAGANA");
        checkEq(MacKeyMap.androidKeyCodeToHid(216), MacKeyMap.HID_JIS_YEN, "KEYCODE_YEN");
        checkEq(MacKeyMap.androidKeyCodeToHid(214), MacKeyMap.HID_LANG1_KANA, "KEYCODE_HENKAN");
        checkEq(MacKeyMap.androidKeyCodeToHid(218), MacKeyMap.HID_LANG1_KANA, "KEYCODE_KANA");
        checkEq(MacKeyMap.androidKeyCodeToHid(213), MacKeyMap.HID_LANG2_EISU, "KEYCODE_MUHENKAN");
        checkEq(MacKeyMap.androidKeyCodeToHid(212), MacKeyMap.HID_LANG2_EISU, "KEYCODE_EISU");

        // Linux evdev scancode fallbacks (ISO/JIS/OEM)
        checkEq(MacKeyMap.scanCodeToHid(86), MacKeyMap.HID_NON_US_BACKSLASH, "ISO 102nd");
        checkEq(MacKeyMap.scanCodeToHid(89), MacKeyMap.HID_JIS_RO, "scancode RO");
        checkEq(MacKeyMap.scanCodeToHid(92), MacKeyMap.HID_JIS_HENKAN, "scancode HENKAN");
        checkEq(MacKeyMap.scanCodeToHid(93), MacKeyMap.HID_JIS_KANA_HIRAGANA, "scancode KATAKANAHIRAGANA");
        checkEq(MacKeyMap.scanCodeToHid(94), MacKeyMap.HID_JIS_MUHENKAN, "scancode MUHENKAN");
        checkEq(MacKeyMap.scanCodeToHid(124), MacKeyMap.HID_JIS_YEN, "scancode YEN");
        checkEq(MacKeyMap.scanCodeToHid(122), MacKeyMap.HID_LANG1_KANA, "scancode HANGEUL");
        checkEq(MacKeyMap.scanCodeToHid(123), MacKeyMap.HID_LANG2_EISU, "scancode HANJA");
        checkEq(MacKeyMap.scanCodeToHid(183), MacKeyMap.HID_F13, "scancode F13");
        checkEq(MacKeyMap.scanCodeToHid(194), MacKeyMap.HID_F13 + 11, "scancode F24");
        checkEq(MacKeyMap.scanCodeToHid(127), MacKeyMap.HID_MENU, "scancode Compose/Menu");
        checkEq(MacKeyMap.scanCodeToHid(99), MacKeyMap.HID_SYSRQ, "scancode SysRq");
        checkEq(MacKeyMap.scanCodeToHid(58), MacKeyMap.HID_CAPS_LOCK, "scancode Caps Lock");
        checkEq(MacKeyMap.scanCodeToHid(70), MacKeyMap.HID_SCROLL_LOCK, "scancode ScrollLock");
        checkEq(MacKeyMap.scanCodeToHid(119), MacKeyMap.HID_PAUSE, "scancode Pause");
        checkEq(MacKeyMap.scanCodeToHid(110), MacKeyMap.HID_INSERT, "scancode Insert");
        checkEq(MacKeyMap.scanCodeToHid(0), 0, "unmapped scancode");

        // Modifier checks & Alt<->Cmd swap
        for (int u = MacKeyMap.HID_LCTRL; u <= MacKeyMap.HID_RGUI; u++) {
            check(MacKeyMap.isModifier(u), "modifier 0x" + Integer.toHexString(u));
        }
        check(!MacKeyMap.isModifier(MacKeyMap.HID_RETURN), "Return is not modifier");
        check(!MacKeyMap.isModifier(0), "0 is not modifier");
        checkEq(MacKeyMap.swapAltCmdUsage(MacKeyMap.HID_LALT), MacKeyMap.HID_LGUI, "swap LALT");
        checkEq(MacKeyMap.swapAltCmdUsage(MacKeyMap.HID_LGUI), MacKeyMap.HID_LALT, "swap LGUI");
        checkEq(MacKeyMap.swapAltCmdUsage(MacKeyMap.HID_RALT), MacKeyMap.HID_RGUI, "swap RALT");
        checkEq(MacKeyMap.swapAltCmdUsage(MacKeyMap.HID_RGUI), MacKeyMap.HID_RALT, "swap RGUI");
        checkEq(MacKeyMap.swapAltCmdUsage(MacKeyMap.HID_LCTRL), MacKeyMap.HID_LCTRL, "unchanged LCTRL");
        testCapsLockTransitions();
        testKeyboardRemoval();
        testOneShotCommand();
    }

    private static void testCapsLockTransitions() {
        MacKeyMap.HeldKeys keys = new MacKeyMap.HeldKeys();
        int caps = MacKeyMap.HID_CAPS_LOCK, letter = 0x04;
        check(keys.pressOrRepeat(1, caps), "first Caps Lock down toggles");
        check(!keys.pressOrRepeat(1, caps), "holding Caps Lock must not toggle again");
        check(!keys.pressOrRepeat(2, caps), "both keyboards share the guest key");
        check(!keys.release(1, caps) && keys.release(2, caps), "only last release is sent");
        check(keys.pressOrRepeat(1, caps) && keys.release(1, caps), "second tap toggles back");
        check(keys.pressOrRepeat(1, letter) && keys.pressOrRepeat(1, letter), "letters still repeat");
        check(keys.pressOrRepeat(1, MacKeyMap.HID_LSHIFT)
                && !keys.pressOrRepeat(1, MacKeyMap.HID_LSHIFT), "Shift still does not repeat");
    }

    private static void testKeyboardRemoval() {
        MacKeyMap.HeldKeys keys = new MacKeyMap.HeldKeys();
        int ctrl = MacKeyMap.HID_LCTRL, alt = MacKeyMap.HID_LALT, letter = 4;
        check(keys.press(2, ctrl), "first keyboard presses Ctrl");
        check(keys.pressedBy(2, ctrl) && !keys.pressedBy(3, ctrl), "per-device ownership");
        check(!keys.press(3, ctrl), "second keyboard also holds Ctrl");
        check(keys.press(2, letter) && keys.press(3, alt), "each keyboard also holds its own key");
        check(!keys.press(2, letter), "repeat preserves a single hold");
        java.util.BitSet released = keys.removeDevice(2);
        check(released.cardinality() == 1 && released.get(letter), "disconnect releases only unique keys");
        check(keys.get(ctrl) && keys.get(alt) && keys.hasModifier(), "remaining keyboard keeps both modifiers");
        check(!keys.release(2, ctrl), "late key-up from removed keyboard has no effect");
        check(keys.release(3, ctrl), "remaining keyboard releases Ctrl");
        keys.clear(alt);
        check(keys.isEmpty() && !keys.hasModifier(), "Alt mapping change drops Alt ownership");
        check(keys.press(2, ctrl) && !keys.press(3, ctrl), "shared modifier without disconnect");
        check(!keys.release(2, ctrl) && keys.get(ctrl), "first release keeps the shared modifier held");
        check(keys.release(3, ctrl) && keys.isEmpty(), "last release clears the shared modifier");
        check(keys.press(2, ctrl) && keys.press(3, letter), "new focus receives fresh holds");
        released = keys.clear();
        check(released.cardinality() == 2 && released.get(ctrl) && released.get(letter) && keys.isEmpty(),
                "focus loss releases all held keys");
        check(keys.press(2, ctrl) && keys.press(3, alt) && !keys.press(3, ctrl), "holds on two keyboards");
        java.util.Set<String> told = new java.util.TreeSet<>();
        keys.drain((device, key) -> told.add(device + ":" + key));
        check(told.equals(new java.util.HashSet<>(java.util.Arrays.asList("2:" + ctrl, "3:" + ctrl, "3:" + alt)))
                && keys.isEmpty(), "draining names each hold's keyboard");
        int command = MacKeyMap.HID_RGUI;
        MacKeyMap.HeldKeys recovered = new MacKeyMap.HeldKeys();
        check(keys.press(2, command) && keys.press(2, ctrl) && keys.press(3, alt), "canceled on two keyboards");
        recovered.takeKeyboardsHolding(keys, MacKeyMap.HID_LGUI, command);
        check(recovered.pressedBy(2, command) && recovered.pressedBy(2, ctrl) && !recovered.get(alt),
                "the recovered chord is one keyboard's");
        check(keys.pressedBy(3, alt) && !keys.get(command) && !keys.get(ctrl), "the other's still waits");
    }

    private static void testOneShotCommand() {
        MacKeyMap.HeldKeys keys = new MacKeyMap.HeldKeys();
        int c = MacKeyMap.androidKeyCodeToHid(31);
        // Tap Command on the key bar, then lose the keyboard before C-up.
        keys.press(2, c);
        check(MacKeyMap.HeldKeys.consumesLatch(keys.removeDevice(2)), "C-up consumes one-shot Command");
        check(!keys.release(2, c), "late C-up cannot affect another shortcut");
        check(!MacKeyMap.HeldKeys.consumesLatch(keys.removeDevice(2)), "duplicate disconnect");

        keys.press(2, MacKeyMap.HID_LSHIFT);
        check(!MacKeyMap.HeldKeys.consumesLatch(keys.removeDevice(2)), "modifier alone keeps Command");
        keys.press(2, c);
        keys.press(3, c);
        keys.press(2, MacKeyMap.HID_LCTRL);
        check(!MacKeyMap.HeldKeys.consumesLatch(keys.removeDevice(2)), "another keyboard still holds C");
        keys.press(3, MacKeyMap.HID_LSHIFT);
        check(MacKeyMap.HeldKeys.consumesLatch(keys.removeDevice(3)), "last C-up with Shift consumes Command");
    }
}
