package com.openminis.app.display

import android.content.Context
import kotlin.math.roundToInt

/** Which stock compositor runs nested inside the host, from the rootfs. */
enum class GuestCompositor(val id: String, val packages: List<String>) {
    LABWC("labwc", listOf("labwc")),
    SWAY("sway", listOf("sway", "swaybg")),
    WESTON("weston", listOf("weston"));

    companion object {
        fun fromId(id: String?): GuestCompositor = entries.firstOrNull { it.id == id } ?: LABWC
    }
}

enum class TouchMode { DIRECT, TRACKPAD }

/**
 * Settings of the Linux display. Defaults follow the plan's recommendations:
 * labwc, shared-memory frames with the zero-copy path switched on when the
 * phone supports it (API 29+), linear buffers first.
 */
data class DisplaySettings(
    val compositor: GuestCompositor = GuestCompositor.LABWC,
    val touchMode: TouchMode = TouchMode.DIRECT,
    /** Offer host-allocated buffers (minis_android_buffer_pool_v1) for zero copy. */
    val zeroCopy: Boolean = true,
    /** Advertise zwp_linux_dmabuf_v1 at all. */
    val dmabuf: Boolean = true,
    /** Map and copy dma-bufs that are not host buffers (the fallback path). */
    val dmabufCopyFallback: Boolean = true,
    /** Copy with an R/B swap into an RGBA window instead of using a BGRA window. */
    val cpuSwizzle: Boolean = false,
    /** Ask gralloc for linear host buffers (CPU usage bit); off allows UBWC. */
    val linearOnly: Boolean = true,
    /** 100 = native resolution, 75 / 50 = render smaller and let Android scale up. */
    val renderScalePercent: Int = 100,
    /** Guest output scale in 1/120 units; 0 = derive from the screen density. */
    val guestScale120: Int = 0,
    /** Show a second output on an external display (USB-C / wireless) when one is connected. */
    val externalDisplay: Boolean = true,
    val keepScreenOn: Boolean = true,
    /** Point Mesa at Turnip (KGSL) and Zink in the guest session. */
    val gpuAcceleration: Boolean = true,
    /** Let guest Vulkan apps present through host buffers (VK_LAYER_MINIS_wsi). */
    val clientZeroCopy: Boolean = false,
    /** Run the guest compositor through the zero-copy shim (pool allocator + GLES on Turnip/Zink). */
    val compositorZeroCopy: Boolean = true,
    val debugLog: Boolean = false,
) {
    fun nativeFlags(): Int {
        var f = 0
        if (dmabuf) f = f or WaylandHost.FLAG_DMABUF
        if (zeroCopy && dmabuf) f = f or WaylandHost.FLAG_ZERO_COPY
        if (dmabufCopyFallback) f = f or WaylandHost.FLAG_DMABUF_COPY_FALLBACK
        if (cpuSwizzle) f = f or WaylandHost.FLAG_CPU_SWIZZLE
        if (linearOnly) f = f or WaylandHost.FLAG_LINEAR_ONLY
        return f
    }

    fun renderDivisor120(): Int = renderDivisor120(renderScalePercent)

    fun effectiveGuestScale120(densityDpi: Int): Int =
        if (guestScale120 > 0) guestScale120.coerceIn(120, 480) else autoGuestScale120(densityDpi, renderScalePercent)

    companion object {
        fun renderDivisor120(percent: Int): Int {
            val p = percent.coerceIn(25, 100)
            return (120 * 100 + p / 2) / p
        }

        /**
         * A desktop on a phone wants larger UI than 1x but smaller than
         * Android's own density: 3/4 of the density, in quarter steps.
         * A 480 dpi phone (3.0x) gets 2.25x, a 420 dpi phone 2.0x. Then
         * divided by the render scale, since a half-size output needs half
         * the scale for the same physical size.
         */
        fun autoGuestScale120(densityDpi: Int, renderScalePercent: Int = 100): Int {
            val density = densityDpi / 160f
            val quarter = ((density * 0.75f * renderScalePercent / 100f) * 4f).roundToInt().coerceAtLeast(4)
            return (quarter * 30).coerceIn(120, 360)
        }
    }
}

object DisplaySettingsStore {
    private const val PREFS = "minis_display"

    fun load(context: Context): DisplaySettings {
        val p = context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
        val d = DisplaySettings()
        return DisplaySettings(
            compositor = GuestCompositor.fromId(p.getString("compositor", d.compositor.id)),
            touchMode = if (p.getString("touch_mode", "direct") == "trackpad") TouchMode.TRACKPAD else TouchMode.DIRECT,
            zeroCopy = p.getBoolean("zero_copy", d.zeroCopy),
            dmabuf = p.getBoolean("dmabuf", d.dmabuf),
            dmabufCopyFallback = p.getBoolean("dmabuf_copy_fallback", d.dmabufCopyFallback),
            cpuSwizzle = p.getBoolean("cpu_swizzle", d.cpuSwizzle),
            linearOnly = p.getBoolean("linear_only", d.linearOnly),
            renderScalePercent = p.getInt("render_scale", d.renderScalePercent),
            guestScale120 = p.getInt("guest_scale_120", d.guestScale120),
            externalDisplay = p.getBoolean("external_display", d.externalDisplay),
            keepScreenOn = p.getBoolean("keep_screen_on", d.keepScreenOn),
            gpuAcceleration = p.getBoolean("gpu", d.gpuAcceleration),
            clientZeroCopy = p.getBoolean("client_zero_copy", d.clientZeroCopy),
            compositorZeroCopy = p.getBoolean("compositor_zero_copy", d.compositorZeroCopy),
            debugLog = p.getBoolean("debug_log", d.debugLog),
        )
    }

    fun save(context: Context, s: DisplaySettings) {
        context.applicationContext.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
            .putString("compositor", s.compositor.id)
            .putString("touch_mode", if (s.touchMode == TouchMode.TRACKPAD) "trackpad" else "direct")
            .putBoolean("zero_copy", s.zeroCopy)
            .putBoolean("dmabuf", s.dmabuf)
            .putBoolean("dmabuf_copy_fallback", s.dmabufCopyFallback)
            .putBoolean("cpu_swizzle", s.cpuSwizzle)
            .putBoolean("linear_only", s.linearOnly)
            .putInt("render_scale", s.renderScalePercent)
            .putInt("guest_scale_120", s.guestScale120)
            .putBoolean("external_display", s.externalDisplay)
            .putBoolean("keep_screen_on", s.keepScreenOn)
            .putBoolean("gpu", s.gpuAcceleration)
            .putBoolean("client_zero_copy", s.clientZeroCopy)
            .putBoolean("compositor_zero_copy", s.compositorZeroCopy)
            .putBoolean("debug_log", s.debugLog)
            .apply()
    }
}

/**
 * The file the guest's `minis-display run` reads (`/run/minis/display/session.env`):
 * plain KEY=VALUE lines, values without quotes or spaces.
 */
object DisplaySessionEnv {
    fun render(s: DisplaySettings, guestScale120: Int, outputs: Int): String = buildString {
        appendLine("# Written by the OpenMinis app; read by minis-display run.")
        appendLine("MINIS_DISPLAY_COMPOSITOR=${s.compositor.id}")
        appendLine("MINIS_DISPLAY_SCALE=${formatScale(guestScale120)}")
        appendLine("MINIS_DISPLAY_OUTPUTS=${outputs.coerceIn(1, 2)}")
        appendLine("MINIS_DISPLAY_GPU=${if (s.gpuAcceleration) 1 else 0}")
        appendLine("MINIS_DISPLAY_ZERO_COPY=${if (s.zeroCopy && s.dmabuf && s.compositorZeroCopy) 1 else 0}")
        appendLine("MINIS_DISPLAY_CLIENT_ZERO_COPY=${if (s.zeroCopy && s.dmabuf && s.clientZeroCopy) 1 else 0}")
        appendLine("MINIS_DISPLAY_DEBUG=${if (s.debugLog) 1 else 0}")
    }

    /** 270 -> "2.25", 240 -> "2" */
    fun formatScale(scale120: Int): String {
        val whole = scale120 / 120
        val frac = scale120 % 120
        if (frac == 0) return whole.toString()
        val hundredths = (frac * 100 + 60) / 120
        return "$whole." + hundredths.toString().padStart(2, '0').trimEnd('0')
    }
}
