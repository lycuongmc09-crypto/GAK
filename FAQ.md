# FAQ — GAK FrameGen

## Tại sao lại dùng accessibility overlay?

Overlay được vẽ bằng `TYPE_ACCESSIBILITY_OVERLAY` với `alpha = 1.0` và cờ `FLAG_NOT_TOUCHABLE`. Trên Android 12+, lớp overlay ứng dụng (`TYPE_APPLICATION_OVERLAY`) có thể bị **untrusted touch filter** chặn hoặc làm lệch/mất thao tác chạm khi alpha thấp, còn accessibility overlay là lớp tin cậy cho phép chạm xuyên xuống ứng dụng bên dưới một cách ổn định.

Dịch vụ accessibility ở đây **chỉ** dùng để tạo cửa sổ vẽ. Nó không đọc nội dung màn hình, không đọc cây giao diện, không ghi phím bấm và không thu thập dữ liệu. Có một lớp dự phòng `AppOverlayHost` (`TYPE_APPLICATION_OVERLAY` + `TOUCHABLE_INSETS_REGION`) để thử nghiệm, nhưng mặc định v0.1 dùng `AccessibilityOverlayHost`.

## Tại sao ưu tiên chụp một ứng dụng (single-app capture) thay vì toàn màn hình?

Từ Android 14, `MediaProjection` hỗ trợ chế độ chụp một ứng dụng do người dùng chọn. Trên Android 13 (như Samsung S20+), hệ điều hành chưa có chế độ này nên FrameGen dùng `MediaProjection` tiêu chuẩn. Khi chạy trên Android 14+, FrameGen ưu tiên chế độ single-app vì:

- **Không tự chụp chính mình (self-capture):** overlay của FrameGen bị loại trừ khỏi luồng chụp, tránh vòng lặp hình-trong-hình hoặc nhân đôi hình ảnh.
- **Đúng phạm vi cần thiết:** chỉ khung hình của ứng dụng/game được chọn được xử lý, không đụng tới thông báo, bàn phím hay ứng dụng khác.
- **Ít rủi ro riêng tư hơn:** không có bản ghi toàn màn hình; người dùng kiểm soát và cấp quyền lại mỗi phiên.

Chế độ `ShizukuLayerSource` chỉ là interface tùy chọn, tắt mặc định ở v0.1.

## Có giới hạn dùng thử 24 giờ, DRM hay bắt đăng ký không?

Không. **Không có giới hạn 24 giờ, không có bản quyền kỹ thuật số (DRM), không cần đăng ký, đăng nhập hay kết nối máy chủ.** Đây là công cụ mã nguồn mở (MIT), mã nội suy chạy hoàn toàn cục bộ nên dùng được offline mãi mãi, không có cơ chế khoá theo thời gian hay thu hồi từ xa. Bạn có thể tự build lại từ mã nguồn bất cứ lúc nào.

## Ứng dụng có cần Internet không?

Không. Bản v0.1 được thiết kế không có quyền `INTERNET`; không quảng cáo, không analytics, không kiểm tra cập nhật. Xem [PRIVACY.md](PRIVACY.md).

## FrameGen có sửa file game, đọc RAM hay tiêm vào tiến trình game không?

Không. Nó chỉ nhận khung hình đã hiển thị do hệ thống cấp qua `MediaProjection`, xử lý trên GPU và vẽ lên overlay của chính nó. Không root, không hook, không đọc/ghi bộ nhớ hay tệp của ứng dụng khác.

## Dùng với game online có anti-cheat được không?

Dự án **không khuyến khích và không hứa hẹn "chống ban"**. Dù không can thiệp vào tiến trình game, overlay và việc chụp màn hình có thể bị một số hệ thống anti-cheat hoặc điều khoản dịch vụ coi là không mong muốn. Hãy kiểm thử với `test-scene`, game offline hoặc emulator; nếu dùng với game online, bạn tự chịu mọi rủi ro về tài khoản.

## Thiết bị nào chạy được?

- Android 13+ (API 33+), kiến trúc `arm64-v8a`.
- Thiết bị tham chiếu: **Samsung Galaxy S20+** (Snapdragon 865 / Adreno 650, Android 13, Vulkan 1.1).
- GPU hỗ trợ Vulkan 1.1+; ưu tiên Adreno 7xx+, đồng thời kiểm thử trên Adreno 650 của S20+. Mali và các GPU khác sẽ được đánh giá mở rộng ở G5.
- Single-app capture cần Android 14+; trên Android 13 dùng MediaProjection tiêu chuẩn.
- Không có bản giả lập/CPU fallback cho engine trên thiết bị; `offline_bench` trên PC dùng Vulkan compute thật (không fallback CPU).

## Tại sao cố định 2×? Có 3× hay 4× không?

v0.1 cố định hệ số `2×` để tối ưu ngân sách thời gian: `30 → 60 FPS` (16.67 ms) là cổng chính. `60 → 120 FPS` (8.33 ms) và các hệ số cao hơn chỉ được đánh giá sau G4 (mục tiêu G5).

## Màn hình đen hoặc game bị FLAG_SECURE thì sao?

FrameGen không vượt DRM hay `FLAG_SECURE`. Nếu hệ thống trả khung đen do bảo vệ nội dung hoặc do chuyển cảnh đột ngột, `black-frame guard` sẽ giữ khung hợp lệ gần nhất hoặc tự bypass để tránh chớp đen. Nội dung được bảo vệ sẽ không được nội suy.

## Overlay có làm nóng máy hoặc tụt pin nhanh không?

Có thể tốn thêm GPU. Thiết kế có Thermal Controller đọc `getThermalHeadroom()` tối đa 1 lần/10 giây và tự hạ chất lượng (`flowScale` tối đa 0.50 ở mức MODERATE, 0.35 ở SEVERE) hoặc tự bypass khi CRITICAL. Pacer cũng tự bypass khi game đã đủ FPS, FPS dao động mạnh, có bàn phím/notification shade. Tắt overlay khi không dùng là cách tiết kiệm nhất.

## Tải APK ở đâu?

- **Actions → Build & Release → Artifacts:** `framegen-debug-apk`, `testscene-debug-apk` (bản mới nhất, giữ 14 ngày).
- **Releases (tag `v*`):** `FrameGen-<tag>-debug.apk`, `TestScene-<tag>-debug.apk` kèm `SHA256SUMS-<tag>.txt`.

APK là bản debug, ký bằng debug keystore của CI, dành cho sideload cá nhân/nghiên cứu.

## Vì sao không có trên Google Play?

Đây là dự án nghiên cứu cá nhân cần quyền MediaProjection + Accessibility overlay và can thiệp hiển thị toàn cục — không phù hợp với chính sách phân phối đại chúng. Dự án phát hành dạng mã nguồn mở + APK sideload.

## Dùng công nghệ của AMD FidelityFX phải không?

Chỉ **tham khảo ý tưởng thuật toán** (tháp luma, block matching, RCAS-lite) từ tài liệu FidelityFX SDK theo giấy phép MIT. Không có mã, shader hay binary của AMD trong dự án; toàn bộ phần cài đặt là clean-room. Xem [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## Làm sao để báo lỗi hoặc đóng góp?

Mở issue/PR trên kho GitHub. Khi báo lỗi, ghi rõ thiết bị, phiên bản Android, GPU/driver, tag/commit, chế độ (`PASSTHROUGH`/`BLEND_2X`/`FLOW_2X`), cách tái hiện và log liên quan (nhớ che thông tin cá nhân). Đọc [docs/BUILD.md](docs/BUILD.md) trước khi gửi PR thay đổi build/CI.
