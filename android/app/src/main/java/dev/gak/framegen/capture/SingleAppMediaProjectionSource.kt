package dev.gak.framegen.capture

import android.content.Context
import android.graphics.PixelFormat
import android.hardware.HardwareBuffer
import android.hardware.display.DisplayManager
import android.hardware.display.VirtualDisplay
import android.media.Image
import android.media.ImageReader
import android.media.projection.MediaProjection
import android.os.Handler
import android.os.HandlerThread
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit

/**
 * MediaProjection capture backed by an ImageReader with GPU/AHB buffers.
 * On Android 14+ the projection token handed to MediaProjection is created from
 * MediaProjectionConfig.createConfigForUserChoice(), so the user can restrict
 * capture to a single app. On Android 13 the platform has no single-app capture,
 * so the projection captures the whole display; this class only sees whatever
 * the projection yields.
 *
 * Images are acquired with acquireLatestImage() on a dedicated "fg-capture"
 * HandlerThread and forwarded to [onFrame], which owns and closes them.
 */
class SingleAppMediaProjectionSource(
    context: Context,
    private val projection: MediaProjection,
    private var width: Int,
    private var height: Int,
    private val densityDpi: Int = context.resources.displayMetrics.densityDpi,
) : CaptureSource {

    private val thread = HandlerThread("fg-capture").apply { start() }
    private val handler = Handler(thread.looper)

    @Volatile
    private var running = false
    private var reader: ImageReader? = null
    private var virtualDisplay: VirtualDisplay? = null

    override var onFrame: ((Image, Long) -> Unit)? = null

    override fun start() {
        if (running) return
        running = true
        handler.post {
            if (!running) return@post
            setupOnCaptureThread(width, height)
        }
    }

    /**
     * Recreate reader + VirtualDisplay at a new size (display rotation).
     * Without this the virtual display stays at its creation size: after
     * rotating to landscape it kept producing portrait frames, which the
     * engine then stretched over the landscape overlay = smeared garbage.
     */
    override fun resize(newWidth: Int, newHeight: Int) {
        if (newWidth <= 0 || newHeight <= 0 || !running) return
        if (newWidth == width && newHeight == height) return
        width = newWidth
        height = newHeight
        handler.post {
            if (!running) return@post
            releaseOnCaptureThread()
            setupOnCaptureThread(width, height)
        }
    }

    /** Capture-thread only. Creates ImageReader + VirtualDisplay at (w, h). */
    private fun setupOnCaptureThread(w: Int, h: Int) {
        try {
            // GPU_SAMPLED_IMAGE: consumer is the Vulkan engine.
            // CPU_READ_OFTEN: lets the engine fall back to CPU-locking the
            // AHB when it cannot be sampled directly.
            val usage = HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE or
                HardwareBuffer.USAGE_CPU_READ_OFTEN
            val imageReader = ImageReader.newInstance(
                w, h, PixelFormat.RGBA_8888, MAX_IMAGES, usage
            )
            reader = imageReader

            imageReader.setOnImageAvailableListener({ ir ->
                val image: Image = (try {
                    ir.acquireLatestImage()
                } catch (t: Throwable) {
                    null
                }) ?: return@setOnImageAvailableListener

                val callback = onFrame
                if (callback == null) {
                    try {
                        image.close()
                    } catch (_: Throwable) {
                    }
                } else {
                    try {
                        // Ownership of the Image passes to the callback.
                        callback(image, image.timestamp)
                    } catch (t: Throwable) {
                        try {
                            image.close()
                        } catch (_: Throwable) {
                        }
                    }
                }
            }, handler)

            virtualDisplay = projection.createVirtualDisplay(
                "FrameGen",
                w,
                h,
                densityDpi,
                DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR or
                    DisplayManager.VIRTUAL_DISPLAY_FLAG_PUBLIC,
                imageReader.surface,
                null,
                handler,
            )
        } catch (t: Throwable) {
            lastError = t.message ?: t.javaClass.simpleName
            running = false
            releaseOnCaptureThread()
        }
    }

    override fun stop() {
        if (!running && reader == null && virtualDisplay == null) {
            thread.quitSafely()
            return
        }
        running = false
        val latch = CountDownLatch(1)
        val posted = handler.post {
            try {
                releaseOnCaptureThread()
            } finally {
                latch.countDown()
            }
        }
        if (posted) {
            try {
                latch.await(1500, TimeUnit.MILLISECONDS)
            } catch (_: InterruptedException) {
            }
        }
        thread.quitSafely()
    }

    private fun releaseOnCaptureThread() {
        val vd = virtualDisplay
        virtualDisplay = null
        if (vd != null) {
            try {
                vd.release()
            } catch (_: Throwable) {
            }
        }
        val ir = reader
        reader = null
        if (ir != null) {
            try {
                ir.setOnImageAvailableListener(null, null)
            } catch (_: Throwable) {
            }
            try {
                ir.close()
            } catch (_: Throwable) {
            }
        }
    }

    /** Last setup error (e.g. VirtualDisplay rejected), if any. */
    @Volatile
    var lastError: String? = null
        private set

    companion object {
        private const val MAX_IMAGES = 3
    }
}
