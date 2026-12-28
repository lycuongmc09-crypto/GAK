package dev.gak.framegen.engine

/**
 * Decides whether a vsync tick should present an interpolated frame.
 *
 * Input cadence is tracked as an EMA of capture intervals fed from onCapture().
 * decide() refuses interpolation (and reports why in bypassReason) when:
 *  - the user disabled it (PASSTHROUGH mode),
 *  - the source already runs at >= 90% of the output target (gameAlreadyFast),
 *  - the source runs below 12 fps (tooLow),
 * and never allows two interpolated ticks back to back.
 */
class Pacer {
    @Volatile
    var targetHz: Int = 60

    /** Master toggle: false in PASSTHROUGH mode. */
    @Volatile
    var allowInterp: Boolean = true

    @Volatile
    var bypassReason: String? = null
        private set

    private var emaNs: Double = 0.0
    private var lastCaptureNs: Long = 0L
    private var lastVsyncNs: Long = 0L
    private var lastTickWasInterp: Boolean = false

    val targetIntervalNs: Long
        get() = 1_000_000_000L / targetHz.coerceIn(30, 240)

    val emaIntervalMs: Float
        get() = (emaNs / 1_000_000.0).toFloat()

    val emaFps: Float
        get() = if (emaNs > 0.0) (1_000_000_000.0 / emaNs).toFloat() else 0f

    /** Feed a capture timestamp (CLOCK_MONOTONIC ns). */
    @Synchronized
    fun onCapture(timestampNs: Long, discontinuity: Boolean = false) {
        if (discontinuity) reset()
        if (timestampNs <= 0L) return
        val prev = lastCaptureNs
        lastCaptureNs = timestampNs
        if (prev == 0L) return

        val dt = timestampNs - prev
        if (dt <= 0L) return
        if (dt < MIN_DT_NS) return // duplicate / bogus timestamp: reject outlier

        if (dt > MAX_GAP_NS) {
            // Very long pause: restart the average from this (slow) interval so that
            // a stalled producer still trips the tooLow bypass instead of keeping
            // a stale fast EMA forever.
            emaNs = dt.toDouble()
            lastTickWasInterp = false
            return
        }
        emaNs = if (emaNs == 0.0) dt.toDouble() else emaNs * (1.0 - ALPHA) + dt * ALPHA
    }

    /**
     * Returns true if this vsync tick should render an interpolated frame.
     * @param isInterp caller's proposal (e.g. no fresh real frame arrived this tick)
     * @param vsyncNs frame timestamp from Choreographer (CLOCK_MONOTONIC ns)
     */
    @Synchronized
    fun decide(isInterp: Boolean, vsyncNs: Long = 0L): Boolean {
        if (vsyncNs > 0L) {
            if (lastVsyncNs > 0L && vsyncNs - lastVsyncNs > VSYNC_GAP_RESET_NS) {
                lastTickWasInterp = false
            }
            if (vsyncNs > lastVsyncNs) lastVsyncNs = vsyncNs
        }

        val fps = emaFps
        bypassReason = when {
            !allowInterp -> REASON_DISABLED
            fps <= 0f -> null
            fps >= targetHz * GAME_FAST_RATIO -> REASON_GAME_FAST
            fps < MIN_SOURCE_FPS -> REASON_TOO_LOW
            else -> null
        }

        if (!isInterp || bypassReason != null) {
            lastTickWasInterp = false
            return false
        }
        if (lastTickWasInterp) {
            // Never emit two consecutive interpolated ticks.
            lastTickWasInterp = false
            return false
        }
        lastTickWasInterp = true
        return true
    }

    /** Clear cadence and toggles, e.g. on discontinuity / resize / resume. */
    @Synchronized
    fun reset() {
        emaNs = 0.0
        lastCaptureNs = 0L
        lastVsyncNs = 0L
        lastTickWasInterp = false
        bypassReason = null
    }

    companion object {
        const val REASON_DISABLED = "disabled"
        const val REASON_GAME_FAST = "game_already_fast"
        const val REASON_TOO_LOW = "too_low_fps"

        private const val ALPHA = 0.15
        private const val MIN_SOURCE_FPS = 12f
        private const val GAME_FAST_RATIO = 0.9f
        private const val MIN_DT_NS = 1_000_000L
        private const val MAX_GAP_NS = 500_000_000L
        private const val VSYNC_GAP_RESET_NS = 250_000_000L
    }
}
