#include "../src/sdf_rasterizer.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <vector>

namespace {
using namespace fc;
using Clock = std::chrono::steady_clock;
int failures = 0;

void Check(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL %s\n", what);
        ++failures;
    }
}

void CheckSettings() {
    wchar_t folder[MAX_PATH]{}, path[MAX_PATH]{};
    if (!GetTempPathW(MAX_PATH, folder) || !GetTempFileNameW(folder, L"fct", 0, path)) {
        Check(false, "temporary config");
        return;
    }
    { std::ofstream file(path); file << "{\"preset\":\"skydive\", \"trailWidth\":9.25}"; }
    ConfigManager legacy(path);
    Check(legacy.Load() && legacy.Get().cpuRendering && legacy.Get().gpuAcceleration, "legacy defaults");
    for (bool cpu : {false, true}) for (bool gpu : {false, true}) {
        AppConfig cfg = legacy.Get();
        cfg.cpuRendering = cpu;
        cfg.gpuAcceleration = gpu;
        legacy.UpdateConfig(cfg, true);
        ConfigManager loaded(path);
        Check(loaded.Load() && loaded.Get().cpuRendering == (cpu || !gpu) &&
              loaded.Get().gpuAcceleration == gpu && loaded.Get().trailWidth == 9.25f &&
              loaded.Get().preset == ThemePreset::Skydive, "toggle persistence and safe both-off recovery");
    }
    DeleteFileW(path);
}

MotionSnapshot Sample(int w, int h, int nodes) {
    MotionSnapshot s{};
    s.dpiScale = 1.75f;
    s.headX = float(w - 63);
    s.headY = float(h / 2);
    s.morph = nodes ? .71f : 0.f;
    s.slash = nodes ? .85f : 0.f;
    s.speedDip = nodes ? 1450.f : 0.f;
    s.timeSec = 1.25f;
    for (int i = 0; i < nodes; ++i) {
        const float t = float(i) / (nodes - 1);
        s.trail.push_back({s.headX - t * (w - 69), s.headY + std::sin(5.f * t) * h * .32f,
                           (1 - t) * 9.2f, 1 - t});
    }
    for (int i = 0; i < nodes / 4; ++i)
        s.sparks.push_back({s.headX - 12.f * i, s.headY + 5.f * (i % 4), 4.f, 2.f, 1.4f, .75f});
    return s;
}

void Compare(SdfRasterizer& r, GpuTiles& gpu) {
    constexpr int w = 385, h = 217, stride = (w + 9) * 4;
    std::vector<uint8_t> reference(stride * h, 0xae), result(reference);
    RasterTarget rt{reference.data(), w, h, stride};
    int accelerated = 0, shared = 0;
    constexpr int shapes = static_cast<int>(CursorShape::Count);
    constexpr int frames = shapes * 8 + 40;
    for (int i = 0; i < frames; ++i) {
        AppConfig cfg{};
        cfg.preset = ThemePreset(i % 6);
        cfg.cursorStyle = CursorStyle((i / shapes) % 4);
        cfg.trailStyle = TrailStyle(i % 5);
        cfg.morphAnimation = i % 2 ? MorphAnimStyle::Grow : MorphAnimStyle::Spin;
        cfg.arrowSize = 29.f;
        const bool trail = i >= shapes * 8;
        auto s = Sample(w, h, trail ? 128 : 0);
        s.currShape = i % shapes;
        s.prevShape = i < shapes * 4 ? s.currShape : (i + 1) % shapes;
        s.shapeBlend = i < shapes * 4 ? 1.f : .37f;
        if (i >= shapes * 4) s.morph = trail ? .7f : .4f;
        s.masterOpacity = i % 3 ? 1.f : .66f;
        s.arrowAngle = i % 2 ? MotionEngine::kRestAngleRad : -1.33f;
        s.clickPulse = .35f;
        s.clickX = w - 4.f; s.clickY = h - 7.f;
        const bool show = i < frames - 15;
        rt.originX = (i % 3) ? 0.f : -19.f;
        rt.originY = (i % 2) ? 8.f : -7.f;
        rt.bgra = reference.data();
        cfg.gpuAcceleration = false;
        r.RenderToBuffer(rt, s, cfg, show, &gpu);
        Check(r.LastGpuTiles() == 0 && r.LastCpuTiles() > 0, "CPU only");
        const auto cells = r.LastCpuTiles();
        rt.bgra = result.data();
        cfg.gpuAcceleration = true;
        cfg.cpuRendering = trail;
        r.RenderToBuffer(rt, s, cfg, show, &gpu);
        Check(r.LastGpuTiles() + r.LastCpuTiles() == cells, "each occupied cell has one owner");
        if (r.LastGpuTiles()) {
            ++accelerated;
            if (cfg.cpuRendering && r.LastCpuTiles()) ++shared;
        }
        int worst = 0, count = 0;
        for (size_t j = 0; j < result.size(); ++j) {
            int diff = std::abs(int(result[j]) - int(reference[j]));
            worst = std::max(worst, diff);
            if (diff > 2) ++count;
        }
        if (count) {
            std::printf("Mismatch sample %d: %d channels >2, max=%d\n", i, count, worst);
            ++failures;
        }
    }
    std::printf("Compared %d frames, %d used GPU, %d used both\n", frames, accelerated, shared);
    Check(accelerated > 0 && shared > 0, "real GPU readback and concurrent CPU shading");
}

void CheckFallback(SdfRasterizer& r, GpuTiles& gpu) {
    constexpr int w = 312, h = 172;
    std::vector<uint8_t> reference(w*h*4, 0x5a), result(reference);
    RasterTarget rt{reference.data(), w, h, w*4};
    AppConfig cfg{};
    auto s = Sample(w, h, 48);
    r.RenderToBuffer(rt, s, cfg, true);
    rt.bgra = result.data();
    r.RenderToBuffer(rt, s, cfg, true, &gpu);
    Check(r.LastGpuTiles() == 0 && result == reference, "cold device must draw current frame on CPU");
    for (int i = 0; i < 2; ++i) {
        rt.clearBeforeDraw = i == 0;
        rt.clipX = 7; rt.clipY = 3; rt.clipW = 161; rt.clipH = 90;
        rt.bgra = reference.data();
        r.RenderToBuffer(rt, s, cfg, true);
        rt.bgra = result.data();
        r.RenderToBuffer(rt, s, cfg, true, &gpu);
        Check(r.LastGpuTiles() == 0 && result == reference, "partial targets preserve surrounding content");
    }
}

void Benchmark(SdfRasterizer& r, GpuTiles& gpu, int w, int h, int nodes) {
    std::vector<uint8_t> buf(size_t(w) * h * 4);
    RasterTarget rt{buf.data(), w, h, w * 4};
    auto s = Sample(w, h, nodes);
    for (int mode = 0; mode < 3; ++mode) {
        AppConfig cfg{};
        cfg.cpuRendering = mode != 1;
        cfg.gpuAcceleration = mode != 0;
        std::vector<double> timings;
        size_t usedCpu = 0, usedGpu = 0;
        for (int i = -8; i < 60; ++i) {
            s.timeSec += 1.f / 144;
            auto start = Clock::now();
            r.RenderToBuffer(rt, s, cfg, true, &gpu);
            if (i >= 0) {
                timings.push_back(std::chrono::duration<double, std::micro>(Clock::now() - start).count());
                usedGpu += r.LastGpuTiles();
                usedCpu += r.LastCpuTiles();
            }
        }
        std::sort(timings.begin(), timings.end());
        std::printf("%d x %d %d nodes %-6s p50 %.1f us p95 %.1f us CPU/GPU cells per frame %zu/%zu\n",
                    w, h, nodes, mode == 0 ? "CPU" : mode == 1 ? "GPU" : "hybrid",
                    timings[30], timings[56], usedCpu / 60, usedGpu / 60);
    }
}
} // namespace

int main(int argc, char**) {
    CheckSettings();
    SdfRasterizer rast;
    GpuTiles gpu;
    CheckFallback(rast, gpu);
    // Cancel during cold start and immediately switch back to hybrid.
    gpu.Trim();
    gpu.Disable();
    CheckFallback(rast, gpu);
    const auto end = Clock::now() + std::chrono::seconds(8);
    while (!gpu.Ready() && Clock::now() < end) Sleep(10);
    if (!gpu.Ready()) {
        std::puts("No hardware compute device; GPU comparisons skipped");
        return argc > 1 || failures ? 1 : 0;
    }
    Compare(rast, gpu);
    Benchmark(rast, gpu, 320, 220, 20);
    Benchmark(rast, gpu, 700, 360, 64);
    Benchmark(rast, gpu, 1280, 640, 128);
    gpu.Trim();
    gpu.Disable();
    CheckFallback(rast, gpu);
    return failures ? 1 : 0;
}
