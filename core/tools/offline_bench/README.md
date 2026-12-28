# offline_bench

Headless offline frame-interpolation benchmark for `FgEngine`.
CLI chạy đúng Vulkan compute pipeline qua `fg_engine_offline_interp_rgba8` (không có fallback CPU),
đo GPU ms từ engine metrics, ghi frame kết quả ra PNG và tính PSNR/SSIM so với ground truth.

Chỉ phụ thuộc C++20 stdlib + `fg_engine.h` (không zlib, không libpng, không stb).

## Build

```bash
cmake -S core -B build -DFG_BUILD_OFFLINE_BENCH=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
./build/offline_bench --selftest
```

Trên Ubuntu CI cần: `g++` (13/14), `cmake`, `libvulkan-dev`, `vulkan-tools`, và `mesa-vulkan-drivers`
(lavapipe) để có Vulkan device headless.

## Usage

```bash
# Sinh cặp ảnh test tổng hợp (không cần asset nhị phân)
./build/offline_bench --gen-pair samples --width 640 --height 360

# Chạy blend (dùng được với llvmpipe/lavapipe)
./build/offline_bench --prev samples/prev.ppm --curr samples/curr.ppm \
    --out samples/out_blend.png --mode blend --iters 10
./build/offline_bench --prev samples/prev.ppm --curr samples/curr.ppm \
    --gt samples/gt.ppm --out samples/out_blend.png --mode blend

# Chạy flow
./build/offline_bench --prev samples/prev.ppm --curr samples/curr.ppm \
    --gt samples/gt.ppm --out samples/out_flow.png --mode flow \
    --flow-scale 0.5 --interp-t 0.5 --iters 10

# Tự kiểm tra không cần Vulkan
./build/offline_bench --selftest
```

### Options

| Option | Ý nghĩa | Default |
|---|---|---|
| `--prev <file>` | Frame trước (PNG 8-bit RGB/RGBA hoặc PPM P6). Bắt buộc trừ `--selftest` / `--gen-pair` | – |
| `--curr <file>` | Frame sau, cùng kích thước `--prev` | – |
| `--out <file>` | PNG đầu ra (RGBA8, ghi bằng zlib stored blocks) | – |
| `--gt <file>` | Ground-truth PNG/PPM để tính `psnr_db` / `ssim` | – |
| `--mode blend\|flow` | `blend` → `FG_MODE_BLEND_2X`, `flow` → `FG_MODE_FLOW_2X` | `flow` |
| `--interp-t <float>` | Thời điểm nội suy trong `[0, 1]` (0.5 = giữa) | `0.5` |
| `--flow-scale <float>` | Clamp vào `[0.25, 1.0]` trước khi truyền vào `FgEngineConfig` | `0.5` |
| `--iters <int>` | Tổng số lần gọi engine: lần đầu là warmup, `iters - 1` lần còn lại được đo. Tối thiểu 2 | `10` |
| `--gen-pair <dir>` | Ghi `prev.ppm`, `curr.ppm`, `gt.ppm` tổng hợp vào `<dir>` | – |
| `--width <int>`, `--height <int>` | Kích thước cho `--gen-pair` (16..8192, ≤ 64M pixel) | `640 x 360` |
| `--selftest` | Test PNG writer→reader, PPM roundtrip, deflate fixed-Huffman, PSNR/SSIM; không cần Vulkan | – |
| `--help` | In hướng dẫn | – |

### Output (key=value trên stdout)

```text
mode=flow
width=640
height=360
iters_measured=9
gpu_total_ms=0.1234
gpu_flow_ms=0.0456
psnr_db=31.2345
ssim=0.912345
frames_ok=9
status=ok
```

- `psnr_db` / `ssim` là `nan` khi không truyền `--gt`; `psnr_db=inf` khi ảnh giống hệt.
- `status=ok` thành công, `status=no_vulkan` khi `fg_engine_create` trả `FG_ERR_NO_VULKAN`,
  `status=error` cho lỗi khác.
- Exit code: `0` thành công, `2` khi `FG_ERR_NO_VULKAN`, `1` lỗi tham số / runtime.

## Cách đo GPU time

1. `fg_engine_default_config(&cfg)` rồi set `cfg.mode` (`FG_MODE_BLEND_2X` / `FG_MODE_FLOW_2X`)
   và `cfg.flow_scale`.
2. `fg_engine_create` với `FgEngineCreateInfo{ .api_version = FG_ENGINE_API_VERSION,
   .enable_gpu_timestamps = 1 }`, sau đó `fg_engine_set_config`.
3. Gọi `fg_engine_offline_interp_rgba8` một lần warmup (không tính vào kết quả).
4. `fg_engine_reset_metrics(engine)`.
5. Gọi `fg_engine_offline_interp_rgba8` thêm `iters - 1` lần, đếm `frames_ok`.
6. `fg_engine_get_metrics(engine, &m)`:
   - `gpu_total_ms = m.total_fg_gpu_ms / frames_ok`
   - `gpu_flow_ms  = m.flow_gpu_ms  / frames_ok`

Metrics được coi là **cộng dồn** kể từ `fg_engine_reset_metrics` (engine cộng dồn timestamp
từng frame), nên bench chia cho số frame đo để lấy trung bình mỗi frame.
`gpu_flow_ms` kỳ vọng bằng 0 hoặc rất nhỏ ở mode `blend` (không chạy flow pass).

**Fallback đo trên host:** nếu sau `fg_engine_get_metrics` mà `total_fg_gpu_ms <= 0`
(engine chưa cộng dồn metrics cho đường offline), bench tự đo wall-clock
(`std::chrono::steady_clock`) quanh từng lời gọi `fg_engine_offline_interp_rgba8` —
API này đồng bộ (upload + compute + submit + wait + readback) nên wall-clock xấp xỉ
tổng thời gian GPU mỗi frame. Khi đó `gpu_flow_ms` lấy bằng `gpu_total_ms`.
Nếu `total_fg_gpu_ms > 0` (metrics do engine cung cấp) mà `flow_gpu_ms <= 0` thì
`gpu_flow_ms = 0` (ví dụ mode `blend` không chạy flow pass).

## Metrics chất lượng (chỉ trên 3 kênh RGB, bỏ qua alpha)

Gọi `Image` RGBA8 `a`, `b` cùng kích thước `W x H`, `N = W * H`.

### PSNR

```text
MSE  = sum_{pixel, c in {R,G,B}} (a - b)^2 / (3 * N)
PSNR = 10 * log10(255^2 / MSE) = 20 * log10(255 / sqrt(MSE))   [dB]
```

`MSE == 0` → `psnr_db=inf`.

### SSIM

Trung bình SSIM trên các cửa sổ **8x8 không chồng lấn** (cửa sổ sát biên được cắt còn phần
còn lại) cho từng kênh RGB, mỗi cửa sổ có `n` pixel:

```text
mx = mean(x), my = mean(y)
varx = mean(x^2) - mx^2, vary = mean(y^2) - my^2, cov = mean(x*y) - mx*my
C1 = (0.01 * 255)^2 = 6.5025
C2 = (0.03 * 255)^2 = 58.5225
SSIM(x, y) = ((2*mx*my + C1) * (2*cov + C2)) / ((mx^2 + my^2 + C1) * (varx + vary + C2))
```

`ssim = mean` trên tất cả cửa sổ của cả 3 kênh. Ảnh giống hệt → `1.0`.

## Sinh cặp ảnh tổng hợp (`--gen-pair`)

`--gen-pair <dir> --width W --height H` ghi 3 file PPM P6:

- `prev.ppm`: nền gradient + checker mờ, HUD strip tĩnh ở trên cùng, một block vuông sáng
  có texture nằm lệch trái tâm.
- `curr.ppm`: giống hệt nhưng block dịch sang phải `travel = max(4, 0.16 * W)` pixel
  (chuyển động ngang tuyến tính, kích thước block `max(8, min(W,H)/7)`).
- `gt.ppm`: ground truth tại `t = 0.5`, block nằm chính giữa hành trình; HUD và nền giữ nguyên.

Block có checker sáng/tối + core sáng ở giữa để block matching bám được; HUD tĩnh để kiểm tra
vùng bảo vệ/chữ không bị warp. Alpha blend 50% sẽ tạo hai bóng block mờ nên PSNR/SSIM thấp hơn
flow warp (kỳ vọng: `flow` > `blend` trên cặp này).

## Định dạng ảnh hỗ trợ

- **PNG read**: signature + CRC mọi chunk, 8-bit RGB (color type 2) / RGBA (type 6),
  non-interlaced, filter 0–4, nén zlib với deflate stored / fixed Huffman / dynamic Huffman
  (inflate tự viết, có kiểm tra Adler-32). Không hỗ trợ grayscale/palette/16-bit/Adam7.
- **PNG write**: RGBA8, không filter, zlib stored blocks + Adler-32 + CRC32.
- **PPM**: P6 nhị phân, maxval ≤ 255 (hỗ trợ comment trong header).
- Nhận dạng theo magic bytes, không theo phần mở rộng. Giới hạn ≤ 64M pixel.

## Selftest

`--selftest` chạy không cần Vulkan và in các dòng `selftest.<name>=ok|FAIL`:

- PNG RGBA roundtrip qua cả 5 filter (0–4)
- PNG RGB (color type 2) roundtrip
- PNG chứa deflate fixed-Huffman (bit writer độc lập) → reader
- PPM roundtrip
- PSNR/SSIM ảnh giống hệt (`inf`, `1.0`)
- PSNR/SSIM giá trị closed-form trên ảnh hằng (100 vs 110)
- PSNR/SSIM ảnh dịch 3 px (finite, SSIM < 1)

Cuối cùng in `selftest_failures=<n>` và `status=ok|error`, exit 0/1.
