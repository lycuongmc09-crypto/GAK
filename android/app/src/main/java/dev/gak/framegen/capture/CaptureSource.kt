package dev.gak.framegen.capture

import android.media.Image

/**
 * Producer of captured frames.
 *
 * Contract for [onFrame]: the callback is invoked on the source's capture thread
 * and takes ownership of the [Image]; it MUST close the Image (after ingesting
 * its HardwareBuffer). The source never touches the Image after handing it off.
 */
interface CaptureSource {
    var onFrame: ((Image, Long) -> Unit)?
    fun start()
    fun stop()

    /**
     * Change the capture size (e.g. after display rotation). May be called
     * while running; the implementation recreates its reader/display at the
     * new size and keeps forwarding frames.
     */
    fun resize(width: Int, height: Int) {}
}
