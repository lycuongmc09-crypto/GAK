# Chính sách quyền riêng tư — FrameGen (v0.1)

Cập nhật lần cuối: 2026-12-28

## Tóm tắt

**FrameGen không thu thập, không lưu trữ và không truyền đi dữ liệu cá nhân hay dữ liệu sử dụng nào.** Ứng dụng được thiết kế để hoạt động hoàn toàn cục bộ trên thiết bị và không yêu cầu quyền truy cập mạng (`INTERNET`) trong phiên bản v0.1. Ứng dụng `test-scene` đi kèm cũng không có quyền `INTERNET`.

## 1. Dữ liệu được xử lý trên thiết bị

| Dữ liệu | Mục đích | Xử lý | Lưu trữ / truyền đi |
|---|---|---|---|
| Khung hình màn hình của ứng dụng được chọn | Nội suy khung hình 2× | `MediaProjection` → `ImageReader` → `AHardwareBuffer` → GPU (Vulkan) → overlay | Chỉ trong bộ nhớ GPU/RAM tạm thời; không ghi ra tệp, không upload |
| Cấu hình người dùng (chế độ, `flowScale`, `sharpness`, ...) | Điều khiển engine | Lưu cục bộ trong bộ nhớ ứng dụng (SharedPreferences nếu có) | Chỉ trên thiết bị |
| Metrics hiệu năng (FPS, GPU ms, số frame) | Hiển thị Debug HUD | Tính trong bộ nhớ | Không lưu vĩnh viễn, không truyền đi |

Khung hình được chụp chỉ để hiển thị lại qua overlay trên chính màn hình của bạn. FrameGen không phân tích nội dung hình ảnh cho mục đích quảng cáo, nhận dạng hay thống kê, và không ghi lại video màn hình.

## 2. Quyền truy cập và mục đích

- **MediaProjection (chụp màn hình):** do người dùng chủ động cấp ở từng phiên để lấy khung hình làm đầu vào nội suy. Trên Android 14+ người dùng có thể giới hạn chụp một ứng dụng (single-app); trên Android 13, MediaProjection hoạt động theo cơ chế tiêu chuẩn của hệ điều hành.
- **Dịch vụ Accessibility (hiển thị overlay):** chỉ dùng để tạo và quản lý cửa sổ overlay `TYPE_ACCESSIBILITY_OVERLAY` xuyên chạm. Dịch vụ này được thiết kế **không** đọc cây giao diện, không ghi nhật ký phím bấm, không thu thập nội dung màn hình hay dữ liệu của ứng dụng khác. Người dùng có thể tắt trong Cài đặt → Accessibility bất cứ lúc nào.
- **SYSTEM_ALERT_WINDOW (hiển thị trên ứng dụng khác):** dùng cho overlay và lớp dự phòng `AppOverlayHost` (`TYPE_APPLICATION_OVERLAY`); không dùng để đọc nội dung ứng dụng khác.
- **Foreground service (loại `mediaProjection`):** duy trì phiên chụp và overlay khi chuyển ứng dụng; có thông báo thường trực để bạn biết khi nó đang chạy và có thể dừng ngay.
- **Thông báo:** hiển thị thông báo của foreground service (bắt buộc từ Android 13+ đối với dịch vụ nền).

Ứng dụng không yêu cầu quyền truy cập vị trí, danh bạ, ảnh, tệp, micro, camera, tài khoản, hay mạng.

## 3. Không có bên thứ ba nhận dữ liệu

- Không có SDK quảng cáo, analytics, crash reporting, attribution hay mạng xã hội.
- Không có tài khoản người dùng, không có máy chủ của dự án.
- APK được cài thủ công (sideload) và không tự động kiểm tra cập nhật trực tuyến.

## 4. Ngoại lệ vận hành: GitHub Actions & GitHub Releases

Khi bạn tải mã nguồn hoặc APK thông qua GitHub, việc đó do GitHub xử lý theo chính sách riêng của GitHub. Trong quá trình build trên GitHub Actions, các tệp sau được tạo và lưu trên hạ tầng GitHub (artifact có thời hạn lưu 14 ngày):

- APK debug của `android/app` và `test-scene/app`, cùng tệp `apk-sha256.txt`;
- binary `offline_bench` dựng trên Linux và log build/test (`ctest.log`, `bench-help.log`).

Các tệp trên chỉ là sản phẩm build/CI, không chứa dữ liệu người dùng từ thiết bị.

## 5. Script benchmark trên PC

Các script trong `bench/` chạy trên máy tính của bạn (PC) thông qua `adb`, Perfetto hoặc công cụ hệ thống. Chúng đọc log/telemetry từ thiết bị kết nối (SurfaceFlinger, logcat, pin, nhiệt độ, FPS) và ghi kết quả ra tệp trên PC. Dự án không gửi các tệp này lên máy chủ nào; nếu bạn chia sẻ công khai, hãy tự kiểm tra thông tin thiết bị trong log.

## 6. Xoá dữ liệu

Gỡ cài đặt ứng dụng (`Cài đặt → Ứng dụng → FrameGen → Gỡ`) sẽ xoá toàn bộ cấu hình cục bộ. Không có dữ liệu nào khác cần xoá trên máy chủ vì dự án không có máy chủ.

## 7. Thay đổi chính sách

Nếu một phiên bản tương lai thêm quyền hoặc thành phần mạng, tài liệu này sẽ được cập nhật trước khi phát hành, kèm giải thích rõ mục đích và dữ liệu liên quan. Bản v0.1 chỉ là công cụ cục bộ, offline.

## 8. Liên hệ

Câu hỏi về quyền riêng tư: mở issue trên kho GitHub của dự án (không đính kèm log có dữ liệu cá nhân).
