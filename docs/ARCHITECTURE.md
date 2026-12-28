# ARCHITECTURE.md — Android Frame Generation (v0.1 Contract)

> **Quy tắc bất biến:** File này và `/core/include/fg_engine.h` là hợp đồng chung giữa các module. Không agent nào được tự ý thay đổi C ABI, luồng sở hữu buffer, hoặc thread model nếu chưa có duyệt từ chủ dự án.

## 1. Mục tiêu & Ràng buộc v0.1
- **Nền tảng mục tiêu:** Android 14+ (API 34+), `arm64-v8a`, ưu tiên Adreno 7xx+ (kiến trúc mở rộng cho Mali sau v0.1).
- **Chế độ v0.1:** `2×` cố định. Cổng chính: `30 → 60 FPS` (ngân sách `16.67 ms`). `60 → 120 FPS` (`8.33 ms`) là mục tiêu G5.
- **Định hướng phát hành:** Sideload cá nhân / nghiên cứu (chưa hướng tới Play Store). Không can thiệp memory/file của game.
- **Nguyên tắc giấy phép:** Clean-room. Không dịch ngược app bên thứ ba, không nhúng binary ngoài (`Lossless.dll`), không copy mã GPL. Shader viết bằng GLSL/SPIR-V từ đầu; chỉ tham khảo thuật toán tháp luma + block matching (MIT FidelityFX SDK nếu dùng ý tưởng, giữ notice MIT).

## 2. Sơ đồ luồng dữ liệu & Quyền sở hữu

```text
Game / TestScene
   │
   ▼
CaptureSource (Kotlin / Android)
  ├── SingleAppMediaProjectionSource (MẶC ĐỊNH — Android 14+ app capture, loại trừ overlay)
  └── ShizukuLayerSource (TÙY CHỌN — interface sẵn, tắt mặc định ở v0.1)
   │  ImageReader (GPU_SAMPLED_IMAGE, maxImages = 3, KHÔNG đọc CPU)
   │  AHardwareBuffer + sync fence fd + FgFrameMeta
   ▼
FgEngine (C++20 / Vulkan 1.1+ — SỞ HỮU DUY NHẤT VkDevice & Swapchain)
  ├── [Ingest Pass] AHardwareBuffer -> internal ring (prev, curr) + luma mip0
  │     • Xử lý rotation, crop, sRGB/UNORM, YUV (nếu có) tại đây.
  │     • Trả release_fence_fd để ImageReader tái sử dụng slot an toàn, không tearing.
  │     • Black-frame guard: nếu frame đen bất thường & còn frame cũ hợp lệ -> giữ frame cũ.
  ├── [Lazy Flow Pass] Chỉ chạy khi render_tick yêu cầu frame nội suy (tiết kiệm 0 ms khi bypass).
  │     • Luma pyramid + scene-cut detection + coarse-to-fine block matching (FP16).
  │     • Mặc định flowScale = 0.5 (clamp 0.25..1.0).
  ├── [Warp / Blend / Present Pass]
  │     • BLEND_2X: trộn 50% (phục vụ G2 kiểm nhịp).
  │     • FLOW_2X: warp thuận/nghịch + static/HUD confidence mask + disocclusion fallback.
  │     • Optional RCAS-lite sharpen (mặc định tắt ở v0.1).
  └── Present trực tiếp lên ANativeWindow* (SurfaceView của OverlayHost) qua VkSwapchainKHR.
        • Queue depth hiệu dụng = 1 (ưu tiên độ trễ thấp, FIFO/MAILBOX tùy hỗ trợ).
```

### Tại sao Vulkan Swapchain nằm trong `core`?
1. Tránh tạo 2 Vulkan context / đồng bộ chéo giữa Kotlin/GL/Canvas và native C++.
2. Trên Adreno/Mali không gọi `vkGetMemoryFdKHR` cho `AHardwareBuffer` (dễ lỗi driver); đi thẳng qua `VK_ANDROID_external_memory_android_hardware_buffer`.
3. `Ingest Pass` copy + tạo `luma_mip0` trong 1 lượt GPU vào ring nội bộ giúp tái sử dụng `ImageReader` ngay mà không bị ghi đè dữ liệu đang đọc.

## 3. Phân lớp Android (`OverlayHost` & `Pacer` & `Thermal`)
- **OverlayHost (interface):**
  - `AccessibilityOverlayHost` (`TYPE_ACCESSIBILITY_OVERLAY`, alpha = `1.0`, xuyên chạm `FLAG_NOT_TOUCHABLE` không bị Android 12+ untrusted touch filter chặn).
  - `AppOverlayHost` (dự phòng thử nghiệm `TYPE_APPLICATION_OVERLAY` + `TOUCHABLE_INSETS_REGION`).
- **Pacer (`Choreographer` trên Render Thread):**
  - Đo `EMA` khoảng cách timestamp thực tế từ `CaptureSource` (loại bỏ outlier).
  - Quyết định nhịp `REAL` (`is_interp_frame = 0`) vs `INTERP` (`is_interp_frame = 1`).
  - Auto-bypass nếu: game đã ≥ target FPS, FPS gốc quá thấp/loạn nhịp, người dùng kéo notification shade / mở bàn phím, hoặc trạng thái quá nhiệt `CRITICAL`.
- **Thermal Controller (ADPF):**
  - Poll `PowerManager.getThermalHeadroom()` tối đa **1 lần / 10 giây** (gọi dày hơn dễ trả `NaN`); fallback `getCurrentThermalStatus()`.
  - Ánh xạ sang `FgThermalLevel`:
    - `NONE / LIGHT`: giữ `flowScale` người dùng chọn.
    - `MODERATE`: tự hạ `flowScale` tối đa `0.50`, tắt sharpen.
    - `SEVERE`: tự hạ `flowScale` tối đa `0.35`, tắt sharpen.
    - `CRITICAL`: cưỡng bức bypass (`PASSTHROUGH`), chờ nguội mới bật lại (hysteresis).

## 4. Thread Model (Khóa cứng)
| Thread | Nhiệm vụ | Quy tắc đồng bộ |
|---|---|---|
| `Main / UI` | Giao diện, Service lifecycle, cấp quyền | Chỉ gọi `fg_engine_set_config`, `fg_engine_set_thermal_level`, `fg_engine_get_metrics`. |
| `Capture Callback` | Nhận `OnImageAvailable`, lấy `Image`, `AHardwareBuffer`, `fence_fd` | Đẩy sang `FG_RENDER_THREAD` (không giữ quá 1 frame pending — drop frame cũ nhất để giảm lag). |
| `FG_RENDER_THREAD` | Sở hữu `Choreographer`, gọi `ingest`, `render_tick`, `set_output_window`, `destroy` | Tuần tự 100%, không cần lock nội bộ cho Vulkan command buffer. `surfaceDestroyed` phải chờ block cho tới khi `set_output_window(nullptr)` hoàn tất. |

## 5. Cấu trúc thư mục repo
```text
/docs/ARCHITECTURE.md
/core/
  ├── CMakeLists.txt
  ├── include/fg_engine.h
  ├── src/
  ├── shaders/                 # GLSL -> SPIR-V compile-time qua glslc
  └── tools/offline_bench/     # CLI headless chạy Vulkan trên cặp ảnh PNG/raw
/android/
  └── app/src/main/java/dev/gak/framegen/
      ├── capture/             # CaptureSource, SingleAppMediaProjectionSource
      ├── overlay/             # OverlayHost, AccessibilityOverlayHost, AppOverlayHost
      ├── engine/              # NativeBridge (JNI), Pacer, ThermalController
      ├── service/             # FgForegroundService (mediaProjection)
      └── ui/                  # Màn điều khiển tối giản + Debug HUD
/test-scene/                   # App 3D test chuẩn (khóa 30/60 FPS, HUD tĩnh, nút cắt cảnh)
/bench/                        # Script adb, Perfetto, SurfaceFlinger latency, log pin/nhiệt
```

## 6. Tiêu chí nghiệm thu theo Giai đoạn (Go/No-Go)
- **G0 (Setup):** Repo build sạch trên máy dev; `test-scene` chạy khóa 30 FPS & 60 FPS ổn định trên máy test.
- **G1 (Pass-through):** `PASSTHROUGH` 60 FPS đều trong 10 phút; **0% self-capture**; chạm xuyên 100% ở alpha 1.0; không leak `AHardwareBuffer` / memory fd.
- **G2 (Blend 2×):** `BLEND_2X` biến `30 → 60 FPS` nhịp đều (đo `dumpsys SurfaceFlinger --latency` / Perfetto); không sập khi game dao động 26–32 FPS.
- **G3 (Optical Flow 2×):** Đạt trên `offline_bench` trước (PSNR/SSIM > alpha blend). Trên máy thật ở `flowScale = 0.5`: `total_fg_gpu_ms < 4.0 ms`.
- **G4 (Ổn định 20 phút):** Chơi game offline/emulator 20 phút liên tục không crash, scene-cut sạch, không chớp đen, chữ/HUD ít méo vỡ, thermal scaling hoạt động đúng.
- **G5 (Mở rộng):** Đánh giá `60 → 120 FPS`, RCAS-lite, vùng bảo vệ HUD thủ công, mở rộng Mali.

## 7. An toàn & Giới hạn
- Không hứa hẹn "chống ban" với game online có anti-cheat.
- Mặc định hướng dẫn kiểm thử trên `test-scene`, game offline hoặc emulator.
