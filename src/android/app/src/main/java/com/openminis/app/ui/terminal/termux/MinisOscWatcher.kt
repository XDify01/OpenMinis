package com.openminis.app.ui.terminal.termux

import java.io.ByteArrayOutputStream
import java.nio.ByteBuffer
import java.nio.charset.CodingErrorAction

/**
 * Watches a terminal byte stream for the app's own OSC 1337 sequences, which
 * Termux's emulator does not know and ignores:
 * `ESC ] 1337 ; MinisOpenURL=<url> BEL` (printed by `minis-open`) and
 * `MinisOpenFloat=<url>` (`minis-open --float`).
 *
 * It only looks: the bytes still go to the emulator unchanged, so it never
 * alters what is drawn. One instance per stream, since a sequence can be split
 * across PTY reads. Payloads are decoded as UTF-8 with U+FFFD for broken
 * bytes, and a payload past [MAX_PAYLOAD] bytes is dropped.
 */
internal class MinisOscWatcher(private val onOpen: (url: String, float: Boolean) -> Unit) {

    private enum class State { GROUND, ESC, OSC, OSC_ESC }

    private var state = State.GROUND
    private val payload = ByteArrayOutputStream()
    private var overflow = false

    fun scan(bytes: ByteArray, length: Int = bytes.size) {
        for (i in 0 until length) step(bytes[i].toInt() and 0xFF)
    }

    private fun step(b: Int) {
        when (state) {
            State.GROUND -> if (b == ESC) state = State.ESC
            State.ESC -> state = when (b) {
                ']'.code -> { payload.reset(); overflow = false; State.OSC }
                ESC -> State.ESC
                else -> State.GROUND
            }
            State.OSC -> when (b) {
                BEL -> finish()
                ESC -> state = State.OSC_ESC
                CAN, SUB -> state = State.GROUND
                else -> append(b)
            }
            State.OSC_ESC -> if (b == '\\'.code) {
                finish()
            } else {
                // Not ST: the OSC was cut short, and this ESC may start a new sequence.
                state = State.ESC
                step(b)
            }
        }
    }

    private fun append(b: Int) {
        if (overflow) return
        if (payload.size() >= MAX_PAYLOAD) {
            overflow = true
            return
        }
        payload.write(b)
    }

    private fun finish() {
        state = State.GROUND
        if (overflow) return
        val raw = payload.toByteArray()
        payload.reset()
        val text = decodeUtf8(raw)
        val semi = text.indexOf(';')
        if (semi <= 0 || text.substring(0, semi) != "1337") return
        handleITerm(text.substring(semi + 1))
    }

    private fun handleITerm(body: String) {
        val eq = body.indexOf('=')
        if (eq <= 0) return
        val key = body.substring(0, eq)
        // [FEAT-261111-08] `minis-open --float` prints MinisOpenFloat.
        if (key != "MinisOpenURL" && key != "MinisOpenFloat") return
        val url = body.substring(eq + 1)
        if (url.isEmpty()) return
        onOpen(url, key == "MinisOpenFloat")
    }

    companion object {
        private const val ESC = 0x1B
        private const val BEL = 0x07
        private const val CAN = 0x18
        private const val SUB = 0x1A
        const val MAX_PAYLOAD = 64 * 1024

        /** UTF-8 with U+FFFD for malformed input, never throwing. */
        internal fun decodeUtf8(raw: ByteArray): String =
            Charsets.UTF_8.newDecoder()
                .onMalformedInput(CodingErrorAction.REPLACE)
                .onUnmappableCharacter(CodingErrorAction.REPLACE)
                .decode(ByteBuffer.wrap(raw))
                .toString()
    }
}
