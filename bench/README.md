# GAK Bench — Đo hiệu năng frame generation trên máy thật

Thư mục `bench/` chứa bộ script adb để đo 4 chế độ của app `dev.gak.framegen`
(`off`, `passthrough`, `blend`, `flow`) trên test scene `dev.gak.framegen.testscene`,
kèm cấu hình Perfetto để soi sâu sched/GPU/power khi cần.

## 1. Chuẩn bị máy

1. **Bật USB debugging**: Cài đặt → Giới thiệu điện thoại → nhấn "Số bản dựng" 7 lần →
   Tùy chọn nhà phát triển → bật **USB debugging** (và **Disable permission monitoring**
   nếu máy OEM chặn `dumpsys`). Cắm cáp, chọn *Allow* khi máy hỏi.
   Kiểm tra trên máy tính: `adb devices` phải thấy trạng thái `device`.
2. **Cài 2 APK** tải từ GitHub Actions artifacts của repo (build debug/release):
   - `app-debug.apk` (package `dev.gak.framegen`)
   - `test-scene-debug.apk` (package `dev.gak.framegen.testscene`)
   ```bash
   adb install -r app-debug.apk
   adb install -r test-scene-debug.apk
   ```
3. **Mở test-scene** (`adb shell monkey -p dev.gak.framegen.testscene 1`), chọn khoá
   **30 FPS** hoặc **60 FPS** ở HUD. Đây là nguồn frame chuẩn cho mọi phép đo G1–G4.
4. **Bật Accessibility overlay**:
   - Mở app `dev.gak.framegen` → bật service trong *Accessibility settings*
     (Cài đặt → Accessibility → GAK FrameGen → On).
   - Quay lại app, bấm **Start overlay / Start capture**. Khi Android hiện hộp thoại
     MediaProjection, chọn **Single app** → chọn **GAK TestScene** (không chọn toàn màn hình,
     để tránh self-capture và quyền nhạy cảm).
   - App **không** mở broadcast để đổi mode qua adb. Chọn mode (`OFF / PASSTHROUGH /
     BLEND 2× / FLOW 2×`) trực tiếp trong UI. `capture_run.sh` chỉ ghi lại tên mode bạn
     truyền vào, nên **phải chọn đúng mode trong app trước khi chạy script**. Khi script
     hỏi `Press Enter`, hãy chắc chắn overlay đang chạy và đúng mode.
5. (Khuyến nghị) Tắt màn hình tự động, bật chế độ máy bay để loại nhiễu, sạc pin > 50%
   hoặc dùng nguồn ngoài, để máy ổn định nhiệt trước khi đo.

## 2. Chạy nhanh

```bash
# Một lần đo: mode, thời gian (giây), package, thư mục đầu ra (mặc định bench/out/<mode>_<timestamp>)
bash bench/capture_run.sh blend 60 dev.gak.framegen.testscene

# Chạy đủ ma trận off → passthrough → blend → flow rồi tổng hợp
bash bench/run_matrix.sh 60 dev.gak.framegen.testscene
```

`run_matrix.sh` chạy lần lượt từng mode, dừng lại chờ bạn đổi mode trong app (trừ khi đặt
`AUTO=1` — chỉ dùng để smoke test, vì sẽ đo sai mode nếu app không tự đổi).
Cuối cùng nó gọi `summarize.py` để in bảng Markdown và ghi `summary.csv` vào từng outdir.

Yêu cầu môi trường: `adb` trong PATH; `python3` hoặc `python` (script dùng bằng Python thuần,
không cần thư viện ngoài). Trên Windows dùng **Git Bash** để chạy script `.sh`.

### File đầu ra của một lần đo

| File | Nguồn | Ghi chú |
|---|---|---|
| `latency.txt` | `adb shell dumpsys SurfaceFlinger --latency` (không tham số) | đầu vào chính, lấy mẫu lúc kết thúc run |
| `latency_pkg.txt` | `dumpsys SurfaceFlinger --latency <pkg>` | dự phòng, một số ROM trả về rỗng |
| `framestats.txt` | `dumpsys gfxinfo <pkg> framestats` | dự phòng khi latency rỗng |
| `battery_before.txt` / `battery_after.txt` | `dumpsys battery` | mức pin đầu/cuối |
| `thermals.csv` | poll 2 giây/lần: `dumpsys battery`, `dumpsys thermalservice`, `/sys/class/thermal/thermal_zone*` | `time,epoch_s,battery_temp_c,cpu_temp_c,soc_temp_c,battery_level,thermal_status` |
| `logcat.txt` | `adb logcat -v time -s FgEngine:V FgService:V FgPacer:V FgHud:V FrameGen:V FgMetrics:V` | bắt đầu sau khi `adb logcat -c` |
| `meta.txt` | script tự ghi | `mode`, `pkg`, `duration_sec`, `elapsed_sec`, model, phiên bản Android, serial |
| `run.log` | log của script | tiện debug |
| `summary.csv` | `summarize.py` sinh ra | một dòng tóm tắt cho outdir đó |

Mọi probe đều chạy với adb **không cần root**; nếu file/thuộc tính không đọc được thì file
tương ứng sẽ rỗng và `summarize.py` ghi `n/a` thay vì lỗi.

## 3. Tổng hợp kết quả

```bash
python bench/summarize.py bench/out/off_2026... bench/out/passthrough_... bench/out/blend_... bench/out/flow_...
python bench/summarize.py bench/selftest/out_off bench/selftest/out_blend --json
```

- Output mặc định: bảng Markdown ra stdout, sau đó là danh sách nguồn frame và ghi chú của
  từng outdir; mỗi outdir có `summary.csv` riêng.
- `--json`: in mảng JSON (đầy đủ trường) thay vì Markdown; vẫn ghi `summary.csv`.
- Truyền các outdir cùng lúc để tính Δ p95 của `blend` so với `off` (lấy outdir `off` đầu
  tiên có dữ liệu trong danh sách).
- Thư mục rỗng hoặc thiếu dữ liệu → `frames=0`, `result=FAIL`, ghi chú `missing frame intervals`.

### Ý nghĩa cột

| Cột | Ý nghĩa |
|---|---|
| `mode` | lấy từ `meta.txt` (nếu thiếu thì đoán theo tiền tố tên thư mục) |
| `frames` | số khoảng frame hợp lệ (đã lọc outlier 0–1000 ms) |
| `FPS` | 1000 / khoảng frame trung bình |
| `p50/p95/p99 ms` | phân vị khoảng cách thực tế giữa các frame (actual present) |
| `jank %` | tỷ lệ khoảng frame > 1.5 × 16.667 ms = 25 ms (target output 60 FPS) |
| `peak °C` | nhiệt độ cao nhất trong các cảm biến battery/cpu/soc mỗi mẫu |
| `tương đương %/h` | `pin_trước − pin_sau` quy ra %/giờ theo thời gian đo thực (`elapsed_sec`) |
| `bypass`, `scene_cut` | giá trị counter cuối cùng trong các dòng `FgMetrics` key=value (nếu app log) |
| `GPU total ms` | `total_fg_gpu_ms` lớn nhất trong các snapshot `FgMetrics` (kèm flow/warp/ingest) |
| `p95 delta vs off %` | `(p95_blend − p95_off) / p95_off × 100` |
| `result` | PASS/FAIL theo bảng tiêu chí bên dưới |

### Cách summarize.py suy ra frame interval

1. **SurfaceFlinger `--latency`** (ưu tiên): mỗi dòng 3 số nguyên
   `refresh_period_ns, desired_present_ns, actual_present_ns`. Bỏ dòng có actual ≤ 0 hoặc
   bằng sentinel `INT64_MAX`; lấy delta giữa các actual-present đã sort/unique, đổi ns → ms.
   Dòng một số nguyên là header (refresh period) mở block mới. Nếu dump có nhiều layer,
   chọn block có nhiều interval hợp lệ nhất (ghi chú `picked latency layer block #i`).
   Chỉ dùng `latency_pkg.txt` khi `latency.txt` có < 2 interval.
2. **Fallback `gfxinfo framestats`**: chỉ đọc trong khối `---PROFILEDATA---`. Mặc định
   `Flags(0), IntendedVsync(1), FrameCompleted(2)` — tức cột 1 là IntendedVsync, cột 2 là
   FrameCompleted; nếu header có tên `FrameCompleted` thì dùng đúng index đó. Interval =
   delta của FrameCompleted. (Giả định này được ghi rõ trong docstring và ghi chú
   `fallback framestats`.)
3. Outlier: loại delta ≤ 0 ms hoặc > 1000 ms (màn hình tắt, app bị đẩy nền, khựng lâu).

### Bảng tiêu chí PASS/FAIL

| Mode | Điều kiện PASS | Ghi chú |
|---|---|---|
| `off` | p95 ≤ 20 ms | off @ 60 FPS, baseline |
| `passthrough` | p95 ≤ 20 ms **và** jank < 3% | G1: không rơi frame do capture/overlay |
| `blend` | p95 ≤ 20 ms **và** Δp95 so với `off` ≤ +15% | nếu không có outdir `off` trong cùng lần gọi thì bỏ qua vế Δ |
| `flow` | p95 ≤ 20 ms, jank < 3% **và** `total_fg_gpu_ms` < 4.0 ms | vế GPU bỏ qua nếu logcat không có `FgMetrics` (ghi chú rõ) |

Ngưỡng 20 ms / 25 ms là ngưỡng "mục tiêu" cho script, không thay thế tiêu chí gốc trong
`docs/ARCHITECTURE.md` (ví dụ G1 còn yêu cầu 60 FPS đều 10 phút, 0% self-capture, chạm xuyên
100%, không leak `AHardwareBuffer`; các phần đó phải kiểm bằng tay/Perfetto).

## 4. Quy trình đo G1–G4

- **G0 (sanity)**: test-scene khoá 30 FPS và 60 FPS ổn định. Chạy `run_matrix.sh 30` một lần
  để chắc chắn 4 outdir đều có `frames > 0` (đặc biệt `off`).
- **G1 (Pass-through, 60 FPS đều 10 phút)**:
  1. Test-scene khoá 60 FPS, app chọn `PASSTHROUGH`, overlay chạy.
  2. `bash bench/capture_run.sh passthrough 600 dev.gak.framegen.testscene bench/out/g1_passthrough`
  3. `bash bench/capture_run.sh off 600 dev.gak.framegen.testscene bench/out/g1_off` (đối chứng).
  4. `python bench/summarize.py bench/out/g1_off bench/out/g1_passthrough`
  5. Kiểm tra tay: chạm xuyên qua overlay, không thấy màn hình bị "gương" (self-capture), logcat
     không có lỗi cấp phát `AHardwareBuffer`/fd (tìm `leak`, `Failed`, `drop` trong `logcat.txt`).
- **G2 (Blend 2×)**: test-scene khoá **30 FPS**, app chọn `BLEND 2×`. Chạy
  `capture_run.sh blend 180 ...`; đối chiếu `off` chạy cũng 30 FPS (`off` khi scene 30 FPS sẽ
  cho p50 ≈ 33.3 ms → jank rất cao — điều này bình thường với `off`, script chỉ xét p95 ≤ 20 ms
  nên `off` sẽ FAIL nếu scene khoá 30 FPS; hãy dùng `off` ở 60 FPS làm baseline Δ, và đọc
  `frames`/`FPS` của blend ≈ 60 FPS để kết luận G2). Khi scene dao động 26–32 FPS, blend phải
  giữ nhịp đều, không sập (theo dõi `frames_bypassed`, `frames_presented_interp` trong logcat).
- **G3 (Optical Flow 2×)**: trước hết đạt trên `core/tools/offline_bench` (PSNR/SSIM > alpha
  blend). Trên máy thật: test-scene 30 FPS, app chọn `FLOW 2×`, `flowScale = 0.5`. Chạy
  `capture_run.sh flow 180 ...`, đảm bảo logcat có `FgMetrics` với `total_fg_gpu_ms`; script
  kiểm tra < 4.0 ms. Nếu logcat không có metrics, GPU check bị bỏ qua (ghi chú rõ) — khi đó
  dùng Perfetto (mục 5) để đo GPU.
- **G4 (Ổn định 20 phút)**: chơi game offline/emulator hoặc test-scene có nút cắt cảnh, chạy
  `flow` (hoặc mode cần kiểm) **1200 giây**. Theo dõi `thermals.csv` (Thermal status 0→1→2→3),
  `frames_scene_cut`, `frames_black_held` trong `FgMetrics`, không crash (kiểm `adb logcat -b crash`),
  không chớp đen, thermal scaling hạ `flowScale`/bypass đúng như thiết kế. `pct_per_hour` cho biết
  tốc độ tụt pin; nhiệt độ peak nên đối chiếu ngưỡng máy.

## 5. Perfetto (soi sâu sched / GPU / power)

`bench/perfetto_cfg.pbtx` là Perfetto TextProto hợp lệ: buffer 32 MB `RING_BUFFER`, ftrace
`sched/sched_switch`, `sched/sched_waking`, `power/cpu_frequency`, `power/cpu_idle`,
`linux.process_stats`, `android.power`, `android.surfaceflinger.frametimeline`, `track_event`,
`duration_ms: 30000`, `write_into_file: true`.

```bash
adb shell perfetto -c - --txt -o /data/misc/perfetto-traces/gak.pftrace < bench/perfetto_cfg.pbtx
adb pull /data/misc/perfetto-traces/gak.pftrace
# Mở https://ui.perfetto.dev và kéo file .pftrace vào
```

Lưu ý:
- Trace dừng sau 30 giây; với run dài hơn hãy tăng `duration_ms` trong file config.
- `write_into_file: true` bắt buộc khi ghi ra file qua `-o`; nếu truyền config qua stdin
  (như lệnh trên) dùng `-c - --txt`. Không cần root cho các data source này trên Android 14+;
  nếu ROM chặn ftrace thì Perfetto báo lỗi rõ trong output, khi đó dùng bản `record_android_trace`
  hoặc bỏ data source không được phép.
- `track_event` chỉ bật category `gak`/`gak.*` — app cần bắn `trace_event` với category này
  để slice hiện lên; nếu không có cũng không ảnh hưởng các track khác.
- Khi phân tích: xem `FrameTimeline` của `dev.gak.framegen` (overlay) và
  `dev.gak.framegen.testscene`; đối chiếu `sched_switch` của thread render; xem
  `cpu_frequency`/`cpu_idle` khi nhiệt tăng (thermal throttle); đối chiếu track power với
  `thermals.csv` của cùng run.

## 6. Selftest

`bench/selftest/` chứa outdir tổng hợp (synthetic) để kiểm tra parser mà không cần thiết bị:

```bash
python bench/summarize.py bench/selftest/out_off bench/selftest/out_passthrough \
    bench/selftest/out_blend bench/selftest/out_flow bench/selftest/out_flow_gfx_fail
```

Kết quả mong đợi: 4 run đầu `PASS` (off 17.1 ms p95; passthrough jank 0.8%; blend Δp95 +3.4%;
flow GPU 3.42 ms), run cuối dùng fallback `gfxinfo framestats` và `total_fg_gpu_ms=4.6` → `FAIL`
đúng chủ đích để chứng minh nhánh fallback + ngưỡng GPU hoạt động. Output mẫu nằm ở
`selftest/summary.md`, `selftest/summary.json`, `selftest/empty.md`.

## 7. Troubleshooting

| Hiện tượng | Cách xử lý |
|---|---|
| `no adb device` | Kiểm tra cáp, `adb devices`, chấp nhận hộp thoại USB debugging trên máy |
| `latency.txt` rỗng hoặc 1 dòng | Một số ROM mới không hỗ trợ `--latency`; script tự fallback sang `framestats.txt` nếu có; có thể chạy Perfetto để lấy FrameTimeline |
| `frames=0` | App bị đẩy nền hoặc overlay chưa chạy; đảm bảo test-scene đang foreground và script chạy trong lúc máy đang render |
| `meta.txt` mode sai | Chọn lại mode trong app; script không đổi mode hộ |
| Nhiệt tăng giữa các run | Nghỉ vài phút giữa các mode, hoặc chạy đảo thứ tự; ghi lại nhiệt độ phòng |
| Pin đang sạc | `drain_pct` có thể âm — tắt sạc hoặc dùng nguồn ngoài và hiểu rằng %/h chỉ là tương đối |
