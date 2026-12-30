package dev.gak.framegen.service

import android.app.Activity
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.Service
import android.content.Intent
import android.content.pm.ServiceInfo
import android.media.Image
import android.media.projection.MediaProjection
import android.media.projection.MediaProjectionManager
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.os.IBinder
import android.os.Looper
import android.os.Process
import android.view.Choreographer
import android.view.Surface
import android.view.WindowManager
import dev.gak.framegen.capture.SingleAppMediaProjectionSource
import dev.gak.framegen.engine.FgMode
import dev.gak.framegen.engine.FgState
import dev.gak.framegen.engine.Metrics
import dev.gak.framegen.engine.NativeBridge
import dev.gak.framegen.engine.Pacer
import dev.gak.framegen.engine.ThermalController
import dev.gak.framegen.overlay.OverlayBridge
import java.util.Locale
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit

/**
 * Foreground service (type mediaProjection) that owns the native engine and the
 * capture -> ingest -> render-tick loop.
 *
 * Thread model (per docs/ARCHITECTURE.md):
 *  - main thread: lifecycle, config updates (nativeSetConfig is thread-safe)
 *  - "fg-capture": ImageReader callbacks; forwards Images to "fg-render"
 *  - "fg-render": owns Choreographer + engine; serializes ingest, renderTick,
 *    setConfig/thermal and output-window changes.
 */
class FgForegroundService : Service() {

    private var projection: MediaProjection? = null
    private var projectionCallback: MediaProjection.Callback? = null

    @Volatile
    private var cfgMode: Int = FgMode.FLOW_2X

    @Volatile
    private var cfgFlowScale: Float = 0.5f

    @Volatile
    private var cfgTargetHz: Int = 60

    @Volatile
    private var cfgAutoBypass: Boolean = true

    @Volatile
    private var cfgHud: Boolean = true

    private var captureWidth = 0
    private var captureHeight = 0

    @Volatile
    private var enginePtr: Long = 0L
    private var renderThread: HandlerThread? = null
    private var renderHandler: Handler? = null
    private var choreographer: Choreographer? = null
    private var frameCallback: Choreographer.FrameCallback? = null

    @Volatile
    private var captureSource: SingleAppMediaProjectionSource? = null

    private val pacer = Pacer()
    private var thermal: ThermalController? = null
    private var lastAppliedThermal = -1
    private var lastThermalLevel = 0

    // Render-thread-only state.
    private var surfaceReady = false
    private var newFrameSinceTick = false
    private var lastIngestTsNs = 0L
    private var lastMetricsNs = 0L
    private var lastThermalPollNs = 0L
    private var lastErrorNs = 0L

    @Volatile
    private var stopping = false

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        val action = intent?.action
        if (intent == null || action == null) {
            if (enginePtr == 0L && renderThread == null) stopSelf()
            return START_NOT_STICKY
        }
        when (action) {
            ACTION_STOP -> {
                stopSelf()
                return START_NOT_STICKY
            }

            ACTION_CONFIG -> {
                readConfig(intent)
                postConfigUpdate()
                return START_NOT_STICKY
            }

            ACTION_START -> {
                handleStart(intent)
                return START_NOT_STICKY
            }

            else -> {
                if (enginePtr == 0L && renderThread == null) stopSelf()
                return START_NOT_STICKY
            }
        }
    }

    private fun handleStart(intent: Intent) {
        if (renderThread != null || enginePtr != 0L || stopping) {
            // Already running; ignore a duplicate start.
            return
        }
        readConfig(intent)
        ServiceState.resetRun()

        ensureChannel()
        try {
            startForeground(
                NOTIFICATION_ID,
                buildNotification(),
                ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION,
            )
        } catch (t: Throwable) {
            ServiceState.lastError = "startForeground: ${t.message}"
            stopSelf()
            return
        }

        val resultCode = intent.getIntExtra(EXTRA_RESULT_CODE, Activity.RESULT_CANCELED)
        val data: Intent? = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            intent.getParcelableExtra(EXTRA_RESULT_DATA, Intent::class.java)
        } else {
            @Suppress("DEPRECATION")
            intent.getParcelableExtra(EXTRA_RESULT_DATA)
        }
        if (resultCode != Activity.RESULT_OK || data == null) {
            ServiceState.lastError = "Thiếu quyền MediaProjection (hãy cấp quyền ghi màn hình)"
            stopSelf()
            return
        }

        if (!startProjection(resultCode, data)) {
            stopSelf()
            return
        }

        val size = resolveCaptureSize(intent)
        captureWidth = size.first
        captureHeight = size.second
        ServiceState.captureWidth = captureWidth
        ServiceState.captureHeight = captureHeight
        ServiceState.notifyChanged()

        startRenderThread()
    }

    private fun startProjection(resultCode: Int, data: Intent): Boolean {
        val manager = getSystemService(MediaProjectionManager::class.java)
        val p = try {
            manager.getMediaProjection(resultCode, data)
        } catch (t: Throwable) {
            ServiceState.lastError = "getMediaProjection: ${t.message}"
            null
        }
        if (p == null) {
            if (ServiceState.lastError == null) {
                ServiceState.lastError = "getMediaProjection trả về null"
            }
            return false
        }
        val cb = object : MediaProjection.Callback() {
            override fun onStop() {
                if (!stopping) {
                    ServiceState.lastError = "MediaProjection đã bị dừng"
                    stopSelf()
                }
            }
        }
        // Must be registered before createVirtualDisplay on Android 14+.
        p.registerCallback(cb, Handler(Looper.getMainLooper()))
        projection = p
        projectionCallback = cb
        return true
    }

    private fun resolveCaptureSize(intent: Intent): Pair<Int, Int> {
        var w = intent.getIntExtra(EXTRA_WIDTH, 0)
        var h = intent.getIntExtra(EXTRA_HEIGHT, 0)
        if (w <= 0 || h <= 0) {
            // CRITICAL: use the CURRENT window size, which already follows the
            // display rotation. maximumWindowMetrics always reports the
            // largest bounds (portrait on phones), so a landscape capture
            // became a portrait virtual display mirrored onto a landscape
            // surface = smeared, stretched garbage.
            try {
                val wm = getSystemService(WindowManager::class.java)
                val bounds = wm.currentWindowMetrics.bounds
                w = bounds.width()
                h = bounds.height()
            } catch (_: Throwable) {
                w = 0
                h = 0
            }
            if (w <= 0 || h <= 0) {
                val dm = resources.displayMetrics
                w = dm.widthPixels
                h = dm.heightPixels
            }
        }
        // Even dimensions are friendlier to swapchain / chroma assumptions.
        w = (w and 1.inv()).coerceAtLeast(2)
        h = (h and 1.inv()).coerceAtLeast(2)
        return Pair(w, h)
    }

    private fun readConfig(intent: Intent) {
        cfgMode = intent.getIntExtra(EXTRA_MODE, cfgMode).coerceIn(FgMode.PASSTHROUGH, FgMode.FLOW_2X)
        cfgFlowScale = intent.getFloatExtra(EXTRA_FLOW_SCALE, cfgFlowScale).coerceIn(0.25f, 1.0f)
        cfgTargetHz = if (intent.getIntExtra(EXTRA_TARGET_HZ, cfgTargetHz) >= 120) 120 else 60
        cfgAutoBypass = intent.getBooleanExtra(EXTRA_AUTO_BYPASS, cfgAutoBypass)
        cfgHud = intent.getBooleanExtra(EXTRA_HUD_ENABLED, cfgHud)
    }

    private fun startRenderThread() {
        val thread = HandlerThread("fg-render")
        thread.start()
        renderThread = thread
        val handler = Handler(thread.looper)
        renderHandler = handler
        handler.post {
            try {
                initOnRender()
            } catch (t: Throwable) {
                ServiceState.lastError = "initOnRender: ${t.message}"
                stopSelf()
            }
        }
    }

    // ---------------------------------------------------------------------
    // Render thread
    // ---------------------------------------------------------------------

    private fun initOnRender() {
        try {
            Process.setThreadPriority(Process.THREAD_PRIORITY_DISPLAY)
        } catch (_: Throwable) {
        }

        if (!NativeBridge.available) {
            ServiceState.lastError = "Không nạp được lib${NativeBridge.LIB}.so (cần arm64-v8a)"
            stopSelf()
            return
        }

        val engine = NativeBridge.nativeCreate()
        if (engine == 0L) {
            ServiceState.lastError = "fg_engine_create thất bại (cần Vulkan 1.1+ trên arm64)"
            stopSelf()
            return
        }
        enginePtr = engine

        thermal = ThermalController(applicationContext)
        lastAppliedThermal = -1
        lastThermalLevel = 0
        lastMetricsNs = 0L
        lastThermalPollNs = 0L
        lastIngestTsNs = 0L
        lastErrorNs = 0L
        newFrameSinceTick = false
        surfaceReady = false
        applyConfigOnRender()

        // Grant overlay visibility BEFORE registering the listener: the
        // accessibility service must not paint (black) until the user has
        // consented to capture and pressed START.
        ServiceState.overlayRequested = true
        OverlayBridge.setSurfaceListener { surface, w, h ->
            runOnRenderSync {
                applySurfaceOnRender(surface, w, h)
            }
        }

        val p = projection
        if (p == null) {
            ServiceState.lastError = "MediaProjection không còn hiệu lực"
            stopSelf()
            return
        }
        val source = SingleAppMediaProjectionSource(
            applicationContext, p, captureWidth, captureHeight,
        )
        source.onFrame = { image, timestampNs -> onCapturedFrame(source, image, timestampNs) }
        captureSource = source
        source.start()

        ServiceState.running = true
        ServiceState.notifyChanged()

        val cb = Choreographer.FrameCallback { frameTimeNanos -> onVsync(frameTimeNanos) }
        frameCallback = cb
        choreographer = Choreographer.getInstance()
        choreographer?.postFrameCallback(cb)
    }

    private fun applyConfigOnRender() {
        val engine = enginePtr
        if (engine == 0L) return
        val status = NativeBridge.nativeSetConfig(
            engine,
            cfgMode,
            cfgFlowScale,
            SHARPNESS_OFF,
            SCENE_CUT_THRESHOLD,
            STATIC_CONFIDENCE_BIAS,
            BLACK_FRAME_LUMA_THRESHOLD,
            cfgTargetHz,
            cfgAutoBypass,
        )
        if (status != 0) {
            ServiceState.lastError = "setConfig: ${NativeBridge.nativeStatusString(status)}"
        }
        pacer.targetHz = cfgTargetHz
        pacer.allowInterp = cfgMode != FgMode.PASSTHROUGH
    }

    private fun postConfigUpdate() {
        val handler = renderHandler ?: return
        if (enginePtr == 0L) return
        handler.post { applyConfigOnRender() }
    }

    private fun applySurfaceOnRender(surface: Surface?, w: Int, h: Int) {
        val engine = enginePtr
        if (engine == 0L) return
        // Guard: capture and overlay must agree on orientation/aspect. The
        // engine stretches the captured frame over the whole swapchain, so a
        // transposed pair (e.g. 1440x3200 capture onto a 1600x720 landscape
        // surface) renders smeared garbage instead of failing loudly.
        if (surface != null && surface.isValid && w > 0 && h > 0 &&
            captureWidth > 0 && captureHeight > 0 &&
            aspectMismatch(captureWidth, captureHeight, w, h)
        ) {
            // The display rotated after capture started (e.g. FrameGen UI
            // portrait -> TestScene landscape). Resize the capture to the new
            // surface instead of stretching the transposed frame.
            resizeCaptureTo(w, h)
        }
        if (surface != null && surface.isValid && w > 0 && h > 0) {
            val status = NativeBridge.nativeSetOutputWindow(engine, surface, w, h)
            if (status == 0) {
                surfaceReady = true
                ServiceState.outputWidth = w
                ServiceState.outputHeight = h
            } else {
                surfaceReady = false
                ServiceState.outputWidth = 0
                ServiceState.outputHeight = 0
                ServiceState.lastError = "setOutputWindow: ${NativeBridge.nativeStatusString(status)}"
            }
        } else {
            NativeBridge.nativeClearOutputWindow(engine)
            surfaceReady = false
            ServiceState.outputWidth = 0
            ServiceState.outputHeight = 0
        }
    }

    /** True when the two sizes are transposed (one landscape, one portrait). */
    private fun aspectMismatch(cw: Int, ch: Int, ow: Int, oh: Int): Boolean {
        if (cw == ow && ch == oh) return false
        val capLandscape = cw > ch
        val outLandscape = ow > oh
        return capLandscape != outLandscape
    }

    /**
     * Resize the running capture to a new size (display rotation). The same
     * source instance recreates its ImageReader + VirtualDisplay internally;
     * frames already in flight at the old size are dropped on ingest by the
     * size check in [ingestOnRender]. The engine re-allocates its frame
     * resources on the first frame at the new size (ensure_frame_resources).
     * The caller binds the surface right after this returns.
     */
    private fun resizeCaptureTo(newW: Int, newH: Int) {
        val source = captureSource ?: return
        captureWidth = (newW and 1.inv()).coerceAtLeast(2)
        captureHeight = (newH and 1.inv()).coerceAtLeast(2)
        ServiceState.captureWidth = captureWidth
        ServiceState.captureHeight = captureHeight
        ServiceState.notifyChanged()
        source.resize(captureWidth, captureHeight)
        lastIngestTsNs = 0L
        newFrameSinceTick = false
    }

    private fun runOnRenderSync(block: () -> Unit) {
        val thread = renderThread
        val handler = renderHandler
        if (handler == null || thread == null || Thread.currentThread() === thread) {
            block()
            return
        }
        val latch = CountDownLatch(1)
        val posted = handler.post {
            try {
                block()
            } finally {
                latch.countDown()
            }
        }
        if (posted) {
            try {
                latch.await(500, TimeUnit.MILLISECONDS)
            } catch (_: InterruptedException) {
            }
        }
    }

    /**
     * Called on the "fg-capture" thread. Takes ownership of [image].
     * Drops frames from a stale source (superseded by a rotation resize).
     */
    private fun onCapturedFrame(
        from: SingleAppMediaProjectionSource?,
        image: Image,
        timestampNs: Long,
    ) {
        if (from != null && captureSource !== from) {
            closeQuietly(image)
            return
        }
        val handler = renderHandler
        if (handler == null || enginePtr == 0L) {
            closeQuietly(image)
            return
        }
        val posted = handler.post { ingestOnRender(image, timestampNs) }
        if (!posted) {
            closeQuietly(image)
        }
    }

    /** Runs on "fg-render". Always closes [image]. */
    private fun ingestOnRender(image: Image, timestampNs: Long) {
        val engine = enginePtr
        if (engine == 0L) {
            closeQuietly(image)
            return
        }
        // Drop frames produced at the pre-rotation size while the capture is
        // being resized: ingesting them would recreate the engine's frame
        // resources at the wrong orientation and smear the first frames.
        if (image.width != captureWidth || image.height != captureHeight) {
            closeQuietly(image)
            return
        }
        val previous = lastIngestTsNs
        val discontinuity = previous != 0L &&
            (timestampNs < previous || timestampNs - previous > DISCONTINUITY_GAP_NS)
        pacer.onCapture(timestampNs, discontinuity)

        var status = ERR_INTERNAL
        try {
            val buffer = image.hardwareBuffer
                ?: throw IllegalStateException("Image has no hardware buffer")
            try {
                // ImageReader has already released the buffer to us; no acquire fence.
                status = NativeBridge.nativeIngestAhb(engine, buffer, -1, ROTATION_0)
            } finally {
                try {
                    buffer.close()
                } catch (_: Throwable) {
                }
            }
        } catch (t: Throwable) {
            status = ERR_INTERNAL
            ServiceState.lastError = "ingest: ${t.message}"
        } finally {
            closeQuietly(image)
        }

        lastIngestTsNs = timestampNs
        if (status >= 0) {
            // FG_OK or FG_SKIPPED_*: the engine consumed the frame (or deliberately held
            // the previous one). Show the newest real frame on the next vsync.
            newFrameSinceTick = true
        } else {
            noteError("ingest", status)
        }
    }

    private fun onVsync(frameTimeNanos: Long) {
        val engine = enginePtr
        if (engine == 0L) return
        val cb = frameCallback
        if (cb != null) {
            choreographer?.postFrameCallback(cb)
        }

        val now = System.nanoTime()

        // Thermal poll (ThermalController itself throttles to 1/10s).
        if (now - lastThermalPollNs >= THERMAL_CHECK_INTERVAL_NS) {
            lastThermalPollNs = now
            val level = thermal?.poll(now) ?: ThermalController.LEVEL_NONE
            if (level != lastAppliedThermal) {
                lastAppliedThermal = level
                lastThermalLevel = level
                NativeBridge.nativeSetThermal(engine, level)
                ServiceState.thermalLevel = level
            }
        }

        val hasNewFrame = newFrameSinceTick
        newFrameSinceTick = false
        val mode = cfgMode
        pacer.targetHz = cfgTargetHz
        pacer.allowInterp = mode != FgMode.PASSTHROUGH
        val proposal = !hasNewFrame && surfaceReady && mode != FgMode.PASSTHROUGH
        val interp = pacer.decide(proposal, frameTimeNanos)

        if (surfaceReady) {
            val interpT = if (interp) 0.5f else 1.0f
            val status = NativeBridge.nativeRenderTick(engine, frameTimeNanos, interpT, interp)
            if (status < 0) {
                ServiceState.lastRenderStatus = status
                noteError("renderTick", status)
            }
        }

        if (now - lastMetricsNs >= METRICS_INTERVAL_NS) {
            lastMetricsNs = now
            publishMetrics(engine)
        }
    }

    private fun publishMetrics(engine: Long) {
        val array = try {
            NativeBridge.nativeGetMetrics(engine)
        } catch (_: Throwable) {
            null
        }
        val m = Metrics.fromArray(array)
        ServiceState.metrics = m
        ServiceState.bypassReason = pacer.bypassReason
        if (m != null) {
            ServiceState.ingestCount = m.framesIngested
        }
        captureSource?.lastError?.let { err ->
            ServiceState.lastError = "capture: $err"
        }
        if (m != null && cfgHud) {
            OverlayBridge.updateHud(buildHudText(m))
        }
    }

    private fun buildHudText(m: Metrics): String {
        val sb = StringBuilder()
        sb.append(
            String.format(
                Locale.US,
                "FG %.1f fps | real %d interp %d bypass %d",
                m.inputFps, m.framesReal, m.framesInterp, m.framesBypassed,
            )
        )
        sb.append(
            String.format(
                Locale.US,
                "\nGPU in %.2f flow %.2f warp %.2f total %.2f ms | scale %.2f",
                m.ingestGpuMs, m.flowGpuMs, m.warpGpuMs, m.totalFgGpuMs, m.effectiveFlowScale,
            )
        )
        sb.append("\n").append(FgMode.name(cfgMode))
        sb.append(" | thermal ").append(ThermalController.name(lastThermalLevel))
        val reason = pacer.bypassReason
        if (reason != null) sb.append(" | bypass ").append(reason)
        sb.append(" | ").append(FgState.name(m.state))
        return sb.toString()
    }

    private fun noteError(stage: String, status: Int) {
        val now = System.nanoTime()
        if (now - lastErrorNs > 2_000_000_000L) {
            lastErrorNs = now
            val text = try {
                NativeBridge.nativeStatusString(status)
            } catch (_: Throwable) {
                "status $status"
            }
            ServiceState.lastError = "$stage: $text"
        }
    }

    private fun closeQuietly(image: Image) {
        try {
            image.close()
        } catch (_: Throwable) {
        }
    }

    // ---------------------------------------------------------------------
    // Lifecycle teardown
    // ---------------------------------------------------------------------

    override fun onDestroy() {
        stopping = true
        OverlayBridge.setSurfaceListener(null)
        // Withdraw overlay visibility so the accessibility service detaches
        // the window immediately instead of lingering black over the screen.
        ServiceState.overlayRequested = false

        // Stop capture first so no further Images are posted to the render thread.
        val source = captureSource
        captureSource = null
        if (source != null) {
            try {
                source.stop()
            } catch (_: Throwable) {
            }
        }

        val handler = renderHandler
        val thread = renderThread
        renderHandler = null
        renderThread = null
        if (handler != null) {
            val latch = CountDownLatch(1)
            val posted = handler.post {
                try {
                    val cb = frameCallback
                    if (cb != null) {
                        try {
                            choreographer?.removeFrameCallback(cb)
                        } catch (_: Throwable) {
                        }
                    }
                    frameCallback = null
                    val engine = enginePtr
                    enginePtr = 0L
                    if (engine != 0L) {
                        try {
                            NativeBridge.nativeClearOutputWindow(engine)
                        } catch (_: Throwable) {
                        }
                        try {
                            NativeBridge.nativeDestroy(engine)
                        } catch (_: Throwable) {
                        }
                    }
                } finally {
                    latch.countDown()
                }
            }
            if (posted) {
                try {
                    latch.await(2000, TimeUnit.MILLISECONDS)
                } catch (_: InterruptedException) {
                }
            }
            if (thread != null) {
                thread.quitSafely()
            }
        }

        val p = projection
        val pc = projectionCallback
        projection = null
        projectionCallback = null
        if (p != null) {
            if (pc != null) {
                try {
                    p.unregisterCallback(pc)
                } catch (_: Throwable) {
                }
            }
            try {
                p.stop()
            } catch (_: Throwable) {
            }
        }

        try {
            stopForeground(STOP_FOREGROUND_REMOVE)
        } catch (_: Throwable) {
        }

        ServiceState.running = false
        ServiceState.metrics = null
        ServiceState.bypassReason = null
        ServiceState.notifyChanged()
        super.onDestroy()
    }

    // ---------------------------------------------------------------------
    // Notification
    // ---------------------------------------------------------------------

    private fun ensureChannel() {
        val nm = getSystemService(NotificationManager::class.java) ?: return
        if (nm.getNotificationChannel(CHANNEL_ID) == null) {
            val channel = NotificationChannel(
                CHANNEL_ID,
                "FrameGen service",
                NotificationManager.IMPORTANCE_LOW,
            ).apply {
                description = "Frame generation overlay service"
                setShowBadge(false)
            }
            nm.createNotificationChannel(channel)
        }
    }

    private fun buildNotification(): Notification {
        return Notification.Builder(this, CHANNEL_ID)
            .setSmallIcon(android.R.drawable.ic_media_play)
            .setContentTitle("FrameGen")
            .setContentText("FrameGen running")
            .setOngoing(true)
            .setCategory(Notification.CATEGORY_SERVICE)
            .build()
    }

    companion object {
        const val ACTION_START = "dev.gak.framegen.action.START"
        const val ACTION_STOP = "dev.gak.framegen.action.STOP"
        const val ACTION_CONFIG = "dev.gak.framegen.action.CONFIG"

        const val EXTRA_RESULT_CODE = "resultCode"
        const val EXTRA_RESULT_DATA = "resultData"
        const val EXTRA_WIDTH = "width"
        const val EXTRA_HEIGHT = "height"
        const val EXTRA_MODE = "mode"
        const val EXTRA_FLOW_SCALE = "flowScale"
        const val EXTRA_TARGET_HZ = "targetHz"
        const val EXTRA_AUTO_BYPASS = "autoBypass"
        const val EXTRA_HUD_ENABLED = "hudEnabled"

        private const val CHANNEL_ID = "fg_service"
        private const val NOTIFICATION_ID = 0x4601

        private const val SHARPNESS_OFF = 0.0f
        private const val SCENE_CUT_THRESHOLD = 0.35f
        private const val STATIC_CONFIDENCE_BIAS = 0.5f
        private const val BLACK_FRAME_LUMA_THRESHOLD = 0.01f
        private const val ROTATION_0 = 0
        private const val ERR_INTERNAL = -8

        private const val METRICS_INTERVAL_NS = 1_000_000_000L
        private const val THERMAL_CHECK_INTERVAL_NS = 1_000_000_000L
        private const val DISCONTINUITY_GAP_NS = 350_000_000L
    }
}
