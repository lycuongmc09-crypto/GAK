# Third-Party Notices

Tài liệu này liệt kê các thành phần và tài liệu tham khảo bên thứ ba mà dự án GAK — FrameGen sử dụng hoặc tham chiếu. Mã nguồn của chính dự án được phát hành theo [MIT License](LICENSE).

## 1. Thành phần được sử dụng hoặc phân phối kèm ứng dụng

### AndroidX / Jetpack

Root Gradle bật `android.useAndroidX=true`. **Ở phiên bản v0.1, hai module `android/app` và `test-scene/app` chưa khai báo dependency AndroidX nào** (chỉ dùng Android framework APIs và Kotlin stdlib). Nếu sau này thêm AndroidX (ví dụ `androidx.core`, `androidx.appcompat`, `androidx.activity`, `androidx.annotation`), các thư viện đó sẽ được phân phối theo Apache License 2.0 dưới đây và mục này cần được cập nhật phiên bản cụ thể.

- Giấy phép: **Apache License 2.0**
- Trang chủ: <https://developer.android.com/jetpack/androidx>
- Mã nguồn: <https://android.googlesource.com/platform/frameworks/support>

```text
Copyright (C) The Android Open Source Project

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    https://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
```

### Kotlin Standard Library, Kotlin Gradle Plugin và kotlinx.coroutines

Ngôn ngữ Kotlin và các thư viện chuẩn/coroutines đi kèm trong APK.

- Giấy phép: **Apache License 2.0**
- Trang chủ: <https://kotlinlang.org/>
- Mã nguồn: <https://github.com/JetBrains/kotlin>

```text
Copyright 2010-2026 JetBrains s.r.o. and Kotlin Programming Language contributors.

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    https://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
```

### Android framework APIs

Ứng dụng dùng các API công khai của hệ điều hành Android (`MediaProjection`, `ImageReader`, `SurfaceControl`, `AccessibilityService`, `HardwareBuffer`, `Choreographer`, `PowerManager`, ...). Các API này là một phần của nền tảng Android trên thiết bị, không được phân phối lại trong kho mã nguồn này.

## 2. Công cụ build (không phân phối kèm sản phẩm)

Các công cụ sau chỉ được dùng trong quá trình phát triển/build, không nằm trong APK phát hành:

| Công cụ | Giấy phép |
|---|---|
| Gradle | Apache License 2.0 |
| Android Gradle Plugin (AGP) | Apache License 2.0 |
| CMake | BSD 3-Clause |
| Ninja | Apache License 2.0 |
| Vulkan-Headers | Apache License 2.0 |
| glslc / shaderc | Apache License 2.0 |
| GitHub Actions (`actions/*`, `gradle/actions/*`, `android-actions/*`, `softprops/action-gh-release`) | MIT |

Giấy phép cụ thể của từng phiên bản công cụ nằm trong kho tương ứng của nhà phát hành. Các thư viện runtime bổ sung (nếu được thêm vào Gradle dependencies sau này) phải được ghi bổ sung vào tài liệu này trước khi phát hành.

## 3. Tài liệu tham khảo lý thuyết — FidelityFX SDK (AMD, MIT)

Dự án chỉ **tham khảo ở mức ý tưởng thuật toán** từ tài liệu/công bố của AMD FidelityFX SDK, cụ thể là:

- cấu trúc tháp luma (luma pyramid) phục vụ ước lượng chuyển động;
- ý tưởng block matching coarse-to-fine cho optical flow;
- khái niệm sharpening nhẹ kiểu RCAS-lite (mặc định tắt ở v0.1).

**Không có mã nguồn, shader, thư viện hay binary nào của FidelityFX SDK được sao chép, biên dịch lại hoặc nhúng vào dự án này.** Toàn bộ shader GLSL/SPIR-V và mã C++ trong `core/` được viết mới theo nguyên tắc clean-room từ đặc tả trong `docs/ARCHITECTURE.md`.

- Dự án gốc: <https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK>
- Giấy phép: MIT

```text
MIT License

Copyright (c) 2023 Advanced Micro Devices, Inc.

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

## 4. Không nhúng binary bên thứ ba

- Không có `Lossless.dll`, DLL/EXE/APK/SO bên thứ ba, models, preset, hay tài nguyên có bản quyền nào được đóng gói trong kho hoặc APK.
- Không dịch ngược, không trích xuất mã hoặc tài nguyên từ ứng dụng bên thứ ba.
- Framegen không dùng mã nguồn GPL/AGPL.
- Các script trong `bench/` chỉ gọi công cụ có sẵn trên máy phát triển (`adb`, Perfetto, `sha256sum`, ...) và không phân phối lại các công cụ đó.

## 5. Ghi chú cập nhật

Khi thêm dependency hoặc tài nguyên bên thứ ba mới vào bất kỳ module nào, hãy cập nhật tài liệu này (tên, phiên bản, giấy phép, cách phân phối) trong cùng thay đổi.
