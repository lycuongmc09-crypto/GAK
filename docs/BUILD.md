# BUILD.md — Build & CI

Tài liệu ngắn về cách dự án được build. Mọi build Android/native chính thức chạy trên **GitHub Actions (`ubuntu-latest`)**; không bắt buộc cài Android SDK/NDK/Gradle trên máy cá nhân.

## 1. Workflow

Tệp: [`.github/workflows/build.yml`](../.github/workflows/build.yml)

- **Trigger:** push lên `main`, mọi `pull_request`, `workflow_dispatch`, push tag `v*`.
- **Quyền:** mặc định `contents: read`; riêng job `release` có `contents: write`.
- **Concurrency:** `cancel-in-progress: true` theo workflow + ref (push mới lên cùng ref sẽ huỷ run cũ).
- Không cần secret thủ công; `GITHUB_TOKEN` do Actions cấp tự động.

### Job `native` (Linux)

Công cụ cài qua apt: `build-essential`, `cmake`, `ninja-build`, `libvulkan-dev`; `glslc` được cài nếu apt có (`|| true`) và đường dẫn được in ra log.

```bash
cmake -S core -B core/build-desktop \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DFG_BUILD_OFFLINE_BENCH=ON \
  -DFG_BUILD_TESTS=ON
cmake --build core/build-desktop --parallel "$(nproc)"
ctest --test-dir core/build-desktop --output-on-failure
```

Build desktop không yêu cầu `xcb`/X11 (phần cửa sổ desktop được guard riêng). Sau đó workflow tự tìm binary `offline_bench` trong `core/build-desktop/`, chạy `offline_bench --help` để smoke test, rồi upload artifact **`native-core-linux`** gồm binary `offline_bench` và log `ctest.log`, `bench-help.log` (kể cả khi job fail, để debug). Thư mục `core/build-desktop/` đã nằm trong `.gitignore`.

### Job `android`

- JDK: Temurin 17 (`actions/setup-java@v4`)
- Android SDK: `android-actions/setup-android@v3`
- SDK packages:

  ```text
  platforms;android-35
  build-tools;35.0.0
  ndk;27.0.12077973
  cmake;3.22.1
  ```

- NDK env: `ANDROID_NDK_HOME=$ANDROID_SDK_ROOT/ndk/27.0.12077973` (cùng `ANDROID_NDK_ROOT`, `ANDROID_HOME`) được ghi vào `$GITHUB_ENV` cho mọi bước sau.
- Gradle: `gradle/actions/setup-gradle@v4` với `gradle-version: 8.9`.
- Build:

  ```bash
  gradle :android:app:assembleDebug :test-scene:app:assembleDebug --stacktrace
  gradle :android:app:testDebugUnitTest :test-scene:app:testDebugUnitTest --stacktrace || true
  ```

  Unit test là tùy chọn: không có test hoặc test fail không làm fail job (APK vẫn được phát hành); lỗi build APK mới làm fail job.
- Checksum: `sha256sum` các APK được in ra log và lưu `apk-sha256.txt`.
- Artifacts (giữ 14 ngày):
  - **`framegen-debug-apk`** — `android/app/build/outputs/apk/debug/*.apk` + `apk-sha256.txt`
  - **`testscene-debug-apk`** — `test-scene/app/build/outputs/apk/debug/*.apk`

### Job `release` (chỉ với tag `v*`)

Chạy sau khi `android` thành công, cần `contents: write`. Tải hai artifact APK, đổi tên và tạo GitHub Release:

- `FrameGen-<tag>-debug.apk`
- `TestScene-<tag>-debug.apk`
- `SHA256SUMS-<tag>.txt`

Ví dụ phát hành:

```bash
git tag v0.1.0-alpha.1
git push origin v0.1.0-alpha.1
```

Sau khi workflow xong, tải APK từ tab **Releases** hoặc **Actions → run tương ứng → Artifacts**.

## 2. Cấu hình Gradle

- Root `settings.gradle.kts`: `pluginManagement` (google, mavenCentral, gradlePluginPortal), `dependencyResolutionManagement` (google, mavenCentral; `FAIL_ON_PROJECT_REPOS`), include `:android:app`, `:test-scene:app`.
- Root `build.gradle.kts`: khai báo plugin `com.android.application` **8.7.3**, `org.jetbrains.kotlin.android` **2.0.21** (`apply false`).
- `gradle.properties`: `android.useAndroidX=true`, `org.gradle.jvmargs=-Xmx3g`, `android.nonTransitiveRClass=true`, `kotlin.code.style=official`.
- Không có Gradle wrapper trong repo; CI dùng Gradle 8.9 do `setup-gradle` cung cấp.

Module `android/app` và `test-scene/app` tự khai báo `compileSdk = 35`, `minSdk = 33` (Android 13+, thiết bị tham chiếu Samsung S20+), `targetSdk = 35`, riêng `android/app` đặt `ndkVersion = "27.0.12077973"` và chỉ build `arm64-v8a`. Nếu đổi phiên bản NDK/compileSdk, cập nhật đồng thời `build.gradle.kts` của module và các biến `NDK_VERSION`/`CMAKE_VERSION` trong workflow.

## 3. Chạy cục bộ (tùy chọn)

Máy dev chỉ cần CMake ≥ 3.22, trình biên dịch C++17, `glslc` và Vulkan SDK/driver (không cần `xcb`/X11) nếu muốn build/chạy `core` + `offline_bench`:

```bash
cmake -S core -B core/build-desktop -DCMAKE_BUILD_TYPE=RelWithDebInfo -DFG_BUILD_OFFLINE_BENCH=ON -DFG_BUILD_TESTS=ON
cmake --build core/build-desktop --parallel
ctest --test-dir core/build-desktop --output-on-failure
./core/build-desktop/offline_bench --help   # hoặc đường dẫn binary do CMake tạo
```

Muốn build APK cục bộ cần JDK 17, Android SDK (platform 35, build-tools 35.0.0, NDK 27.0.12077973, CMake 3.22.1) và Gradle 8.9; nếu thiếu, hãy đẩy lên GitHub Actions.

## 4. Xử lý sự cố nhanh

| Triệu chứng | Kiểm tra |
|---|---|
| `SDK location not found` | `ANDROID_HOME` / `ANDROID_SDK_ROOT` đã được `setup-android` đặt; bước "Export Android NDK environment" phải chạy trước bước Gradle |
| NDK/CMake không tìm thấy | `sdkmanager --install` đúng `ndk;27.0.12077973`, `cmake;3.22.1`; module dùng đúng `ndkVersion` |
| `glslc: not found` khi build core | Xem log bước "Install native toolchain"; cài `glslc` qua apt hoặc để CMake dùng shader precompiled nếu có |
| `offline_bench binary was not found` | Xem cây `core/build-desktop/` được in trong log; kiểm tra target CMake của `core` có bật `FG_BUILD_OFFLINE_BENCH` |
| Release không chạy | Chỉ chạy với tag bắt đầu bằng `v` và khi job `android` thành công; kiểm tra quyền `contents: write` |
| Artifact hết hạn | Artifact giữ 14 ngày; tải lại từ Release hoặc chạy lại workflow |
