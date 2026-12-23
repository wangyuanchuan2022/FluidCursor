#include "../src/config.h"
#include "../src/cursor_guard.h"
#include "../src/d3d_renderer.h"

#include <Windows.h>
#include <objbase.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

namespace {

int gFailures = 0;

void Check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++gFailures;
    }
}

struct BitmapStats {
    int opaqueCount = 0;
    int darkOpaqueCount = 0;
    int spanW = 0;
    int spanH = 0;
};

BitmapStats InspectCursorBitmap(HCURSOR hCur, int expectedDim, POINT expectedHot, const char* label, bool isSlot0) {
    BitmapStats stats{};
    Check(hCur != nullptr, label);
    if (!hCur) return stats;

    ICONINFO ii{};
    BOOL ok = GetIconInfo(hCur, &ii);
    Check(ok != FALSE, label);
    if (!ok) return stats;

    Check(ii.fIcon == FALSE, "ICONINFO.fIcon must be FALSE for HCURSOR");
    Check(ii.hbmColor != nullptr && ii.hbmMask != nullptr, "Both color and mask bitmaps must exist");
    Check(static_cast<int>(ii.xHotspot) == expectedHot.x &&
          static_cast<int>(ii.yHotspot) == expectedHot.y,
          "Hotspot must match exact reported coordinates");
    Check(static_cast<int>(ii.xHotspot) >= 0 && static_cast<int>(ii.xHotspot) < expectedDim &&
          static_cast<int>(ii.yHotspot) >= 0 && static_cast<int>(ii.yHotspot) < expectedDim,
          "Hotspot must stay strictly inside cursor bounds");
    if (isSlot0) {
        Check(ii.xHotspot >= 8 && ii.yHotspot >= 8, "Slot 0 sentinel hotspot must be >= 8 (non-zero)");
    }

    BITMAP bm{};
    if (ii.hbmColor && GetObjectW(ii.hbmColor, sizeof(bm), &bm) > 0) {
        Check(bm.bmWidth == expectedDim && bm.bmHeight == expectedDim && bm.bmBitsPixel == 32,
              "Color bitmap must be expectedDim x expectedDim 32bpp");

        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = bm.bmWidth;
        bi.bmiHeader.biHeight = -bm.bmHeight; // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;

        std::vector<uint8_t> px(static_cast<size_t>(bm.bmWidth) * static_cast<size_t>(bm.bmHeight) * 4u, 0);
        HDC hdc = GetDC(nullptr);
        int lines = GetDIBits(hdc, ii.hbmColor, 0, static_cast<UINT>(bm.bmHeight), px.data(), &bi, DIB_RGB_COLORS);
        ReleaseDC(nullptr, hdc);
        Check(lines == bm.bmHeight, "GetDIBits must read full color bitmap");

        int opaqueCount = 0;
        int darkOpaqueCount = 0;
        int borderOpaqueCount = 0;
        int dirtyZeroAlpha = 0;
        int minOx = bm.bmWidth, maxOx = -1, minOy = bm.bmHeight, maxOy = -1;
        for (int y = 0; y < bm.bmHeight; ++y) {
            for (int x = 0; x < bm.bmWidth; ++x) {
                const uint8_t* p = px.data() + (static_cast<size_t>(y) * static_cast<size_t>(bm.bmWidth) + x) * 4u;
                const uint8_t a = p[3];
                if (a >= 128) {
                    ++opaqueCount;
                    if (p[0] < 90 && p[1] < 90 && p[2] < 90) {
                        ++darkOpaqueCount;
                    }
                    if (x < minOx) minOx = x;
                    if (x > maxOx) maxOx = x;
                    if (y < minOy) minOy = y;
                    if (y > maxOy) maxOy = y;
                    if (x == 0 || y == 0 || x == bm.bmWidth - 1 || y == bm.bmHeight - 1) {
                        ++borderOpaqueCount;
                    }
                }
                if (a == 0 && (p[0] != 0 || p[1] != 0 || p[2] != 0)) {
                    ++dirtyZeroAlpha;
                }
            }
        }
        stats.opaqueCount = opaqueCount;
        stats.darkOpaqueCount = darkOpaqueCount;
        if (maxOx >= minOx && maxOy >= minOy) {
            stats.spanW = maxOx - minOx + 1;
            stats.spanH = maxOy - minOy + 1;
        }
        if (opaqueCount < 20) {
            std::fprintf(stderr, "FAIL: %s opaqueCount=%d (<20)\n", label, opaqueCount);
            ++gFailures;
        }
        if (borderOpaqueCount > 0) {
            std::fprintf(stderr, "FAIL: %s clipped at 1px border! borderOpaqueCount=%d dim=%d hot=(%ld,%ld)\n",
                         label, borderOpaqueCount, expectedDim, expectedHot.x, expectedHot.y);
            ++gFailures;
        }
        if (dirtyZeroAlpha > 0) {
            std::fprintf(stderr, "FAIL: %s has %d non-zero RGB pixels at alpha=0\n", label, dirtyZeroAlpha);
            ++gFailures;
        }
    }

    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    return stats;
}

void TestConfigRoundTrip() {
    wchar_t tmpDir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tmpDir);
    std::wstring path = std::wstring(tmpDir) + L"fc_hw_cursor_test_cfg.json";

    // 1. Legacy JSON without new fields -> defaults must be hardwareCursorMode=false, autoHardwareCursorInRemote=true
    {
        std::ofstream ofs(path, std::ios::trunc);
        ofs << "{ \"preset\": \"mist\", \"arrowSize\": 24.0 }\n";
    }
    fc::ConfigManager legacyMgr(path);
    Check(legacyMgr.Load(), "Legacy config must load");
    Check(legacyMgr.Get().hardwareCursorMode == false, "Legacy default hardwareCursorMode == false");
    Check(legacyMgr.Get().autoHardwareCursorInRemote == true, "Legacy default autoHardwareCursorInRemote == true");
    Check(std::abs(legacyMgr.Get().remoteCursorScale - 0.55f) < 0.01f, "Legacy default remoteCursorScale == 0.55");

    // 2. Round-trip toggled values
    fc::AppConfig next = legacyMgr.Get();
    next.hardwareCursorMode = true;
    next.autoHardwareCursorInRemote = false;
    next.remoteCursorScale = 0.42f;
    legacyMgr.UpdateConfig(next, true);

    fc::ConfigManager reloadMgr(path);
    Check(reloadMgr.Load(), "Saved config must reload");
    Check(reloadMgr.Get().hardwareCursorMode == true, "Reloaded hardwareCursorMode == true");
    Check(reloadMgr.Get().autoHardwareCursorInRemote == false, "Reloaded autoHardwareCursorInRemote == false");
    Check(std::abs(reloadMgr.Get().remoteCursorScale - 0.42f) < 0.01f, "Reloaded remoteCursorScale == 0.42");

    // 3. Out-of-range remoteCursorScale clamping (0.05 -> 0.20, 3.00 -> 2.50)
    fc::AppConfig lowCfg = next;
    lowCfg.remoteCursorScale = 0.05f;
    fc::ConfigManager::ClampConfig(lowCfg);
    Check(std::abs(lowCfg.remoteCursorScale - 0.20f) < 0.001f, "remoteCursorScale 0.05 clamps to 0.20");

    fc::AppConfig highCfg = next;
    highCfg.remoteCursorScale = 3.00f;
    fc::ConfigManager::ClampConfig(highCfg);
    Check(std::abs(highCfg.remoteCursorScale - 2.50f) < 0.001f, "remoteCursorScale 3.00 clamps to 2.50");

    DeleteFileW(path.c_str());
}

void TestMotionStepIntoReuse() {
    fc::MotionEngine engine;
    fc::AppConfig cfg{};
    cfg.sparkParticles = true;
    cfg.slashEffect = true;

    fc::MotionSnapshot snap{};
    snap.trail.reserve(fc::MotionEngine::kMaxShaderTrailPoints);
    snap.sparks.reserve(fc::MotionEngine::kMaxSparks);
    const size_t initTrailCap = snap.trail.capacity();
    const size_t initSparksCap = snap.sparks.capacity();

    // 1. Uninitialized StepInto must clear dirty fields cleanly
    snap.slash = 0.9f;
    snap.morph = 0.8f;
    snap.isIdle = false;
    snap.trail.push_back({ 1.0f, 2.0f, 3.0f, 1.0f });
    snap.sparks.push_back({ 1.0f, 2.0f, 3.0f, 4.0f, 1.0f, 1.0f });
    engine.StepInto(1.0, 1.0f, cfg, true, fc::CursorShape::Arrow, snap);
    Check(snap.isIdle, "Uninitialized StepInto must be idle");
    Check(snap.trail.empty() && snap.sparks.empty(), "Uninitialized StepInto must clear trail & sparks");
    Check(snap.slash == 0.0f && snap.morph == 0.0f, "Uninitialized StepInto must reset scalar fields");

    // 2. Rapid flick generating trail, slash & sparks, followed by full settle into idle
    engine.Reset(100.0f, 500.0f, 10.0, 1.0f);
    double t = 10.0;
    bool sawTrail = false;
    bool sawSparks = false;
    bool sawSlash = false;
    for (int i = 1; i <= 40; ++i) {
        t += 0.008;
        float x = 100.0f + static_cast<float>(i) * 45.0f;
        float y = 500.0f + std::sin(static_cast<float>(i) * 0.25f) * 40.0f;
        engine.PushSample(x, y, t);
        engine.StepInto(t, 1.0f, cfg, true, fc::CursorShape::Arrow, snap);
        if (!snap.trail.empty()) sawTrail = true;
        if (!snap.sparks.empty()) sawSparks = true;
        if (snap.slash > 0.01f) sawSlash = true;
    }
    Check(sawTrail, "StepInto must produce trail during rapid flick");
    Check(sawSparks, "StepInto must produce sparks during rapid flick");
    Check(sawSlash, "StepInto must produce slash during rapid flick");

    for (int i = 0; i < 160; ++i) {
        t += 0.016;
        engine.StepInto(t, 1.0f, cfg, true, fc::CursorShape::Arrow, snap);
    }
    Check(snap.isIdle, "StepInto must settle cleanly to isIdle == true");
    Check(snap.trail.empty(), "Settled StepInto must have empty trail");
    Check(snap.sparks.empty(), "Settled StepInto must have empty sparks");
    Check(snap.slash == 0.0f, "Settled StepInto must reset slash to 0.0f");
    Check(snap.trail.capacity() == initTrailCap, "StepInto steady-state trail must have zero capacity growth");
    Check(snap.sparks.capacity() == initSparksCap, "StepInto steady-state sparks must have zero capacity growth");
    std::printf("[PASS] MotionStepIntoReuse: zero-allocation steady state & clean idle settle verified\n");
}

void TestCpuSdfRasterizerAndLatency(fc::D3DRenderer& renderer) {
    fc::SdfRasterizer& rast = renderer.Rasterizer();

    // 1. SlashLight head halo when showArrow == false (CustomHardware / TrailOnly mode)
    {
        fc::AppConfig cfg{};
        cfg.slashEffect = true;
        cfg.trailStyle = fc::TrailStyle::Comet;
        fc::MotionSnapshot snap{};
        snap.dpiScale = 1.75f;
        snap.headX = 120.0f;
        snap.headY = 120.0f;
        snap.morph = 0.9f;
        snap.slash = 1.0f;
        snap.clickScale = 1.0f;
        snap.masterOpacity = 1.0f;
        snap.trail.push_back({ 120.0f, 120.0f, 8.0f, 0.9f });
        snap.trail.push_back({ 80.0f, 120.0f, 6.0f, 0.7f });

        std::vector<uint8_t> buf(240 * 240 * 4u, 0u);
        fc::RasterTarget rt{};
        rt.bgra = buf.data();
        rt.width = 240;
        rt.height = 240;
        rt.strideBytes = 240 * 4;
        rt.clearBeforeDraw = true;
        rast.RenderToBuffer(rt, snap, cfg, false);

        // Verify pixels ahead of head (+8px along +X) still receive SlashLight glow (not culled by showArrow=false!)
        const uint8_t* aheadPx = buf.data() + (120 * 240 + 128) * 4;
        Check(aheadPx[3] > 20, "SlashLight head halo must render ahead of head even when showArrow == false");
    }

    // 2. Beads mode + SlashLight inter-bead spine continuity across wide bead gap
    {
        fc::AppConfig cfg{};
        cfg.slashEffect = true;
        cfg.trailStyle = fc::TrailStyle::Beads;
        fc::MotionSnapshot snap{};
        snap.dpiScale = 1.5f;
        snap.headX = 200.0f;
        snap.headY = 80.0f;
        snap.morph = 1.0f;
        snap.slash = 1.0f;
        snap.clickScale = 1.0f;
        snap.masterOpacity = 1.0f;
        // Wide 120px gap between bead 0 and bead 1 spanning multiple 16x16 tiles
        snap.trail.push_back({ 200.0f, 80.0f, 6.0f, 1.0f });
        snap.trail.push_back({ 80.0f, 80.0f, 6.0f, 1.0f });

        std::vector<uint8_t> buf(256 * 160 * 4u, 0u);
        fc::RasterTarget rt{};
        rt.bgra = buf.data();
        rt.width = 256;
        rt.height = 160;
        rt.strideBytes = 256 * 4;
        rt.clearBeforeDraw = true;
        rast.RenderToBuffer(rt, snap, cfg, false);

        // Midpoint x=140, y=80 is 60px from both beads — must be lit by inter-bead SlashLight blade!
        const uint8_t* midPx = buf.data() + (80 * 256 + 140) * 4;
        Check(midPx[3] > 40, "Beads + SlashLight inter-bead spine must not break across 16x16 tile boundaries");
    }

    // 3. Per-frame CPU raster latency benchmark (Static 140x140, Normal 320x220 20 nodes, Fast flick 600x320 20 nodes + sparks)
    auto benchCase = [&](const char* label, int w, int h, int nodes, int sparks, int iters) {
        fc::AppConfig cfg{};
        cfg.preset = fc::ThemePreset::Custom;
        cfg.customColorHex = "#000000";
        cfg.customAccentHex = "#FFFFFF";
        cfg.customTrailHex = "#E9E9E9";
        cfg.trailStyle = fc::TrailStyle::Minimal;
        cfg.arrowSize = 33.0f;
        cfg.slashEffect = true;
        cfg.sparkParticles = true;

        fc::MotionSnapshot snap{};
        snap.dpiScale = 1.75f;
        snap.headX = static_cast<float>(w - 50);
        snap.headY = static_cast<float>(h / 2);
        snap.morph = nodes > 0 ? 0.85f : 0.0f;
        snap.arrowAngle = fc::MotionEngine::kRestAngleRad;
        snap.clickScale = 1.0f;
        snap.masterOpacity = 1.0f;
        snap.slash = nodes > 0 ? 0.8f : 0.0f;
        for (int i = 0; i < nodes; ++i) {
            float u = 1.0f - static_cast<float>(i) / static_cast<float>(std::max(1, nodes - 1));
            snap.trail.push_back({
                snap.headX - static_cast<float>(i) * static_cast<float>(w - 100) / static_cast<float>(std::max(1, nodes)),
                snap.headY + std::sin(u * 3.14159f) * 24.0f,
                9.5f * u,
                u
            });
        }
        for (int i = 0; i < sparks; ++i) {
            snap.sparks.push_back({ snap.headX - 30.0f - i * 18.0f, snap.headY + (i % 3 - 1) * 12.0f, 5.0f, 2.0f, 1.8f, 0.85f });
        }

        std::vector<uint8_t> buf(static_cast<size_t>(w) * h * 4u, 0u);
        fc::RasterTarget rt{};
        rt.bgra = buf.data();
        rt.width = w;
        rt.height = h;
        rt.strideBytes = w * 4;
        rt.clearBeforeDraw = true;

        // Warmup
        for (int i = 0; i < 3; ++i) rast.RenderToBuffer(rt, snap, cfg, true);
        auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < iters; ++i) rast.RenderToBuffer(rt, snap, cfg, true);
        auto t1 = std::chrono::steady_clock::now();
        double us = std::chrono::duration<double, std::micro>(t1 - t0).count() / iters;
        std::printf("[BENCH] CPU SDF %-26s (%dx%d, nodes=%d, sparks=%d): %.1f us/frame (%.2f ms)\n",
                    label, w, h, nodes, sparks, us, us / 1000.0);
    };

    benchCase("Static cursor", 140, 140, 0, 0, 40);
    benchCase("Normal move (20 nodes)", 320, 220, 20, 4, 40);
    benchCase("Fast flick (20 nodes)", 600, 320, 20, 12, 30);
    benchCase("Heavy flick (64 nodes)", 700, 360, 64, 16, 20);
}

void TestBakeScenario(
    fc::D3DRenderer& renderer,
    const fc::AppConfig& cfg,
    float dpiScale,
    const char* tag,
    const std::wstring* previewPng = nullptr) {
    std::array<HCURSOR, 16> cursors{};
    std::array<POINT, 16> hotspots{};
    std::array<fc::HardwareCursorBakeMetrics, 16> metrics{};

    auto t0 = std::chrono::steady_clock::now();
    bool ok = renderer.BuildCustomHardwareCursors(cfg, dpiScale, cursors, hotspots, &metrics, previewPng);
    auto t1 = std::chrono::steady_clock::now();
    double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    Check(ok, tag);
    if (!ok) return;

    std::printf("[PASS] %s: 16 slots baked in %.2f ms (slot0 dim=%d hot=%ld,%ld scale=%.3f; Hand dim=%d hot=%ld,%ld; Person dim=%d hot=%ld,%ld scale=%.3f)\n",
                tag, ms,
                metrics[0].dim, hotspots[0].x, hotspots[0].y, metrics[0].appliedScale,
                metrics[1].dim, hotspots[1].x, hotspots[1].y,
                metrics[15].dim, hotspots[15].x, hotspots[15].y, metrics[15].appliedScale);

    for (size_t i = 0; i < 16; ++i) {
        char buf[128]{};
        std::snprintf(buf, sizeof(buf), "%s/slot_%zu", tag, i);
        Check(metrics[i].dim == 128,
              "dim must always be uniform 128 to prevent Windows CursorBaseSize <=64px upscaling jump");
        BitmapStats st = InspectCursorBitmap(cursors[i], metrics[i].dim, hotspots[i], buf, i == 0);

        // Verify linear scaling with 10.0px readable floor (catches accidental bakeScale^2 double-scaling)
        const float safeScale = std::clamp(dpiScale, 0.20f, 4.0f);
        const float scaledL = std::max(cfg.arrowSize * safeScale, 10.0f) * metrics[i].appliedScale;
        if (i == 0 && (cfg.cursorStyle == fc::CursorStyle::Skydive || cfg.cursorStyle == fc::CursorStyle::Classic)) {
            if (static_cast<float>(st.spanH) < scaledL * 0.90f) {
                std::fprintf(stderr, "FAIL: %s linear scale check failed: spanH=%d expected>=%.1f (appliedScale=%.3f)\n",
                             buf, st.spanH, scaledL * 0.90f, metrics[i].appliedScale);
                ++gFailures;
            }
            if (cfg.preset == fc::ThemePreset::Custom && cfg.customColorHex == "#000000" && st.darkOpaqueCount < 8) {
                std::fprintf(stderr, "FAIL: %s dark core swallowed by rim! darkOpaqueCount=%d spanH=%d\n",
                             buf, st.darkOpaqueCount, st.spanH);
                ++gFailures;
            }
        } else if (i == 15 && (cfg.cursorStyle == fc::CursorStyle::Skydive || cfg.cursorStyle == fc::CursorStyle::Classic)) {
            if (static_cast<float>(st.spanW) < scaledL * 0.95f) {
                std::fprintf(stderr, "FAIL: %s Person linear scale check failed: spanW=%d expected>=%.1f (appliedScale=%.3f)\n",
                             buf, st.spanW, scaledL * 0.95f, metrics[i].appliedScale);
                ++gFailures;
            }
        }

        DestroyCursor(cursors[i]);
    }
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    TestConfigRoundTrip();
    TestMotionStepIntoReuse();

    fc::D3DRenderer renderer;
    Check(renderer.InitializeDeviceOnly(), "D3DRenderer::InitializeDeviceOnly must succeed");
    TestCpuSdfRasterizerAndLatency(renderer);

    std::wstring previewPath;
    if (argc >= 2 && argv[1] && argv[1][0] != L'\0') {
        previewPath = argv[1];
    }

    // 1. User's exact live theme: Custom #000000/#FFFFFF/#E9E9E9 Skydive arrowSize=39 @ 100% DPI (exports preview PNG)
    fc::AppConfig userCfg{};
    userCfg.preset = fc::ThemePreset::Custom;
    userCfg.cursorStyle = fc::CursorStyle::Skydive;
    userCfg.trailStyle = fc::TrailStyle::Minimal;
    userCfg.arrowSize = 39.0f;
    userCfg.customColorHex = "#000000";
    userCfg.customAccentHex = "#FFFFFF";
    userCfg.customTrailHex = "#E9E9E9";
    TestBakeScenario(renderer, userCfg, 1.0f, "UserCustom_Skydive_39_dpi1.0",
                     previewPath.empty() ? nullptr : &previewPath);
    if (!previewPath.empty()) {
        Check(GetFileAttributesW(previewPath.c_str()) != INVALID_FILE_ATTRIBUTES,
              "Preview PNG must be written to disk");
    }

    // 2. User theme at 150% DPI (previously would clip Hand & Person with fixed dim/4!)
    TestBakeScenario(renderer, userCfg, 1.5f, "UserCustom_Skydive_39_dpi1.5");

    // 3. Osu style at 150% DPI (previously would clip AppStarting/Person badge with fixed dim/2!)
    fc::AppConfig osuCfg = userCfg;
    osuCfg.preset = fc::ThemePreset::Skydive;
    osuCfg.cursorStyle = fc::CursorStyle::Osu;
    TestBakeScenario(renderer, osuCfg, 1.5f, "Skydive_Osu_39_dpi1.5");

    // 4. Extreme stress: arrowSize=56 (max) @ 200% DPI across Skydive, Classic, Osu
    fc::AppConfig maxCfg = userCfg;
    maxCfg.arrowSize = 56.0f;
    maxCfg.preset = fc::ThemePreset::Mist;
    TestBakeScenario(renderer, maxCfg, 2.0f, "Extreme_Skydive_56_dpi2.0");

    maxCfg.cursorStyle = fc::CursorStyle::Classic;
    TestBakeScenario(renderer, maxCfg, 2.0f, "Extreme_Classic_56_dpi2.0");

    maxCfg.cursorStyle = fc::CursorStyle::Osu;
    TestBakeScenario(renderer, maxCfg, 2.0f, "Extreme_Osu_56_dpi2.0");

    // 5. Minimum size stress: arrowSize=12 @ 100% DPI (verifies slot 0 sentinel >= 8)
    fc::AppConfig minCfg = userCfg;
    minCfg.arrowSize = 12.0f;
    TestBakeScenario(renderer, minCfg, 1.0f, "MinSize_Skydive_12_dpi1.0");

    // 6. Remote hardware cursor scenarios: standard 55% remote scale & extreme 20% lower-bound floor (10px)
    fc::AppConfig remoteCfg = userCfg;
    remoteCfg.arrowSize = 36.0f;
    TestBakeScenario(renderer, remoteCfg, 0.55f, "Remote_UserCustom_36_scale0.55");
    TestBakeScenario(renderer, minCfg, 0.20f, "Remote_ExtremeFloor_12_scale0.20");

    renderer.Shutdown();
    CoUninitialize();

    if (gFailures > 0) {
        std::fprintf(stderr, "hardware_cursor tests FAILED with %d error(s)\n", gFailures);
        return 1;
    }
    std::printf("ALL hardware_cursor tests PASSED (0 failures)\n");
    return 0;
}
