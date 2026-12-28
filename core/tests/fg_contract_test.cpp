// C ABI contract test for fg_engine (runs against any Vulkan 1.1 device,
// including Mesa lavapipe in CI).
#include "fg_engine.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); return 1; } } while (0)

int main() {
    FgEngineConfig cfg{};
    fg_engine_default_config(&cfg);
    CHECK(cfg.mode == FG_MODE_FLOW_2X);
    CHECK(cfg.flow_scale > 0.49f && cfg.flow_scale < 0.51f);
    CHECK(cfg.enable_auto_bypass == 1);
    CHECK(std::strcmp(fg_status_to_string(FG_OK), "OK") == 0);

    FgEngineCreateInfo ci{};
    ci.api_version = FG_ENGINE_API_VERSION;
    FgEngine* eng = nullptr;
    CHECK(fg_engine_create(&ci, &eng) == FG_OK);
    CHECK(eng != nullptr);

    FgMetrics m{};
    CHECK(fg_engine_get_metrics(eng, &m) == FG_OK);
    CHECK(m.state == FG_STATE_IDLE);
    CHECK(fg_engine_set_thermal_level(eng, (FgThermalLevel)9) == FG_ERR_INVALID_ARG);

    cfg.mode = FG_MODE_FLOW_2X;
    cfg.sharpness = 2.0f;
    cfg.flow_scale = 0.1f;
    CHECK(fg_engine_set_config(eng, &cfg) == FG_OK);

    const uint32_t W = 64, H = 48;
    std::vector<uint8_t> a(W * H * 4), b(W * H * 4), out(W * H * 4, 0);
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            size_t i = ((size_t)y * W + x) * 4;
            a[i + 0] = (uint8_t)(x * 4); a[i + 1] = (uint8_t)(y * 5); a[i + 2] = 64; a[i + 3] = 255;
            const uint32_t xs = (x + 2) % W, ys = y;
            size_t j = ((size_t)ys * W + xs) * 4;
            b[i + 0] = (uint8_t)(xs * 4); b[i + 1] = (uint8_t)(ys * 5); b[i + 2] = 64; b[i + 3] = 255;
            (void)j;
        }
    }
    FgStatus st = fg_engine_offline_interp_rgba8(eng, a.data(), W * 4, b.data(), W * 4, W, H, 0.5f, out.data(), W * 4);
    if (st != FG_OK) printf("offline_interp -> %s\n", fg_status_to_string(st));
    CHECK(st == FG_OK);

    // Output must be valid RGBA with varied, opaque pixels.
    uint32_t nonzero = 0, opaque = 0;
    for (uint32_t i = 0; i < W * H; ++i) {
        if (out[i * 4] != 0 || out[i * 4 + 1] != 0) nonzero++;
        if (out[i * 4 + 3] == 255) opaque++;
    }
    CHECK(nonzero > (W * H) / 2);
    CHECK(opaque == W * H);

    // Blend mode crossfade must sit between prev and curr at t=0.5.
    cfg.mode = FG_MODE_BLEND_2X;
    CHECK(fg_engine_set_config(eng, &cfg) == FG_OK);
    fg_engine_reset_metrics(eng);
    st = fg_engine_offline_interp_rgba8(eng, a.data(), W * 4, b.data(), W * 4, W, H, 0.5f, out.data(), W * 4);
    CHECK(st == FG_OK);
    int near = 0;
    for (uint32_t y = 4; y < H - 4; y += 7) {
        for (uint32_t x = 4; x < W - 4; x += 7) {
            size_t i = ((size_t)y * W + x) * 4;
            float expect = ((float)a[i] + (float)b[i]) * 0.5f;
            if (std::fabs((float)out[i] - expect) <= 2.0f) near++;
            else if (near < 3) printf("blend mismatch x=%u y=%u a=%u b=%u out=%u expect=%.1f\n", x, y, a[i], b[i], out[i], expect);
        }
    }
    printf("blend near=%d\n", near);
    CHECK(near > 20);

    CHECK(fg_engine_offline_interp_rgba8(nullptr, a.data(), W * 4, b.data(), W * 4, W, H, 0.5f, out.data(), W * 4) == FG_ERR_INVALID_ARG);
    CHECK(fg_engine_offline_interp_rgba8(eng, a.data(), W * 4, b.data(), W * 4, W, H, 0.5f, out.data(), W * 4 - 4) == FG_ERR_INVALID_ARG);

    fg_engine_destroy(eng);
    printf("fg_contract_test: PASS\n");
    return 0;
}
