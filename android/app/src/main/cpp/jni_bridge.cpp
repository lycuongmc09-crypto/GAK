#include <jni.h>

#include <android/hardware_buffer.h>
#include <android/hardware_buffer_jni.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>

#include <cstdint>
#include <cstring>

#include "fg_engine.h"

namespace {

constexpr const char* kTag = "FgJni";
constexpr jsize kMetricCount = 13;

// Keep our own reference to the ANativeWindow handed to the engine. The engine may
// acquire its own reference internally; holding one here guarantees the window stays
// valid even if it does not, and avoids a dangling pointer on surface teardown.
ANativeWindow* g_heldWindow = nullptr;

void replaceHeldWindow(ANativeWindow* window) {
    if (g_heldWindow == window) {
        return;
    }
    if (g_heldWindow != nullptr) {
        ANativeWindow_release(g_heldWindow);
    }
    g_heldWindow = window;
}

inline FgEngine* asEngine(jlong handle) {
    return reinterpret_cast<FgEngine*>(handle);
}

}  // namespace

extern "C" {

JNIEXPORT jlong JNICALL
Java_dev_gak_framegen_engine_NativeBridge_nativeCreate(JNIEnv* /*env*/, jclass /*clazz*/) {
    FgEngineCreateInfo info;
    std::memset(&info, 0, sizeof(info));
    info.api_version = FG_ENGINE_API_VERSION;
    info.enable_validation = 0;
    info.enable_gpu_timestamps = 1;

    FgEngine* engine = nullptr;
    const FgStatus status = fg_engine_create(&info, &engine);
    if (status != FG_OK || engine == nullptr) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "fg_engine_create failed: %d (%s)",
                            static_cast<int>(status), fg_status_to_string(status));
        return 0;
    }
    return reinterpret_cast<jlong>(engine);
}

JNIEXPORT void JNICALL
Java_dev_gak_framegen_engine_NativeBridge_nativeDestroy(JNIEnv* /*env*/, jclass /*clazz*/,
                                                        jlong handle) {
    FgEngine* engine = asEngine(handle);
    if (engine == nullptr) {
        return;
    }
    fg_engine_destroy(engine);
    replaceHeldWindow(nullptr);
}

JNIEXPORT jint JNICALL
Java_dev_gak_framegen_engine_NativeBridge_nativeSetConfig(JNIEnv* /*env*/, jclass /*clazz*/,
                                                          jlong handle, jint mode,
                                                          jfloat flowScale, jfloat sharpness,
                                                          jfloat sceneCutThreshold,
                                                          jfloat staticConfidenceBias,
                                                          jfloat blackFrameLumaThreshold,
                                                          jint targetOutputHz,
                                                          jboolean enableAutoBypass) {
    FgEngine* engine = asEngine(handle);
    if (engine == nullptr) {
        return static_cast<jint>(FG_ERR_INVALID_ARG);
    }

    FgEngineConfig config;
    std::memset(&config, 0, sizeof(config));
    fg_engine_default_config(&config);
    config.mode = static_cast<FgMode>(mode);
    config.flow_scale = flowScale;
    config.sharpness = sharpness;
    config.scene_cut_threshold = sceneCutThreshold;
    config.static_confidence_bias = staticConfidenceBias;
    config.black_frame_luma_threshold = blackFrameLumaThreshold;
    config.target_output_hz = targetOutputHz < 0 ? 0u : static_cast<uint32_t>(targetOutputHz);
    config.enable_auto_bypass = enableAutoBypass ? 1 : 0;

    const FgStatus status = fg_engine_set_config(engine, &config);
    if (status != FG_OK) {
        __android_log_print(ANDROID_LOG_WARN, kTag, "fg_engine_set_config failed: %d (%s)",
                            static_cast<int>(status), fg_status_to_string(status));
    }
    return static_cast<jint>(status);
}

JNIEXPORT void JNICALL
Java_dev_gak_framegen_engine_NativeBridge_nativeSetThermal(JNIEnv* /*env*/, jclass /*clazz*/,
                                                           jlong handle, jint level) {
    FgEngine* engine = asEngine(handle);
    if (engine == nullptr) {
        return;
    }
    fg_engine_set_thermal_level(engine, static_cast<FgThermalLevel>(level));
}

JNIEXPORT jfloatArray JNICALL
Java_dev_gak_framegen_engine_NativeBridge_nativeGetMetrics(JNIEnv* env, jclass /*clazz*/,
                                                           jlong handle) {
    jfloatArray out = env->NewFloatArray(kMetricCount);
    if (out == nullptr) {
        return nullptr;
    }

    FgMetrics metrics;
    std::memset(&metrics, 0, sizeof(metrics));
    FgEngine* engine = asEngine(handle);
    if (engine == nullptr || fg_engine_get_metrics(engine, &metrics) != FG_OK) {
        return out;
    }

    const jfloat values[kMetricCount] = {
        static_cast<jfloat>(metrics.frames_ingested),
        static_cast<jfloat>(metrics.frames_presented_real),
        static_cast<jfloat>(metrics.frames_presented_interp),
        static_cast<jfloat>(metrics.frames_bypassed),
        static_cast<jfloat>(metrics.frames_scene_cut),
        static_cast<jfloat>(metrics.frames_black_held),
        metrics.ingest_gpu_ms,
        metrics.flow_gpu_ms,
        metrics.warp_gpu_ms,
        metrics.total_fg_gpu_ms,
        metrics.ema_input_frame_ms,
        metrics.effective_flow_scale,
        static_cast<jfloat>(metrics.state),
    };
    env->SetFloatArrayRegion(out, 0, kMetricCount, values);
    return out;
}

JNIEXPORT jint JNICALL
Java_dev_gak_framegen_engine_NativeBridge_nativeSetOutputWindow(JNIEnv* env, jclass /*clazz*/,
                                                                jlong handle, jobject surface,
                                                                jint width, jint height) {
    FgEngine* engine = asEngine(handle);
    if (engine == nullptr) {
        return static_cast<jint>(FG_ERR_INVALID_ARG);
    }

    ANativeWindow* window = nullptr;
    if (surface != nullptr) {
        window = ANativeWindow_fromSurface(env, surface);
    }
    const FgStatus status = fg_engine_set_output_window(
        engine, window,
        width < 0 ? 0u : static_cast<uint32_t>(width),
        height < 0 ? 0u : static_cast<uint32_t>(height));
    replaceHeldWindow(window);
    return static_cast<jint>(status);
}

JNIEXPORT void JNICALL
Java_dev_gak_framegen_engine_NativeBridge_nativeClearOutputWindow(JNIEnv* /*env*/,
                                                                  jclass /*clazz*/,
                                                                  jlong handle) {
    FgEngine* engine = asEngine(handle);
    if (engine != nullptr) {
        fg_engine_set_output_window(engine, nullptr, 0, 0);
    }
    replaceHeldWindow(nullptr);
}

JNIEXPORT jint JNICALL
Java_dev_gak_framegen_engine_NativeBridge_nativeIngest(JNIEnv* env, jclass /*clazz*/,
                                                       jlong handle, jobject hardwareBuffer,
                                                       jlong timestampNs, jint width, jint height,
                                                       jint cropL, jint cropT, jint cropR,
                                                       jint cropB, jint rotation, jint flags) {
    FgEngine* engine = asEngine(handle);
    if (engine == nullptr || hardwareBuffer == nullptr) {
        return static_cast<jint>(FG_ERR_INVALID_ARG);
    }

    AHardwareBuffer* ahb = AHardwareBuffer_fromHardwareBuffer(env, hardwareBuffer);
    if (ahb == nullptr) {
        return static_cast<jint>(FG_ERR_INVALID_ARG);
    }

    FgFrameMeta meta;
    std::memset(&meta, 0, sizeof(meta));
    meta.timestamp_ns = static_cast<int64_t>(timestampNs);
    meta.width = width < 0 ? 0u : static_cast<uint32_t>(width);
    meta.height = height < 0 ? 0u : static_cast<uint32_t>(height);
    meta.crop.left = static_cast<int32_t>(cropL);
    meta.crop.top = static_cast<int32_t>(cropT);
    meta.crop.right = static_cast<int32_t>(cropR);
    meta.crop.bottom = static_cast<int32_t>(cropB);
    meta.rotation = static_cast<FgRotation>(rotation);
    meta.flags = static_cast<uint32_t>(flags);

    // No fence fd: the ImageReader buffer is already available, and a NULL release fence
    // asks the engine to finish reading before returning so the Image can be closed here.
    return static_cast<jint>(fg_engine_ingest_ahb(engine, ahb, &meta, -1, nullptr));
}

JNIEXPORT jint JNICALL
Java_dev_gak_framegen_engine_NativeBridge_nativeRenderTick(JNIEnv* /*env*/, jclass /*clazz*/,
                                                           jlong handle, jlong vsyncNs,
                                                           jfloat interpT, jboolean isInterp) {
    FgEngine* engine = asEngine(handle);
    if (engine == nullptr) {
        return static_cast<jint>(FG_ERR_INVALID_ARG);
    }
    return static_cast<jint>(fg_engine_render_tick(
        engine, static_cast<int64_t>(vsyncNs), interpT, isInterp ? 1u : 0u));
}

JNIEXPORT jstring JNICALL
Java_dev_gak_framegen_engine_NativeBridge_nativeStatusString(JNIEnv* env, jclass /*clazz*/,
                                                             jint status) {
    const char* text = fg_status_to_string(static_cast<FgStatus>(status));
    if (text == nullptr) {
        text = "unknown";
    }
    return env->NewStringUTF(text);
}

}  // extern "C"
