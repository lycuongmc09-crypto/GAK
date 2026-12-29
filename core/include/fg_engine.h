#ifndef FG_ENGINE_H
#define FG_ENGINE_H

#include <stdint.h>
#include <stddef.h>

#if defined(__ANDROID__)
#include <android/hardware_buffer.h>
#include <android/native_window.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define FG_ENGINE_API_VERSION 1u
#define FG_MAX_PROTECTED_RECTS 4u

/* Visibility macro */
#if defined(_WIN32)
#define FG_API __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define FG_API __attribute__((visibility("default")))
#else
#define FG_API
#endif

typedef struct FgEngine FgEngine;

typedef enum FgStatus {
    FG_SKIPPED_NO_SURFACE  = 3,
    FG_SKIPPED_BYPASSED    = 2,
    FG_SKIPPED_BLACK_FRAME = 1,
    FG_OK                  = 0,

    FG_ERR_INVALID_ARG        = -1,
    FG_ERR_NOT_INITIALIZED    = -2,
    FG_ERR_NO_VULKAN          = -3,
    FG_ERR_UNSUPPORTED_FORMAT = -4,
    FG_ERR_OUT_OF_MEMORY      = -5,
    FG_ERR_SURFACE_LOST       = -6,
    FG_ERR_DEVICE_LOST        = -7,
    FG_ERR_INTERNAL           = -8
} FgStatus;

typedef enum FgMode {
    FG_MODE_PASSTHROUGH = 0, /* Chỉ copy/hiện frame gốc (G1) */
    FG_MODE_BLEND_2X    = 1, /* Trộn alpha 50% kiểm tra nhịp (G2) */
    FG_MODE_FLOW_2X     = 2  /* Nội suy optical flow (G3+) */
} FgMode;

typedef enum FgRotation {
    FG_ROTATION_0   = 0,
    FG_ROTATION_90  = 90,
    FG_ROTATION_180 = 180,
    FG_ROTATION_270 = 270
} FgRotation;

typedef enum FgThermalLevel {
    FG_THERMAL_NONE     = 0,
    FG_THERMAL_LIGHT    = 1,
    FG_THERMAL_MODERATE = 2,
    FG_THERMAL_SEVERE   = 3,
    FG_THERMAL_CRITICAL = 4
} FgThermalLevel;

typedef enum FgEngineState {
    FG_STATE_IDLE     = 0,
    FG_STATE_ACTIVE   = 1,
    FG_STATE_BYPASSED = 2,
    FG_STATE_ERROR    = 3
} FgEngineState;

typedef enum FgFrameFlags {
    FG_FRAME_FLAG_NONE          = 0u,
    FG_FRAME_FLAG_DISCONTINUITY = 1u << 0, /* Đổi app, resize, resume sau tạm dừng */
    FG_FRAME_FLAG_FORCE_BYPASS  = 1u << 1, /* Notification shade / keyboard / tạm tắt */
    FG_FRAME_FLAG_SUSPECT_BLACK = 1u << 2  /* OS báo khung đen / privacy guard */
} FgFrameFlags;

typedef struct FgNormRect {
    float left;   /* [0.0 .. 1.0] */
    float top;    /* [0.0 .. 1.0] */
    float right;  /* [0.0 .. 1.0] */
    float bottom; /* [0.0 .. 1.0] */
} FgNormRect;

typedef struct FgCropRect {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
} FgCropRect;

typedef struct FgFrameMeta {
    int64_t    timestamp_ns;  /* CLOCK_MONOTONIC ns từ producer */
    uint32_t   width;         /* Chiều rộng gốc buffer */
    uint32_t   height;        /* Chiều cao gốc buffer */
    FgCropRect crop;          /* Nếu right<=left hoặc bottom<=top -> dùng full buffer */
    FgRotation rotation;      /* Xoay để đưa về hướng hiển thị overlay */
    uint32_t   flags;         /* Tổ hợp FgFrameFlags */
} FgFrameMeta;

typedef struct FgEngineCreateInfo {
    uint32_t api_version;            /* Bắt buộc = FG_ENGINE_API_VERSION */
    uint8_t  enable_validation;      /* 1 chỉ cho debug build */
    uint8_t  enable_gpu_timestamps;  /* 1 để đo ingest/flow/warp ms */
    uint8_t  reserved[6];
} FgEngineCreateInfo;

typedef struct FgEngineConfig {
    FgMode     mode;
    float      flow_scale;                 /* [0.25 .. 1.0], mặc định 0.5 */
    float      sharpness;                  /* [0.0 .. 1.0], mặc định 0.0 */
    float      scene_cut_threshold;        /* [0.05 .. 1.0], mặc định 0.35 */
    float      static_confidence_bias;     /* [0.0 .. 1.0], mặc định 0.5 */
    float      black_frame_luma_threshold; /* [0.0 .. 0.1], mặc định 0.01 */
    uint32_t   target_output_hz;           /* 60 hoặc 120 */
    uint32_t   protected_rect_count;       /* 0 .. FG_MAX_PROTECTED_RECTS */
    FgNormRect protected_rects[FG_MAX_PROTECTED_RECTS];
    uint8_t    enable_auto_bypass;         /* 1 = bật black-frame & thermal guard */
    uint8_t    reserved[7];
} FgEngineConfig;

typedef struct FgMetrics {
    uint64_t      frames_ingested;
    uint64_t      frames_presented_real;
    uint64_t      frames_presented_interp;
    uint64_t      frames_bypassed;
    uint64_t      frames_scene_cut;
    uint64_t      frames_black_held;

    float         ingest_gpu_ms;     /* live path: last frame */
    float         flow_gpu_ms;       /* live path only (offline stays 0) */
    float         warp_gpu_ms;       /* live path only (offline stays 0) */
    float         total_fg_gpu_ms;   /* live path: last frame; offline: accumulated since reset */
    float         ema_input_frame_ms;
    float         effective_flow_scale;

    int32_t       last_vulkan_result;
    FgEngineState state;
} FgMetrics;

/* ---------- Vòng đời chung (render thread cho create/destroy) ---------- */

FG_API FgStatus fg_engine_create(const FgEngineCreateInfo* info, FgEngine** out_engine);
FG_API void     fg_engine_destroy(FgEngine* engine);

/* Cấu hình mặc định an toàn */
FG_API void     fg_engine_default_config(FgEngineConfig* out_config);

/* Thread-safe: có thể gọi từ UI / Service thread */
FG_API FgStatus fg_engine_set_config(FgEngine* engine, const FgEngineConfig* config);
FG_API FgStatus fg_engine_set_thermal_level(FgEngine* engine, FgThermalLevel level);
FG_API FgStatus fg_engine_get_metrics(const FgEngine* engine, FgMetrics* out_metrics);
FG_API void     fg_engine_reset_metrics(FgEngine* engine);

/* ---------- Render loop (chỉ gọi tuần tự trên FG_RENDER_THREAD) ---------- */

/*
 * Bắt đầu hoặc kết thúc hiển thị.
 * Khi interp_t == 0.0 -> frame cũ (prev); 0.5 -> giữa; 1.0 -> frame mới (curr).
 * is_interp_frame == 0 -> present frame thật; 1 -> chạy lazy flow (nếu chưa có) + warp/blend.
 */
FG_API FgStatus fg_engine_render_tick(
    FgEngine* engine,
    int64_t   vsync_time_ns,
    float     interp_t,
    uint8_t   is_interp_frame);

#if defined(__ANDROID__)
/*
 * Gán hoặc tháo ANativeWindow* của SurfaceView overlay.
 * Truyền window == NULL trước khi SurfaceHolder.surfaceDestroyed trả về.
 */
FG_API FgStatus fg_engine_set_output_window(
    FgEngine*      engine,
    ANativeWindow* window,
    uint32_t       width,
    uint32_t       height);

/*
 * Nhập AHardwareBuffer từ ImageReader (zero-copy GPU ingest -> ring nội bộ prev/curr).
 *
 * Quyền sở hữu fence:
 *  - acquire_fence_fd: nếu >= 0, ENGINE tiếp quản quyền sở hữu và chịu trách nhiệm đóng fd
 *    (kể cả khi hàm trả lỗi). Truyền -1 nếu buffer đã sẵn sàng.
 *  - out_release_fence_fd: nếu != NULL, ENGINE trả sync_fd báo thời điểm hoàn tất đọc
 *    buffer nguồn (CALLER chịu trách nhiệm đóng fd nếu >= 0 trước khi recycle Image).
 *    Nếu == NULL, engine tự đảm bảo không còn đọc buffer trước khi trả về.
 */
FG_API FgStatus fg_engine_ingest_ahb(
    FgEngine*          engine,
    AHardwareBuffer*   buffer,
    const FgFrameMeta* meta,
    int                acquire_fence_fd,
    int*               out_release_fence_fd);
#endif /* __ANDROID__ */

/* ---------- Chế độ Offline Benchmark (Desktop / Android CLI) ---------- */
/*
 * Chạy đúng Vulkan compute pipeline của engine trên cặp ảnh RGBA8 (KHÔNG fallback CPU).
 * Phục vụ offline_bench để Agent Core tự đo GPU ms, PSNR/SSIM và kiểm tra lỗi HUD.
 */
FG_API FgStatus fg_engine_offline_interp_rgba8(
    FgEngine*      engine,
    const uint8_t* prev_rgba8,
    size_t         prev_stride_bytes,
    const uint8_t* curr_rgba8,
    size_t         curr_stride_bytes,
    uint32_t       width,
    uint32_t       height,
    float          interp_t,
    uint8_t*       out_rgba8,
    size_t         out_stride_bytes);

/* Trả chuỗi mô tả ngắn (static const, không cần free) */
FG_API const char* fg_status_to_string(FgStatus status);

#ifdef __cplusplus
}
#endif

#endif /* FG_ENGINE_H */
