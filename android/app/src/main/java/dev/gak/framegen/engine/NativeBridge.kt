package dev.gak.framegen.engine

import android.hardware.HardwareBuffer
import android.view.Surface

/**
 * JNI facade over libfg_android.so.
 *
 * NativeBridge is a Kotlin object, so every external fun below is an instance
 * method of dev.gak.framegen.engine.NativeBridge (the singleton INSTANCE is
 * passed as the second JNI argument, unused on the C++ side). Symbols are the
 * plain JNI short names, e.g. Java_dev_gak_framegen_engine_NativeBridge_nativeCreate.
 *
 * Only the render thread may call create/destroy/ingest/renderTick/setOutputWindow.
 */
object NativeBridge {
    const val LIB = "fg_android"

    val available: Boolean = try {
        System.loadLibrary(LIB)
        true
    } catch (t: Throwable) {
        false
    }

    external fun nativeCreate(): Long

    external fun nativeDestroy(ptr: Long)

    external fun nativeSetConfig(
        ptr: Long,
        mode: Int,
        flowScale: Float,
        sharpness: Float,
        sceneCutThreshold: Float,
        staticConfidenceBias: Float,
        blackFrameLumaThreshold: Float,
        targetOutputHz: Int,
        enableAutoBypass: Boolean,
    ): Int

    external fun nativeSetThermal(ptr: Long, level: Int)

    external fun nativeGetMetrics(ptr: Long): FloatArray

    external fun nativeSetOutputWindow(ptr: Long, surface: Surface?, width: Int, height: Int): Int

    external fun nativeClearOutputWindow(ptr: Long)

    external fun nativeIngest(
        ptr: Long,
        buffer: HardwareBuffer,
        timestampNs: Long,
        width: Int,
        height: Int,
        cropL: Int,
        cropT: Int,
        cropR: Int,
        cropB: Int,
        rotation: Int,
        flags: Int,
    ): Int

    external fun nativeRenderTick(ptr: Long, vsyncNs: Long, interpT: Float, isInterp: Boolean): Int

    external fun nativeStatusString(status: Int): String
}
