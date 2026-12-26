package com.openminis.app.display

import android.view.KeyEvent

/**
 * Android key events to Linux evdev key codes for wl_keyboard.
 *
 * A physical keyboard's [KeyEvent.getScanCode] already is the Linux input
 * code the kernel reported, so it passes through. Soft keyboards and IMEs
 * send key codes without a scan code; those go through [KEYCODE_TO_EVDEV].
 * Text the IME commits (letters, CJK, emoji) does not come through here: it
 * goes to the guest helper as text-input, or is typed through [textToKeys]
 * when no helper runs.
 */
object KeyMapper {

    fun evdevFor(keyCode: Int, scanCode: Int): Int {
        if (scanCode in 1..0x2ff) return scanCode
        return KEYCODE_TO_EVDEV[keyCode] ?: 0
    }

    fun evdevFor(event: KeyEvent): Int = evdevFor(event.keyCode, event.scanCode)

    /** One key press of the US layout: evdev code and whether Shift is held. */
    data class Stroke(val evdev: Int, val shift: Boolean)

    /**
     * Type ASCII text as key presses on a US layout, for when no guest helper
     * provides text-input. Characters outside the layout are skipped and
     * counted in [skipped].
     */
    fun textToKeys(text: String): Pair<List<Stroke>, Int> {
        val out = ArrayList<Stroke>(text.length)
        var skipped = 0
        for (ch in text) {
            val s = CHAR_TO_STROKE[ch]
            if (s == null) skipped++ else out.add(s)
        }
        return out to skipped
    }

    const val EV_LEFTSHIFT = 42

    // Linux input-event-codes.h
    private val KEYCODE_TO_EVDEV: Map<Int, Int> = buildMap {
        put(KeyEvent.KEYCODE_ESCAPE, 1)
        val digits = listOf(
            KeyEvent.KEYCODE_1, KeyEvent.KEYCODE_2, KeyEvent.KEYCODE_3, KeyEvent.KEYCODE_4, KeyEvent.KEYCODE_5,
            KeyEvent.KEYCODE_6, KeyEvent.KEYCODE_7, KeyEvent.KEYCODE_8, KeyEvent.KEYCODE_9, KeyEvent.KEYCODE_0,
        )
        digits.forEachIndexed { i, k -> put(k, 2 + i) }
        put(KeyEvent.KEYCODE_MINUS, 12)
        put(KeyEvent.KEYCODE_EQUALS, 13)
        put(KeyEvent.KEYCODE_DEL, 14) // Backspace
        put(KeyEvent.KEYCODE_TAB, 15)
        "QWERTYUIOP".forEachIndexed { i, c -> put(KeyEvent.KEYCODE_A + (c - 'A'), 16 + i) }
        put(KeyEvent.KEYCODE_LEFT_BRACKET, 26)
        put(KeyEvent.KEYCODE_RIGHT_BRACKET, 27)
        put(KeyEvent.KEYCODE_ENTER, 28)
        put(KeyEvent.KEYCODE_NUMPAD_ENTER, 96)
        put(KeyEvent.KEYCODE_CTRL_LEFT, 29)
        "ASDFGHJKL".forEachIndexed { i, c -> put(KeyEvent.KEYCODE_A + (c - 'A'), 30 + i) }
        put(KeyEvent.KEYCODE_SEMICOLON, 39)
        put(KeyEvent.KEYCODE_APOSTROPHE, 40)
        put(KeyEvent.KEYCODE_GRAVE, 41)
        put(KeyEvent.KEYCODE_SHIFT_LEFT, 42)
        put(KeyEvent.KEYCODE_BACKSLASH, 43)
        "ZXCVBNM".forEachIndexed { i, c -> put(KeyEvent.KEYCODE_A + (c - 'A'), 44 + i) }
        put(KeyEvent.KEYCODE_COMMA, 51)
        put(KeyEvent.KEYCODE_PERIOD, 52)
        put(KeyEvent.KEYCODE_SLASH, 53)
        put(KeyEvent.KEYCODE_SHIFT_RIGHT, 54)
        put(KeyEvent.KEYCODE_NUMPAD_MULTIPLY, 55)
        put(KeyEvent.KEYCODE_ALT_LEFT, 56)
        put(KeyEvent.KEYCODE_SPACE, 57)
        put(KeyEvent.KEYCODE_CAPS_LOCK, 58)
        for (i in 0 until 10) put(KeyEvent.KEYCODE_F1 + i, 59 + i)
        put(KeyEvent.KEYCODE_NUM_LOCK, 69)
        put(KeyEvent.KEYCODE_SCROLL_LOCK, 70)
        put(KeyEvent.KEYCODE_NUMPAD_7, 71)
        put(KeyEvent.KEYCODE_NUMPAD_8, 72)
        put(KeyEvent.KEYCODE_NUMPAD_9, 73)
        put(KeyEvent.KEYCODE_NUMPAD_SUBTRACT, 74)
        put(KeyEvent.KEYCODE_NUMPAD_4, 75)
        put(KeyEvent.KEYCODE_NUMPAD_5, 76)
        put(KeyEvent.KEYCODE_NUMPAD_6, 77)
        put(KeyEvent.KEYCODE_NUMPAD_ADD, 78)
        put(KeyEvent.KEYCODE_NUMPAD_1, 79)
        put(KeyEvent.KEYCODE_NUMPAD_2, 80)
        put(KeyEvent.KEYCODE_NUMPAD_3, 81)
        put(KeyEvent.KEYCODE_NUMPAD_0, 82)
        put(KeyEvent.KEYCODE_NUMPAD_DOT, 83)
        put(KeyEvent.KEYCODE_F11, 87)
        put(KeyEvent.KEYCODE_F12, 88)
        put(KeyEvent.KEYCODE_CTRL_RIGHT, 97)
        put(KeyEvent.KEYCODE_NUMPAD_DIVIDE, 98)
        put(KeyEvent.KEYCODE_SYSRQ, 99)
        put(KeyEvent.KEYCODE_ALT_RIGHT, 100)
        put(KeyEvent.KEYCODE_MOVE_HOME, 102)
        put(KeyEvent.KEYCODE_DPAD_UP, 103)
        put(KeyEvent.KEYCODE_PAGE_UP, 104)
        put(KeyEvent.KEYCODE_DPAD_LEFT, 105)
        put(KeyEvent.KEYCODE_DPAD_RIGHT, 106)
        put(KeyEvent.KEYCODE_MOVE_END, 107)
        put(KeyEvent.KEYCODE_DPAD_DOWN, 108)
        put(KeyEvent.KEYCODE_PAGE_DOWN, 109)
        put(KeyEvent.KEYCODE_INSERT, 110)
        put(KeyEvent.KEYCODE_FORWARD_DEL, 111)
        put(KeyEvent.KEYCODE_VOLUME_MUTE, 113)
        put(KeyEvent.KEYCODE_BREAK, 119)
        put(KeyEvent.KEYCODE_META_LEFT, 125)
        put(KeyEvent.KEYCODE_META_RIGHT, 126)
        put(KeyEvent.KEYCODE_MENU, 139)
    }

    private val CHAR_TO_STROKE: Map<Char, Stroke> = buildMap {
        for (c in 'a'..'z') put(c, Stroke(KEYCODE_TO_EVDEV.getValue(KeyEvent.KEYCODE_A + (c - 'a')), false))
        for (c in 'A'..'Z') put(c, Stroke(KEYCODE_TO_EVDEV.getValue(KeyEvent.KEYCODE_A + (c - 'A')), true))
        "1234567890".forEachIndexed { i, c -> put(c, Stroke(2 + i, false)) }
        "!@#$%^&*()".forEachIndexed { i, c -> put(c, Stroke(2 + i, true)) }
        val plain = mapOf(
            ' ' to 57, '-' to 12, '=' to 13, '[' to 26, ']' to 27, ';' to 39, '\'' to 40, '`' to 41,
            '\\' to 43, ',' to 51, '.' to 52, '/' to 53, '\n' to 28, '\t' to 15,
        )
        plain.forEach { (c, k) -> put(c, Stroke(k, false)) }
        val shifted = mapOf(
            '_' to 12, '+' to 13, '{' to 26, '}' to 27, ':' to 39, '"' to 40, '~' to 41,
            '|' to 43, '<' to 51, '>' to 52, '?' to 53,
        )
        shifted.forEach { (c, k) -> put(c, Stroke(k, true)) }
    }
}
