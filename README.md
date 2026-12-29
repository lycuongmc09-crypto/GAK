# GAK — Android Frame Generation (FrameGen)

**Clean-room 2× frame generation cho Android 13+.** FrameGen nhận luồng khung hình qua `MediaProjection` (single-app trên Android 14+, cơ chế tiêu chuẩn trên Android 13), nội suy thêm khung hình ở giữa bằng GPU (Vulkan) và hiển thị lên một lớp overlay trong suốt, xuyên chạm — biến 30 FPS thành 60 FPS mà không đụng vào bộ nhớ hay tệp của ứng dụng/game.

> Đây là dự án nghiên cứu cá nhân, phát hành dưới dạng **APK debug sideload**. Không hứa hẹn tương thích với game online có anti-cheat — xem phần [Miễn trừ & an toàn](#miễn-trừ--an-toàn).

## Tổng quan

- **Nền tảng:** Android 13+ (API 33+), `arm64-v8a`, Vulkan 1.1+.
- **Thiết bị tham chiếu:** Samsung Galaxy S20+ (Snapdragon 865 / Adreno 650, Android 13, Vulkan 1.1).
- **GPU ưu tiên:** Adreno 7xx+ (mở rộng Mali dự kiến sau v0.1).
- **Chế độ v0.1:** `2×` cố định. Cổng chính `30 → 60 FPS` (ngân sách `16.67 ms`); `60 → 120 FPS` nằm ở mục tiêu G5.
- **Clean-room:** không dịch ngược ứng dụng bên thứ ba, không nhúng binary ngoài (`Lossless.dll` hay tương tự), shader GLSL/SPIR-V viết từ đầu.
- **Cục bộ:** không có quyền `INTERNET`, không thu thập dữ liệu, hoạt động offline vô thời hạn.

## Kiến trúc

Chi tiết đầy đủ nằm trong [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md) và ABI C trong [`core/include/fg_engine.h`](core/include/fg_engine.h). Tóm tắt luồng dữ liệu:

```text
Game / TestScene
   │
   ▼
CaptureSource (Kotlin)
  ├── SingleAppMediaProjectionSource (mặc định; single-app từ Android 14+)
  └── ShizukuLayerSource (tùy chọn, tắt mặc định ở v0.1)
   │  ImageReader (GPU_SAMPLED_IMAGE) → AHardwareBuffer + sync fence + FgFrameMeta
   ▼
FgEngine (C++20 / Vulkan 1.1+, sở hữu duy nhất VkDevice & Swapchain)
  ├── Ingest Pass      : AHardwareBuffer → ring nội bộ (prev, curr) + luma mip0
  ├── Lazy Flow Pass   : luma pyramid, scene-cut, block matching (chỉ chạy khi cần)
  └── Warp/Blend/Present: PASSTHROUGH | BLEND_2X | FLOW_2X → ANativeWindow* overlay
   │
   ▼
OverlayHost (AccessibilityOverlayHost, xuyên chạm, alpha = 1.0)
```

Các lớp Android:

- **CaptureSource** — nhận khung hình qua `MediaProjection` (trên Android 14+ có thể giới hạn chụp một ứng dụng; trên Android 13 dùng MediaProjection tiêu chuẩn), không đọc CPU; buffer được chuyển qua `AHardwareBuffer` kèm fence.
- **OverlayHost** — `SurfaceView` của overlay; `AccessibilityOverlayHost` (`TYPE_ACCESSIBILITY_OVERLAY`) là mặc định để chạm xuyên ổn định trên Android 12+.
- **Pacer** — chạy trên `Choreographer` của render thread, quyết định nhịp frame thật / frame nội suy và tự bypass khi game đã đủ FPS, FPS dao động mạnh, có bàn phím/notification shade, hoặc quá nhiệt.
- **Thermal Controller** — đọc `PowerManager.getThermalHeadroom()` tối đa 1 lần / 10 giây, tự hạ `flowScale` hoặc bypass khi thiết bị nóng.
- **Thread model:** `Main/UI` chỉ cấu hình và đọc metrics; `Capture Callback` đẩy sang `FG_RENDER_THREAD`; `FG_RENDER_THREAD` là nơi duy nhất gọi `ingest`, `render_tick`, `set_output_window`, `destroy`.

### Cấu trúc thư mục

```text
core/         Engine C++20/Vulkan, C ABI (include/fg_engine.h), shader GLSL, offline_bench
android/app/  Ứng dụng FrameGen: capture, overlay, service, UI điều khiển + Debug HUD
test-scene/   Ứng dụng test 3D: khóa 30/60 FPS, HUD tĩnh, nút cắt cảnh
bench/        Script adb / Perfetto / đo độ trễ, pin, nhiệt (chạy trên PC)
docs/         ARCHITECTURE.md, BUILD.md
```

## Bảng trạng thái G0..G4

| Cổng | Mục tiêu nghiệm thu | Trạng thái |
|---|---|---|
| **G0 — Setup** | Repo build sạch trên CI; `test-scene` chạy ổn định ở 30 FPS và 60 FPS trên máy test | Mã nguồn và cấu hình CI đang được dựng; APK debug được build bởi GitHub Actions |
| **G1 — Pass-through** | `PASSTHROUGH` 60 FPS đều trong 10 phút; 0% self-capture; chạm xuyên 100% ở alpha 1.0; không rò rỉ `AHardwareBuffer` / memory fd | Chưa nghiệm thu trên thiết bị thật |
| **G2 — Blend 2×** | `BLEND_2X` đưa 30 → 60 FPS nhịp đều (SurfaceFlinger/Perfetto); không sập khi game dao động 26–32 FPS | Chưa nghiệm thu trên thiết bị thật |
| **G3 — Optical Flow 2×** | `offline_bench`: PSNR/SSIM cao hơn alpha blend; trên máy thật với `flowScale = 0.5`: `total_fg_gpu_ms < 4.0 ms` | Chưa nghiệm thu trên thiết bị thật |
| **G4 — Ổn định 20 phút** | Chơi game offline/emulator 20 phút liên tục không crash, scene-cut sạch, không chớp đen, chữ/HUD ít vỡ, thermal scaling đúng | Chưa nghiệm thu trên thiết bị thật |

G5 (mở rộng: `60 → 120 FPS`, RCAS-lite, vùng bảo vệ HUD thủ công, Mali) chưa nằm trong phạm vi v0.1.

## Build trên GitHub Actions

Không cần cài Android SDK/NDK/Gradle trên máy cá nhân — toàn bộ build chạy trên `ubuntu-latest` qua workflow [`.github/workflows/build.yml`](.github/workflows/build.yml).

- **Kích hoạt:** push lên `main`, mọi `pull_request`, `workflow_dispatch`, hoặc push tag `v*`.
- **Job `native`:** cài `build-essential`, `cmake`, `ninja-build`, `libvulkan-dev` (và `glslc` nếu có trong apt), cấu hình `cmake -S core -B core/build-desktop -DFG_BUILD_OFFLINE_BENCH=ON -DFG_BUILD_TESTS=ON`, build, chạy `ctest`, smoke test `offline_bench --help`, upload artifact `native-core-linux` (binary `offline_bench` + log test).
- **Job `android`:** cài JDK 17 (Temurin), Android SDK, `platforms;android-35`, `build-tools;35.0.0`, `ndk;27.0.12077973`, `cmake;3.22.1`, Gradle 8.9; build `:android:app:assembleDebug` và `:test-scene:app:assembleDebug`; chạy unit test (tùy chọn, không làm fail build); in `sha256sum` của APK; upload artifact `framegen-debug-apk` và `testscene-debug-apk`.
- **Job `emulator-smoke`:** chạy emulator Android `x86_64` (API 33 và 34, GPU SwiftShader) trên runner GitHub Actions, cài cả 2 APK (bản FrameGen debug nay gồm cả ABI `x86_64` để emulator tải `.so` native), mở TestScene và FrameGen, kiểm tra tiến trình còn sống và logcat không có crash; ảnh chụp màn hình + logcat được upload thành artifact `emulator-smoke-api<level>`. Giới hạn: hộp thoại xác nhận MediaProjection vẫn cần người dùng bấm nên luồng capture chưa tự động hóa được trong job này — phần đó nghiệm thu trên máy thật bằng `bench/`.
- **Job `release`:** chỉ chạy khi push tag `v*` (ví dụ `v0.1.0-alpha.1`), sau khi job `android` thành công. Tạo GitHub Release kèm các tệp đã đổi tên:
  - `FrameGen-<tag>-debug.apk`
  - `TestScene-<tag>-debug.apk`
  - `SHA256SUMS-<tag>.txt`

Hướng dẫn chi tiết và xử lý sự cố: [`docs/BUILD.md`](docs/BUILD.md).

## Tải APK

1. **Từ GitHub Actions (bản build mới nhất, kể cả chưa gắn tag):** mở tab **Actions** → chọn lần chạy workflow **Build & Release** → mục **Artifacts** → tải `framegen-debug-apk` và `testscene-debug-apk`. Artifact được giữ 14 ngày.
2. **Từ GitHub Releases (bản gắn tag):** mở tab **Releases** → chọn tag `v*` → tải `FrameGen-<tag>-debug.apk` và `TestScene-<tag>-debug.apk`.
3. **Kiểm tra toàn vẹn (khuyến nghị):**

   ```bash
   sha256sum -c SHA256SUMS-<tag>.txt
   ```

4. **Cài đặt lên máy qua ADB:**

   ```bash
   adb install -r FrameGen-<tag>-debug.apk
   adb install -r TestScene-<tag>-debug.apk
   ```

APK là bản **debug** (ký bằng debug keystore của CI), dùng cho sideload cá nhân và nghiên cứu, không dùng để phát hành công khai trên Play Store.

## Cách dùng TestScene

`test-scene` là ứng dụng 3D chuẩn để kiểm chứng FrameGen mà không cần game bên thứ ba:

1. Cài và mở **TestScene**.
2. Chọn chế độ khóa **30 FPS** hoặc **60 FPS** để tạo nhịp khung hình ổn định.
3. Dùng các nút **cắt cảnh** và **HUD tĩnh** (trên màn hình) để thử thách thuật toán: scene-cut phải sạch, chữ/HUD phải giữ nét, không nháy đen.
4. Mở **FrameGen**, cấp quyền chụp một ứng dụng (chọn TestScene), bật dịch vụ overlay accessibility và chọn chế độ (`PASSTHROUGH`, `BLEND_2X`, `FLOW_2X`) theo hướng dẫn trong ứng dụng.
5. Quan sát Debug HUD / metrics của FrameGen và so sánh độ mượt trước – sau; với các cổng G2–G4, dùng thêm script trong `bench/` để đo bằng SurfaceFlinger/Perfetto.

Ghi chú: Android 13+ yêu cầu xác nhận MediaProjection ở từng phiên. Chế độ single-app chỉ có từ Android 14+; trên Android 13 (như S20+) MediaProjection dùng cơ chế tiêu chuẩn của hệ thống.

## Miễn trừ & an toàn

- **Không can thiệp game:** FrameGen chỉ đọc khung hình đã hiển thị qua `MediaProjection` và vẽ overlay; không đọc/ghi bộ nhớ, không sửa tệp, không tiêm mã vào tiến trình khác.
- **Không hứa hẹn "chống ban":** dự án không tuyên bố tương thích hay an toàn với bất kỳ hệ thống anti-cheat nào. Chỉ kiểm thử trên `test-scene`, game offline hoặc emulator. Dùng với game online có anti-cheat là tự chịu rủi ro về tài khoản.
- **Không vượt DRM / `FLAG_SECURE`:** nội dung bị hệ thống chặn chụp màn hình sẽ không được xử lý; engine có cơ chế giữ khung hình cũ hoặc bypass khi gặp khung đen bất thường.
- **Nhiệt độ & pin:** nội suy 2× tốn GPU. Thiết bị có thể nóng hơn và tụt pin nhanh hơn; hãy theo dõi và tắt overlay khi không cần. Thermal Controller sẽ tự hạ `flowScale` hoặc bypass khi quá nhiệt.
- **Dự án độc lập:** không liên kết, không được tài trợ bởi AMD, Google, Qualcomm hay bất kỳ nhà sản xuất thiết bị nào.

## Giấy phép & tài liệu

- Giấy phép: [MIT](LICENSE) © 2026 GAK.
- [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) — AndroidX, Kotlin, tham chiếu lý thuyết FidelityFX SDK và ghi chú không nhúng binary bên thứ ba.
- [PRIVACY.md](PRIVACY.md) — không thu thập, không truyền dữ liệu; không quyền `INTERNET`.
- [FAQ.md](FAQ.md) — overlay accessibility, single-app capture, không giới hạn 24h/DRM.
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) — hợp đồng kỹ thuật v0.1.
- [docs/BUILD.md](docs/BUILD.md) — build trên GitHub Actions và chạy native/bench.
