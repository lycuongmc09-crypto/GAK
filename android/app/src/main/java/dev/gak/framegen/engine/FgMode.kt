package dev.gak.framegen.engine

/** Mirrors FgMode in core/include/fg_engine.h. */
object FgMode {
    const val PASSTHROUGH = 0
    const val BLEND_2X = 1
    const val FLOW_2X = 2

    fun name(mode: Int): String = when (mode) {
        PASSTHROUGH -> "PASSTHROUGH"
        BLEND_2X -> "BLEND_2X"
        FLOW_2X -> "FLOW_2X"
        else -> "MODE_$mode"
    }
}

/** Engine states (FgEngineState). */
object FgState {
    const val IDLE = 0
    const val ACTIVE = 1
    const val BYPASSED = 2
    const val ERROR = 3

    fun name(state: Int): String = when (state) {
        IDLE -> "IDLE"
        ACTIVE -> "ACTIVE"
        BYPASSED -> "BYPASSED"
        ERROR -> "ERROR"
        else -> "STATE_$state"
    }
}

/** FgFrameFlags bits for nativeIngest. */
object FgFrameFlags {
    const val NONE = 0
    const val DISCONTINUITY = 1
    const val FORCE_BYPASS = 1 shl 1
    const val SUSPECT_BLACK = 1 shl 2
}
