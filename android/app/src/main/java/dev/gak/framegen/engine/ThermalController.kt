package dev.gak.framegen.engine

import android.content.Context
import android.os.PowerManager

/**
 * ADPF-backed thermal level (0..4, mirrors FgThermalLevel).
 *
 * getThermalHeadroom() is polled at most once every 10 seconds (calling it more
 * often tends to return NaN). If headroom is unavailable the platform thermal
 * status is used as a fallback. CRITICAL is latched until two consecutive
 * non-critical readings arrive.
 */
class ThermalController(context: Context) {
    private val powerManager: PowerManager? = context.getSystemService(PowerManager::class.java)

    var level: Int = LEVEL_NONE
        private set

    var lastHeadroom: Float = Float.NaN
        private set

    var lastStatus: Int = PowerManager.THERMAL_STATUS_NONE
        private set

    private var lastPollNs: Long = 0L
    private var nonCriticalStreak: Int = 0

    @Synchronized
    fun poll(nowNs: Long = System.nanoTime()): Int {
        if (lastPollNs != 0L && nowNs >= lastPollNs && nowNs - lastPollNs < MIN_POLL_NS) {
            return level
        }
        lastPollNs = nowNs

        val pm = powerManager ?: return level
        val status = try {
            pm.currentThermalStatus
        } catch (t: Throwable) {
            PowerManager.THERMAL_STATUS_NONE
        }
        val headroom = try {
            pm.getThermalHeadroom(10)
        } catch (t: Throwable) {
            Float.NaN
        }
        lastStatus = status
        lastHeadroom = headroom

        val raw = mapRaw(status, headroom)
        if (level == LEVEL_CRITICAL && raw < LEVEL_CRITICAL) {
            // Hysteresis: stay critical until two consecutive cooler readings.
            nonCriticalStreak++
            if (nonCriticalStreak >= CRITICAL_RELEASE_READINGS) {
                nonCriticalStreak = 0
                level = raw
            }
        } else {
            nonCriticalStreak = 0
            level = raw
        }
        return level
    }

    private fun mapRaw(status: Int, headroom: Float): Int {
        if (!headroom.isNaN()) {
            return when {
                status == PowerManager.THERMAL_STATUS_NONE -> LEVEL_NONE
                headroom >= 0.85f -> LEVEL_NONE
                headroom >= 0.70f -> LEVEL_LIGHT
                headroom >= 0.50f -> LEVEL_MODERATE
                headroom >= 0.30f -> LEVEL_SEVERE
                else -> LEVEL_CRITICAL
            }
        }
        return when (status) {
            PowerManager.THERMAL_STATUS_NONE -> LEVEL_NONE
            PowerManager.THERMAL_STATUS_LIGHT -> LEVEL_LIGHT
            PowerManager.THERMAL_STATUS_MODERATE -> LEVEL_MODERATE
            PowerManager.THERMAL_STATUS_SEVERE -> LEVEL_SEVERE
            PowerManager.THERMAL_STATUS_CRITICAL -> LEVEL_CRITICAL
            PowerManager.THERMAL_STATUS_EMERGENCY -> LEVEL_CRITICAL
            PowerManager.THERMAL_STATUS_SHUTDOWN -> LEVEL_CRITICAL
            else -> LEVEL_NONE
        }
    }

    companion object {
        const val LEVEL_NONE = 0
        const val LEVEL_LIGHT = 1
        const val LEVEL_MODERATE = 2
        const val LEVEL_SEVERE = 3
        const val LEVEL_CRITICAL = 4

        private const val MIN_POLL_NS = 10_000_000_000L
        private const val CRITICAL_RELEASE_READINGS = 2

        fun name(level: Int): String = when (level) {
            LEVEL_NONE -> "NONE"
            LEVEL_LIGHT -> "LIGHT"
            LEVEL_MODERATE -> "MODERATE"
            LEVEL_SEVERE -> "SEVERE"
            LEVEL_CRITICAL -> "CRITICAL"
            else -> "LEVEL_$level"
        }
    }
}
