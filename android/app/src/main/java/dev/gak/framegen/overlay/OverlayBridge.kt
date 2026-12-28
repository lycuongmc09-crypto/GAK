package dev.gak.framegen.overlay

import android.view.Surface

/**
 * Decouples FgAccessibilityService (which owns the overlay window) from
 * FgForegroundService (which owns the engine). The render side registers a
 * surface listener; the accessibility side publishes surface lifecycle events.
 * Registering while a surface is already alive delivers it immediately so the
 * engine can attach even if the service starts after the overlay.
 */
object OverlayBridge {
    private val lock = Any()
    private var surface: Surface? = null
    private var width: Int = 0
    private var height: Int = 0
    private var listener: ((Surface?, Int, Int) -> Unit)? = null

    @Volatile
    var hudListener: ((String) -> Unit)? = null

    fun updateSurface(newSurface: Surface?, w: Int, h: Int) {
        val valid = newSurface != null && newSurface.isValid
        val s: Surface? = if (valid) newSurface else null
        val ww = if (valid) w else 0
        val hh = if (valid) h else 0
        val l: ((Surface?, Int, Int) -> Unit)?
        synchronized(lock) {
            surface = s
            width = ww
            height = hh
            l = listener
        }
        l?.invoke(s, ww, hh)
    }

    fun setSurfaceListener(l: ((Surface?, Int, Int) -> Unit)?) {
        var pending: Triple<Surface, Int, Int>? = null
        synchronized(lock) {
            listener = l
            val s = surface
            if (l != null && s != null && s.isValid) {
                pending = Triple(s, width, height)
            }
        }
        val p = pending
        if (p != null) {
            l?.invoke(p.first, p.second, p.third)
        }
    }

    fun updateHud(text: String) {
        hudListener?.invoke(text)
    }
}
