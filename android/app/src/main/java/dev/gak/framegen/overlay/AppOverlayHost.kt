package dev.gak.framegen.overlay

import android.accessibilityservice.AccessibilityService
import android.view.Surface
import android.view.WindowManager

/**
 * Fallback overlay host using TYPE_APPLICATION_OVERLAY. Requires the
 * SYSTEM_ALERT_WINDOW permission ("Display over other apps"); without it
 * WindowManager.addView throws a SecurityException which is swallowed here
 * (see [lastError]). Not used by the default flow.
 */
class AppOverlayHost : AccessibilityOverlayHost() {

    override val windowType: Int
        get() = WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY

    var lastError: String? = null
        private set

    override fun attach(
        service: AccessibilityService,
        onSurface: (Surface?, Int, Int) -> Unit,
        onSize: (Int, Int) -> Unit,
    ) {
        try {
            super.attach(service, onSurface, onSize)
            lastError = null
        } catch (t: SecurityException) {
            lastError = "SYSTEM_ALERT_WINDOW not granted: ${t.message}"
        } catch (t: Throwable) {
            lastError = t.message ?: t.javaClass.simpleName
        }
    }
}
