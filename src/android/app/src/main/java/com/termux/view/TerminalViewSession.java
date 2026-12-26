/*
 * Part of the Termux terminal-view copy (Apache License 2.0, see THIRD_PARTY_LICENSES.md).
 * Added for OpenMinis; writeCodePoint() is copied from Termux's TerminalSession v0.118.3.
 */
package com.termux.view;

import com.termux.terminal.TerminalEmulator;
import com.termux.terminal.TerminalOutput;

/**
 * What {@link TerminalView} needs from a terminal session: the emulator it draws, somewhere to
 * send key bytes, and a resize hook.
 * <p>
 * Termux's own {@code TerminalSession} is final and starts its own subprocess the first time it
 * is sized, so the app, which runs its shell on its own PTY (PRoot, seccomp retry, per-chat
 * mounts), implements this instead and feeds the PTY's output into {@link #getEmulator()}.
 * The emulator's replies (cursor reports, device attributes) arrive through
 * {@link #write(byte[], int, int)}, the same path as typed keys.
 */
public abstract class TerminalViewSession extends TerminalOutput {

    private final byte[] mUtf8InputBuffer = new byte[5];

    /** The emulator to draw, or null before the first {@link #updateSize}. */
    public abstract TerminalEmulator getEmulator();

    /**
     * The view's size in cells changed (or was first known). Creates the emulator on the first
     * call, resizes it afterwards, and tells the PTY.
     */
    public abstract void updateSize(int columns, int rows, int cellWidthPixels, int cellHeightPixels);

    /** Write the Unicode code point to the terminal encoded in UTF-8, after an ESC when {@code prependEscape}. */
    public void writeCodePoint(boolean prependEscape, int codePoint) {
        if (codePoint > 1114111 || (codePoint >= 0xD800 && codePoint <= 0xDFFF)) {
            // 1114111 (= 2**16 + 1024**2 - 1) is the highest code point, [0xD800,0xDFFF] is the surrogate range.
            throw new IllegalArgumentException("Invalid code point: " + codePoint);
        }

        int bufferPosition = 0;
        if (prependEscape) mUtf8InputBuffer[bufferPosition++] = 27;

        if (codePoint <= /* 7 bits */0b1111111) {
            mUtf8InputBuffer[bufferPosition++] = (byte) codePoint;
        } else if (codePoint <= /* 11 bits */0b11111111111) {
            mUtf8InputBuffer[bufferPosition++] = (byte) (0b11000000 | (codePoint >> 6));
            mUtf8InputBuffer[bufferPosition++] = (byte) (0b10000000 | (codePoint & 0b111111));
        } else if (codePoint <= /* 16 bits */0b1111111111111111) {
            mUtf8InputBuffer[bufferPosition++] = (byte) (0b11100000 | (codePoint >> 12));
            mUtf8InputBuffer[bufferPosition++] = (byte) (0b10000000 | ((codePoint >> 6) & 0b111111));
            mUtf8InputBuffer[bufferPosition++] = (byte) (0b10000000 | (codePoint & 0b111111));
        } else {
            mUtf8InputBuffer[bufferPosition++] = (byte) (0b11110000 | (codePoint >> 18));
            mUtf8InputBuffer[bufferPosition++] = (byte) (0b10000000 | ((codePoint >> 12) & 0b111111));
            mUtf8InputBuffer[bufferPosition++] = (byte) (0b10000000 | ((codePoint >> 6) & 0b111111));
            mUtf8InputBuffer[bufferPosition++] = (byte) (0b10000000 | (codePoint & 0b111111));
        }
        write(mUtf8InputBuffer, 0, bufferPosition);
    }
}
