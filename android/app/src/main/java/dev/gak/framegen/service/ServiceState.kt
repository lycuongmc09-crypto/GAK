package dev.gak.framegen.service

import dev.gak.framegen.engine.Metrics
import java.util.concurrent.CopyOnWriteArrayList

/**
 * Process-wide snapshot shared between FgForegroundService (writer, mostly on
 * the render thread) and MainActivity (polling reader on the UI thread).
 */
object ServiceState {
    @Volatile
    var running: Boolean = false

    @Volatile
    var lastError: String? = null

    @Volatile
    var metrics: Metrics? = null

    @Volatile
    var ingestCount: Long = 0L

    @Volatile
    var bypassReason: String? = null

    @Volatile
    var thermalLevel: Int = 0

    @Volatile
    var outputWidth: Int = 0

    @Volatile
    var outputHeight: Int = 0

    @Volatile
    var captureWidth: Int = 0

    @Volatile
    var captureHeight: Int = 0

    @Volatile
    var overlayAttached: Boolean = false

    @Volatile
    var lastRenderStatus: Int = 0

    val listeners: CopyOnWriteArrayList<() -> Unit> = CopyOnWriteArrayList()

    /** Clear per-run fields. overlayAttached is owned by the accessibility service. */
    fun resetRun() {
        running = false
        lastError = null
        metrics = null
        ingestCount = 0L
        bypassReason = null
        thermalLevel = 0
        outputWidth = 0
        outputHeight = 0
        lastRenderStatus = 0
    }

    fun notifyChanged() {
        for (listener in listeners) {
            try {
                listener()
            } catch (_: Throwable) {
            }
        }
    }
}
