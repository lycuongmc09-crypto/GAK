package dev.gak.framegen.overlay

import android.accessibilityservice.AccessibilityService
import android.content.Intent
import android.view.accessibility.AccessibilityEvent
import dev.gak.framegen.service.ServiceState

/**
 * Accessibility service used purely to own a TYPE_ACCESSIBILITY_OVERLAY window.
 * It does not inspect window content or perform gestures.
 */
class FgAccessibilityService : AccessibilityService() {

    private var host: AccessibilityOverlayHost? = null

    override fun onServiceConnected() {
        super.onServiceConnected()
        teardown(false)
        instance = this

        val h = AccessibilityOverlayHost()
        host = h
        OverlayBridge.hudListener = { text -> h.setHud(text) }
        try {
            h.attach(
                this,
                onSurface = { surface, w, hh -> OverlayBridge.updateSurface(surface, w, hh) },
                onSize = { _, _ -> },
            )
            ServiceState.overlayAttached = h.attached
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
        @Volatile
        var instance: FgAccessibilityService? = null

        fun isConnected(): Boolean = instance != null
    }
}
