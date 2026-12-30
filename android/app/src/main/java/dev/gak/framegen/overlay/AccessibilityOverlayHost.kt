package dev.gak.framegen.overlay

import android.accessibilityservice.AccessibilityService
import android.graphics.Color
import android.graphics.PixelFormat
import android.view.Gravity
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.WindowManager
import android.widget.FrameLayout
import android.widget.TextView

/**
 * Primary overlay host using TYPE_ACCESSIBILITY_OVERLAY. With FLAG_NOT_TOUCHABLE
 * at alpha 1.0 touches pass straight through to the app below.
 *
 * Layout is a full-screen FrameLayout holding a translucent, z-ordered SurfaceView
 * (engine output) and a small top-left debug HUD TextView.
 */
open class AccessibilityOverlayHost : OverlayHost {

    protected open val windowType: Int
        get() = WindowManager.LayoutParams.TYPE_ACCESSIBILITY_OVERLAY

    private var windowManager: WindowManager? = null
    private var root: FrameLayout? = null
    private var surfaceView: SurfaceView? = null
    private var hudView: TextView? = null
    private var surfaceCallback: ((Surface?, Int, Int) -> Unit)? = null
    private var sizeCallback: ((Int, Int) -> Unit)? = null
    private var reportedSurface: Surface? = null
    private var displayWidth = 0
    private var displayHeight = 0

    var attached: Boolean = false
        private set

    override fun attach(
        service: AccessibilityService,
        onSurface: (Surface?, Int, Int) -> Unit,
        onSize: (Int, Int) -> Unit,
    ) {
        if (attached) detach()
        val wm = service.getSystemService(WindowManager::class.java)
        val metrics = service.resources.displayMetrics
        displayWidth = metrics.widthPixels
        displayHeight = metrics.heightPixels
        surfaceCallback = onSurface
        sizeCallback = onSize

        val container = FrameLayout(service)
        // CRITICAL: format must be set BEFORE the surface is created. Setting
        // it after setZOrderOnTop(true) leaves the surface opaque black, which
        // covers the whole screen until the engine draws its first frame.
        val sv = SurfaceView(service)
        sv.holder.setFormat(PixelFormat.TRANSLUCENT)
        sv.setZOrderOnTop(true)
        container.addView(
            sv,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT,
            ),
        )

        val hud = TextView(service)
        hud.setTextColor(Color.rgb(170, 255, 200))
        hud.textSize = 10f
        hud.setShadowLayer(2f, 1f, 1f, Color.BLACK)
        hud.setBackgroundColor(Color.argb(110, 0, 0, 0))
        hud.setPadding(14, 6, 14, 6)
        hud.text = "FrameGen"
        container.addView(
            hud,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
            ).apply { gravity = Gravity.TOP or Gravity.START },
        )

        sv.holder.addCallback(object : SurfaceHolder.Callback {
            override fun surfaceCreated(holder: SurfaceHolder) {
                if (!attached) return
                val s = holder.surface
                if (s.isValid) {
                    reportedSurface = s
                    val w = if (sv.width > 0) sv.width else displayWidth
                    val h = if (sv.height > 0) sv.height else displayHeight
                    surfaceCallback?.invoke(s, w, h)
                }
            }

            override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
                if (!attached) return
                if (width > 0 && height > 0) {
                    sizeCallback?.invoke(width, height)
                }
                val s = holder.surface
                if (s.isValid && reportedSurface !== s) {
                    reportedSurface = s
                    surfaceCallback?.invoke(s, width, height)
                }
            }

            override fun surfaceDestroyed(holder: SurfaceHolder) {
                if (!attached) return
                if (reportedSurface != null) {
                    reportedSurface = null
                    surfaceCallback?.invoke(null, 0, 0)
                }
            }
        })

        val params = WindowManager.LayoutParams(
            WindowManager.LayoutParams.MATCH_PARENT,
            WindowManager.LayoutParams.MATCH_PARENT,
            windowType,
            WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE or
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE or
                WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS or
                WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN or
                // Keep our own output out of screen capture. On Android 13-
                // (whole-display MediaProjection) a captured overlay would be
                // fed back into the engine, producing an endless mirror/ghost
                // trail. FLAG_SECURE hides this window from the capture while
                // it stays visible on screen.
                WindowManager.LayoutParams.FLAG_SECURE,
            PixelFormat.TRANSLUCENT,
        ).apply {
            gravity = Gravity.TOP or Gravity.START
            alpha = 1.0f
            x = 0
            y = 0
        }

        this.windowManager = wm
        this.root = container
        this.surfaceView = sv
        this.hudView = hud

        try {
            wm.addView(container, params)
            attached = true
        } catch (t: Throwable) {
            this.windowManager = null
            this.root = null
            this.surfaceView = null
            this.hudView = null
            surfaceCallback = null
            sizeCallback = null
            throw t
        }
    }

    override fun detach() {
        val wasAttached = attached
        attached = false
        val wm = windowManager
        val r = root
        windowManager = null
        root = null
        if (wasAttached && wm != null && r != null) {
            try {
                wm.removeViewImmediate(r)
            } catch (_: Throwable) {
            }
        }
        if (reportedSurface != null) {
            reportedSurface = null
            surfaceCallback?.invoke(null, 0, 0)
        }
        surfaceCallback = null
        sizeCallback = null
        surfaceView = null
        hudView = null
    }

    /** Update the overlay HUD text from any thread. */
    fun setHud(text: String) {
        val view = hudView ?: return
        view.post { view.text = text }
    }
}
