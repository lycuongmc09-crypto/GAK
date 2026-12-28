package dev.gak.framegen.engine

/**
 * Snapshot of FgMetrics. The native side packs 13 floats in this exact order:
 * frames_ingested, real, interp, bypassed, scene_cut, black_held,
 * ingest_gpu_ms, flow_gpu_ms, warp_gpu_ms, total_fg_gpu_ms,
 * ema_input_frame_ms, effective_flow_scale, state.
 */
data class Metrics(
    val framesIngested: Long,
    val framesReal: Long,
    val framesInterp: Long,
    val framesBypassed: Long,
    val framesSceneCut: Long,
    val framesBlackHeld: Long,
    val ingestGpuMs: Float,
    val flowGpuMs: Float,
    val warpGpuMs: Float,
    val totalFgGpuMs: Float,
    val emaInputFrameMs: Float,
    val effectiveFlowScale: Float,
    val state: Int,
) {
    val inputFps: Float
        get() = if (emaInputFrameMs > 0.001f) 1000f / emaInputFrameMs else 0f

    companion object {
        const val FLOAT_COUNT = 13

        fun fromArray(values: FloatArray?): Metrics? {
            if (values == null || values.size < FLOAT_COUNT) return null
            return Metrics(
                framesIngested = values[0].toLong(),
                framesReal = values[1].toLong(),
                framesInterp = values[2].toLong(),
                framesBypassed = values[3].toLong(),
                framesSceneCut = values[4].toLong(),
                framesBlackHeld = values[5].toLong(),
                ingestGpuMs = values[6],
                flowGpuMs = values[7],
                warpGpuMs = values[8],
                totalFgGpuMs = values[9],
                emaInputFrameMs = values[10],
                effectiveFlowScale = values[11],
                state = values[12].toInt(),
            )
        }
    }
}
