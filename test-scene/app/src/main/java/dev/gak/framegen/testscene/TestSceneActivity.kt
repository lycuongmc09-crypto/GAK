package dev.gak.framegen.testscene

import android.app.Activity
import android.graphics.Color
import android.opengl.GLSurfaceView
import android.os.Bundle
import android.util.TypedValue
import android.view.Choreographer
import android.view.Gravity
import android.view.MotionEvent
import android.view.WindowInsets
import android.widget.Button
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.TextView
import java.util.Locale

/**
 * Test-scene host: GLSurfaceView + compact control bar.
 *
 * Frame pacing: GLSurfaceView is in RENDERMODE_WHEN_DIRTY and a Choreographer
 * callback on the UI thread issues requestRender() at most once per target interval.
 */
class TestSceneActivity : Activity() {

    private lateinit var glView: GLSurfaceView
    private lateinit var renderer: SceneRenderer
    private lateinit var fpsText: TextView
    private lateinit var probeText: TextView
    private lateinit var btn30: Button
    private lateinit var btn60: Button
    private lateinit var btnProbe: Button
    private lateinit var choreographer: Choreographer

    @Volatile
    private var targetFps = 60
    private var targetIntervalNs = 1_000_000_000L / 60
    private var lastFrameNs = 0L
    private var running = false
    private var probeEnabled = true

    private val fpsLock = Any()
    private var fpsWindowStartNs = 0L
    private var fpsWindowFrames = 0L

    private val frameCallback = object : Choreographer.FrameCallback {
        override fun doFrame(frameTimeNanos: Long) {
            if (!running) return
            val now = System.nanoTime()
            val interval = targetIntervalNs
            val elapsed = now - lastFrameNs
            if (elapsed >= interval - ONE_MS_NS) {
                if (elapsed >= interval * 3L / 2L) {
                    // Too far behind (jank, resume, target change): restart the grid.
                    lastFrameNs = now
                } else {
                    lastFrameNs += interval
                }
                glView.requestRender()
            }
            choreographer.postFrameCallback(this)
        }
    }

    private val frameListener = object : SceneRenderer.FrameListener {
        override fun onFrame() {
            recordDrawnFrame()
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)

        choreographer = Choreographer.getInstance()
        renderer = SceneRenderer()
        renderer.frameListener = frameListener

        glView = GLSurfaceView(this).apply {
            setEGLContextClientVersion(3)
            setEGLConfigChooser(8, 8, 8, 8, 0, 0)
            setPreserveEGLContextOnPause(true)
            setRenderer(renderer)
            renderMode = GLSurfaceView.RENDERMODE_WHEN_DIRTY
            setOnTouchListener { _, event -> handleTouch(event) }
        }

        val root = FrameLayout(this)
        root.setBackgroundColor(Color.BLACK)
        root.addView(
            glView,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT
            )
        )

        val controls = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setBackgroundColor(Color.argb(180, 6, 10, 18))
            setPadding(dp(6), dp(4), dp(6), dp(4))
        }

        btn30 = makeButton("30 FPS") { setTargetFps(30) }
        btn60 = makeButton("60 FPS") { setTargetFps(60) }
        val btnCut = makeButton("Scene Cut") { requestSceneCut() }
        btnProbe = makeButton("Touch Probe: ON") { toggleProbe() }

        fpsText = TextView(this).apply {
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f)
            setTextColor(Color.rgb(200, 235, 255))
            text = "FPS --.- / $targetFps"
            setPadding(dp(6), 0, dp(6), 0)
            gravity = Gravity.CENTER_VERTICAL
            maxLines = 1
        }
        probeText = TextView(this).apply {
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f)
            setTextColor(Color.rgb(255, 190, 250))
            text = "Probe: --, --"
            setPadding(dp(6), 0, dp(6), 0)
            gravity = Gravity.CENTER_VERTICAL
            maxLines = 1
        }

        controls.addView(btn30, barParams())
        controls.addView(btn60, barParams())
        controls.addView(btnCut, barParams())
        controls.addView(btnProbe, barParams())
        controls.addView(fpsText, barParams())
        controls.addView(probeText, barParams())

        controls.setOnApplyWindowInsetsListener { v, insets ->
            val bars = insets.getInsets(WindowInsets.Type.systemBars())
            v.setPadding(dp(6) + bars.left, dp(4), dp(6) + bars.right, dp(4) + bars.bottom)
            insets
        }

        root.addView(
            controls,
            FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.WRAP_CONTENT,
                FrameLayout.LayoutParams.WRAP_CONTENT,
                Gravity.BOTTOM or Gravity.START
            )
        )

        setContentView(root)
        updateTargetButtons()
        btnProbe.alpha = 1f
    }

    override fun onResume() {
        super.onResume()
        running = true
        synchronized(fpsLock) {
            fpsWindowStartNs = 0L
            fpsWindowFrames = 0L
        }
        glView.onResume()
        lastFrameNs = System.nanoTime()
        choreographer.removeFrameCallback(frameCallback)
        choreographer.postFrameCallback(frameCallback)
    }

    override fun onPause() {
        running = false
        choreographer.removeFrameCallback(frameCallback)
        glView.onPause()
        super.onPause()
    }

    private fun dp(value: Int): Int =
        (value * resources.displayMetrics.density + 0.5f).toInt()

    private fun barParams(): LinearLayout.LayoutParams =
        LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.WRAP_CONTENT,
            LinearLayout.LayoutParams.WRAP_CONTENT
        ).apply {
            setMargins(dp(2), 0, dp(2), 0)
        }

    private fun makeButton(label: String, onClick: () -> Unit): Button =
        Button(this).apply {
            text = label
            setAllCaps(false)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f)
            setTextColor(Color.WHITE)
            setBackgroundColor(Color.rgb(38, 52, 74))
            setMinimumWidth(dp(46))
            setMinimumHeight(dp(38))
            setPadding(dp(10), dp(2), dp(10), dp(2))
            setOnClickListener { onClick() }
        }

    private fun setTargetFps(fps: Int) {
        if (fps != 30 && fps != 60) return
        targetFps = fps
        targetIntervalNs = 1_000_000_000L / fps
        lastFrameNs = System.nanoTime()
        synchronized(fpsLock) {
            fpsWindowStartNs = 0L
            fpsWindowFrames = 0L
        }
        updateTargetButtons()
    }

    private fun updateTargetButtons() {
        btn30.alpha = if (targetFps == 30) 1f else 0.55f
        btn60.alpha = if (targetFps == 60) 1f else 0.55f
    }

    private fun requestSceneCut() {
        renderer.requestSceneCut()
        glView.requestRender()
    }

    private fun toggleProbe() {
        probeEnabled = !probeEnabled
        btnProbe.text = if (probeEnabled) "Touch Probe: ON" else "Touch Probe: OFF"
        btnProbe.alpha = if (probeEnabled) 1f else 0.55f
        if (probeEnabled) {
            probeText.text = "Probe: --, --"
        } else {
            renderer.setTouch(0f, 0f, false)
            probeText.text = "Probe: off"
        }
    }

    private fun handleTouch(event: MotionEvent): Boolean {
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN, MotionEvent.ACTION_MOVE -> {
                if (probeEnabled) {
                    val w = glView.width
                    val h = glView.height
                    if (w > 0 && h > 0) {
                        val nx = ((event.x / w) * 2f - 1f).coerceIn(-1f, 1f)
                        val ny = (1f - (event.y / h) * 2f).coerceIn(-1f, 1f)
                        renderer.setTouch(nx, ny, true)
                        probeText.text = String.format(Locale.US, "Probe: %.2f, %.2f", nx, ny)
                    }
                }
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                renderer.setTouch(0f, 0f, false)
            }
        }
        return true
    }

    /** Called on the GL thread after every drawn frame. */
    private fun recordDrawnFrame() {
        val now = System.nanoTime()
        var message: String? = null
        synchronized(fpsLock) {
            if (fpsWindowStartNs == 0L) {
                fpsWindowStartNs = now
                fpsWindowFrames = 0L
            } else {
                fpsWindowFrames++
                val elapsed = now - fpsWindowStartNs
                if (elapsed >= FPS_WINDOW_NS) {
                    val fps = fpsWindowFrames * 1_000_000_000.0 / elapsed
                    fpsWindowFrames = 0L
                    fpsWindowStartNs = now
                    message = String.format(Locale.US, "FPS %.1f / %d", fps, targetFps)
                }
            }
        }
        val text = message ?: return
        runOnUiThread { fpsText.text = text }
    }

    companion object {
        private const val ONE_MS_NS = 1_000_000L
        private const val FPS_WINDOW_NS = 500_000_000L
    }
}
