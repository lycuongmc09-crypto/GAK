package dev.gak.framegen.overlay

import android.accessibilityservice.AccessibilityService
import android.content.Intent
import android.os.Handler
import android.os.Looper
import android.view.accessibility.AccessibilityEvent
import dev.gak.framegen.service.ServiceState

/**
 * Accessibility service used purely to own a TYPE_ACCESSIBILITY_OVERLAY window.
 * It does not inspect window content or perform gestures.
 *
 * The overlay window is attached ONLY while [ServiceState.overlayRequested]
 * is true (set by FgForegroundService after capture consent + START). When the
 * user merely enables this service in Settings nothing is drawn: an idle
 * SurfaceView would otherwise paint opaque black over the whole screen.
 */
class FgAccessibilityService : AccessibilityService() {

    private var host: AccessibilityOverlayHost? = null
    private val mainHandler = Handler(Looper.getMainLooper())
    private var pollRunnable: Runnable? = null

    override fun onServiceConnected() {
        super.onServiceConnected()
        teardown(false)
        instance = this
        // Poll the request flag: cheap, and it works regardless of whether the
        // foreground service started before or after this service connected.
        pollRunnable = object : Runnable {
            override fun run() {
                if (instance !== this@FgAccessibilityService) return
                reconcileWindow()
                mainHandler.postDelayed(this, POLL_MS)
            }
        }
        mainHandler.post(pollRunnable!!)
    }

    private fun reconcileWindow() {
        val wantWindow = ServiceState.overlayRequested
        try {
            if (wantWindow && host == null) {
                val h = AccessibilityOverlayHost()
                OverlayBridge.hudListener = { text -> h.setHud(text) }
                h.attach(
                    this,
                    onSurface = { surface, w, hh -> OverlayBridge.updateSurface(surface, w, hh) },
                    onSize = { _, _ -> },
                )
                host = h
                ServiceState.overlayAttached = h.attached
                if (!h.attached) {
                    host = null
                    OverlayBridge.hudListener = null
                }
            } else if (!wantWindow && host != null) {
                val h = host
                host = null
                OverlayBridge.hudListener = null
                ServiceState.overlayAttached = false
                h?.detach()
            }
        } catch (t: Throwable) {
            host = null
            OverlayBridge.hudListener = null
            ServiceState.overlayAttached = false
            ServiceState.lastError = "Overlay attach failed: ${t.message}"
        }
    }

    override fun onAccessibilityEvent(event: AccessibilityEvent?) {
        // No-op: the service only exists to draw the overlay window.
    }

    override fun onInterrupt() {
        // No-op.
    }

    override fun onUnbind(intent: Intent?): Boolean {
        teardown(true)
        return super.onUnbind(intent)
    }

    override fun onDestroy() {
        teardown(true)
        super.onDestroy()
    }

    private fun teardown(clearInstance: Boolean) {
        pollRunnable?.let { mainHandler.removeCallbacks(it) }
        pollRunnable = null
        val h = host
        host = null
        OverlayBridge.hudListener = null
        ServiceState.overlayAttached = false
        if (h != null) {
            try {
                h.detach()
            } catch (_: Throwable) {
            }
        }
        // Also notify (null surface) in case the view was never attached or the
        // system already tore the surface down silently.
        OverlayBridge.updateSurface(null, 0, 0)
        if (clearInstance) {
            if (instance === this) instance = null
        }
    }

    companion object {
        private const val POLL_MS = 300L

        @Volatile
        var instance: FgAccessibilityService? = null

        fun isConnected(): Boolean = instance != null
    }
}
