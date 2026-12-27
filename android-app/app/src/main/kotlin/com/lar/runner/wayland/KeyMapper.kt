package com.lar.runner.wayland

import android.view.KeyEvent

/**
 * Maps Android KeyEvents and soft-keyboard Unicode characters to Linux evdev
 * keycodes (without +8 XKB offset) and XKB modifier masks.
 */
object KeyMapper {
    const val MOD_SHIFT = 1 shl 0
    const val MOD_CTRL = 1 shl 2
    const val MOD_ALT = 1 shl 3

    data class KeyStroke(val evdevCode: Int, val mods: Int)

    fun androidMetaToXkbMods(metaState: Int): Int {
        var mods = 0
        if ((metaState and KeyEvent.META_SHIFT_ON) != 0) mods = mods or MOD_SHIFT
        if ((metaState and KeyEvent.META_CTRL_ON) != 0) mods = mods or MOD_CTRL
        if ((metaState and KeyEvent.META_ALT_ON) != 0) mods = mods or MOD_ALT
        return mods
    }

    fun androidKeyCodeToEvdev(keyCode: Int): Int? = when (keyCode) {
        KeyEvent.KEYCODE_ESCAPE -> 1
        KeyEvent.KEYCODE_1 -> 2
        KeyEvent.KEYCODE_2 -> 3
        KeyEvent.KEYCODE_3 -> 4
        KeyEvent.KEYCODE_4 -> 5
        KeyEvent.KEYCODE_5 -> 6
        KeyEvent.KEYCODE_6 -> 7
        KeyEvent.KEYCODE_7 -> 8
        KeyEvent.KEYCODE_8 -> 9
        KeyEvent.KEYCODE_9 -> 10
        KeyEvent.KEYCODE_0 -> 11
        KeyEvent.KEYCODE_MINUS -> 12
        KeyEvent.KEYCODE_EQUALS -> 13
        KeyEvent.KEYCODE_DEL -> 14 // BackSpace
        KeyEvent.KEYCODE_TAB -> 15
        KeyEvent.KEYCODE_Q -> 16
        KeyEvent.KEYCODE_W -> 17
        KeyEvent.KEYCODE_E -> 18
        KeyEvent.KEYCODE_R -> 19
        KeyEvent.KEYCODE_T -> 20
        KeyEvent.KEYCODE_Y -> 21
        KeyEvent.KEYCODE_U -> 22
        KeyEvent.KEYCODE_I -> 23
        KeyEvent.KEYCODE_O -> 24
        KeyEvent.KEYCODE_P -> 25
        KeyEvent.KEYCODE_LEFT_BRACKET -> 26
        KeyEvent.KEYCODE_RIGHT_BRACKET -> 27
        KeyEvent.KEYCODE_ENTER, KeyEvent.KEYCODE_NUMPAD_ENTER -> 28
        KeyEvent.KEYCODE_CTRL_LEFT -> 29
        KeyEvent.KEYCODE_A -> 30
        KeyEvent.KEYCODE_S -> 31
        KeyEvent.KEYCODE_D -> 32
        KeyEvent.KEYCODE_F -> 33
        KeyEvent.KEYCODE_G -> 34
        KeyEvent.KEYCODE_H -> 35
        KeyEvent.KEYCODE_J -> 36
        KeyEvent.KEYCODE_K -> 37
        KeyEvent.KEYCODE_L -> 38
        KeyEvent.KEYCODE_SEMICOLON -> 39
        KeyEvent.KEYCODE_APOSTROPHE -> 40
        KeyEvent.KEYCODE_GRAVE -> 41
        KeyEvent.KEYCODE_SHIFT_LEFT -> 42
        KeyEvent.KEYCODE_BACKSLASH -> 43
        KeyEvent.KEYCODE_Z -> 44
        KeyEvent.KEYCODE_X -> 45
        KeyEvent.KEYCODE_C -> 46
        KeyEvent.KEYCODE_V -> 47
        KeyEvent.KEYCODE_B -> 48
        KeyEvent.KEYCODE_N -> 49
        KeyEvent.KEYCODE_M -> 50
        KeyEvent.KEYCODE_COMMA -> 51
        KeyEvent.KEYCODE_PERIOD -> 52
        KeyEvent.KEYCODE_SLASH -> 53
        KeyEvent.KEYCODE_SHIFT_RIGHT -> 54
        KeyEvent.KEYCODE_ALT_LEFT -> 56
        KeyEvent.KEYCODE_SPACE -> 57
        KeyEvent.KEYCODE_CAPS_LOCK -> 58
        KeyEvent.KEYCODE_F1 -> 59
        KeyEvent.KEYCODE_F2 -> 60
        KeyEvent.KEYCODE_F3 -> 61
        KeyEvent.KEYCODE_F4 -> 62
        KeyEvent.KEYCODE_F5 -> 63
        KeyEvent.KEYCODE_F6 -> 64
        KeyEvent.KEYCODE_F7 -> 65
        KeyEvent.KEYCODE_F8 -> 66
        KeyEvent.KEYCODE_F9 -> 67
        KeyEvent.KEYCODE_F10 -> 68
        KeyEvent.KEYCODE_F11 -> 87
        KeyEvent.KEYCODE_F12 -> 88
        KeyEvent.KEYCODE_CTRL_RIGHT -> 97
        KeyEvent.KEYCODE_ALT_RIGHT -> 100
        KeyEvent.KEYCODE_MOVE_HOME -> 102
        KeyEvent.KEYCODE_DPAD_UP -> 103
        KeyEvent.KEYCODE_PAGE_UP -> 104
        KeyEvent.KEYCODE_DPAD_LEFT -> 105
        KeyEvent.KEYCODE_DPAD_RIGHT -> 106
        KeyEvent.KEYCODE_MOVE_END -> 107
        KeyEvent.KEYCODE_DPAD_DOWN -> 108
        KeyEvent.KEYCODE_PAGE_DOWN -> 109
        KeyEvent.KEYCODE_INSERT -> 110
        KeyEvent.KEYCODE_FORWARD_DEL -> 111
        else -> null
    }

    fun charToKeyStroke(ch: Char): KeyStroke? = when (ch) {
        '\n', '\r' -> KeyStroke(28, 0)
        '\t' -> KeyStroke(15, 0)
        ' ' -> KeyStroke(57, 0)
        '1' -> KeyStroke(2, 0); '!' -> KeyStroke(2, MOD_SHIFT)
        '2' -> KeyStroke(3, 0); '@' -> KeyStroke(3, MOD_SHIFT)
        '3' -> KeyStroke(4, 0); '#' -> KeyStroke(4, MOD_SHIFT)
        '4' -> KeyStroke(5, 0); '$' -> KeyStroke(5, MOD_SHIFT)
        '5' -> KeyStroke(6, 0); '%' -> KeyStroke(6, MOD_SHIFT)
        '6' -> KeyStroke(7, 0); '^' -> KeyStroke(7, MOD_SHIFT)
        '7' -> KeyStroke(8, 0); '&' -> KeyStroke(8, MOD_SHIFT)
        '8' -> KeyStroke(9, 0); '*' -> KeyStroke(9, MOD_SHIFT)
        '9' -> KeyStroke(10, 0); '(' -> KeyStroke(10, MOD_SHIFT)
        '0' -> KeyStroke(11, 0); ')' -> KeyStroke(11, MOD_SHIFT)
        '-' -> KeyStroke(12, 0); '_' -> KeyStroke(12, MOD_SHIFT)
        '=' -> KeyStroke(13, 0); '+' -> KeyStroke(13, MOD_SHIFT)
        'q' -> KeyStroke(16, 0); 'Q' -> KeyStroke(16, MOD_SHIFT)
        'w' -> KeyStroke(17, 0); 'W' -> KeyStroke(17, MOD_SHIFT)
        'e' -> KeyStroke(18, 0); 'E' -> KeyStroke(18, MOD_SHIFT)
        'r' -> KeyStroke(19, 0); 'R' -> KeyStroke(19, MOD_SHIFT)
        't' -> KeyStroke(20, 0); 'T' -> KeyStroke(20, MOD_SHIFT)
        'y' -> KeyStroke(21, 0); 'Y' -> KeyStroke(21, MOD_SHIFT)
        'u' -> KeyStroke(22, 0); 'U' -> KeyStroke(22, MOD_SHIFT)
        'i' -> KeyStroke(23, 0); 'I' -> KeyStroke(23, MOD_SHIFT)
        'o' -> KeyStroke(24, 0); 'O' -> KeyStroke(24, MOD_SHIFT)
        'p' -> KeyStroke(25, 0); 'P' -> KeyStroke(25, MOD_SHIFT)
        '[' -> KeyStroke(26, 0); '{' -> KeyStroke(26, MOD_SHIFT)
        ']' -> KeyStroke(27, 0); '}' -> KeyStroke(27, MOD_SHIFT)
        'a' -> KeyStroke(30, 0); 'A' -> KeyStroke(30, MOD_SHIFT)
        's' -> KeyStroke(31, 0); 'S' -> KeyStroke(31, MOD_SHIFT)
        'd' -> KeyStroke(32, 0); 'D' -> KeyStroke(32, MOD_SHIFT)
        'f' -> KeyStroke(33, 0); 'F' -> KeyStroke(33, MOD_SHIFT)
        'g' -> KeyStroke(34, 0); 'G' -> KeyStroke(34, MOD_SHIFT)
        'h' -> KeyStroke(35, 0); 'H' -> KeyStroke(35, MOD_SHIFT)
        'j' -> KeyStroke(36, 0); 'J' -> KeyStroke(36, MOD_SHIFT)
        'k' -> KeyStroke(37, 0); 'K' -> KeyStroke(37, MOD_SHIFT)
        'l' -> KeyStroke(38, 0); 'L' -> KeyStroke(38, MOD_SHIFT)
        ';' -> KeyStroke(39, 0); ':' -> KeyStroke(39, MOD_SHIFT)
        '\'' -> KeyStroke(40, 0); '"' -> KeyStroke(40, MOD_SHIFT)
        '`' -> KeyStroke(41, 0); '~' -> KeyStroke(41, MOD_SHIFT)
        '\\' -> KeyStroke(43, 0); '|' -> KeyStroke(43, MOD_SHIFT)
        'z' -> KeyStroke(44, 0); 'Z' -> KeyStroke(44, MOD_SHIFT)
        'x' -> KeyStroke(45, 0); 'X' -> KeyStroke(45, MOD_SHIFT)
        'c' -> KeyStroke(46, 0); 'C' -> KeyStroke(46, MOD_SHIFT)
        'v' -> KeyStroke(47, 0); 'V' -> KeyStroke(47, MOD_SHIFT)
        'b' -> KeyStroke(48, 0); 'B' -> KeyStroke(48, MOD_SHIFT)
        'n' -> KeyStroke(49, 0); 'N' -> KeyStroke(49, MOD_SHIFT)
        'm' -> KeyStroke(50, 0); 'M' -> KeyStroke(50, MOD_SHIFT)
        ',' -> KeyStroke(51, 0); '<' -> KeyStroke(51, MOD_SHIFT)
        '.' -> KeyStroke(52, 0); '>' -> KeyStroke(52, MOD_SHIFT)
        '/' -> KeyStroke(53, 0); '?' -> KeyStroke(53, MOD_SHIFT)
        else -> null
    }
}
