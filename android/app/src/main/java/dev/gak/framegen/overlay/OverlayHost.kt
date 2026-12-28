package dev.gak.framegen.overlay

import android.accessibilityservice.AccessibilityService
import android.view.Surface

/**
 * Full-screen transparent overlay that hosts the SurfaceView the engine presents to.
 */
interface OverlayHost {
    /**
     * Adds the overlay window.
     * @param onSurface called with the valid Surface (and its size) when created and
     *                  with null when destroyed.
     * @param onSize called when the surface changes size.
     */
    fun attach(
        service: AccessibilityService,
        onSurface: (Surface?, Int, Int) -> Unit,
        onSize: (Int, Int) -> Unit,
    )

    fun detach()
}
