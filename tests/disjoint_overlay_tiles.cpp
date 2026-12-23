#include "../src/config.h"
#include "../src/d3d_renderer.h"
#include "../src/motion_engine.h"
#include "../src/sdf_rasterizer.h"

#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

constexpr float kPi = 3.14159265359f;
int gFailures = 0;
fc::GpuTiles* gGpu = nullptr;

void Check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++gFailures;
    }
}

int AlignUp64(int v) {
    return (v + 63) & ~63;
}

void VerifyDisjointAndBudget(
    const std::vector<RECT>& tiles,
    const RECT& bounds,
    const char* label) {
    Check(!tiles.empty(), label);
    Check(static_cast<int>(tiles.size()) <= fc::D3DRenderer::kMaxOverlayWindows,
          "Tile count must not exceed kMaxOverlayWindows");

    for (size_t i = 0; i < tiles.size(); ++i) {
        const RECT& a = tiles[i];
        Check(a.right > a.left && a.bottom > a.top, "Tile must be non-empty");
        Check(a.left >= bounds.left && a.top >= bounds.top &&
              a.right <= bounds.right && a.bottom <= bounds.bottom,
              "Tile must stay inside clamp bounds");

        const int w = static_cast<int>(a.right - a.left);
        const int h = static_cast<int>(a.bottom - a.top);
        const int64_t alignedArea =
            static_cast<int64_t>(AlignUp64(std::max(w, fc::D3DRenderer::kBaseDibSide))) *
            static_cast<int64_t>(AlignUp64(std::max(h, fc::D3DRenderer::kBaseDibSide)));
        Check(w <= fc::D3DRenderer::kMaxDibSide && h <= fc::D3DRenderer::kMaxDibSide,
              "Tile side must obey kMaxDibSide");
        Check(alignedArea <= fc::D3DRenderer::kMaxDibPixels,
              "Tile 64px-aligned DIB area must strictly obey <= 4.0 MiB");

        for (size_t j = i + 1; j < tiles.size(); ++j) {
            const RECT& b = tiles[j];
            const bool overlaps =
                (a.left < b.right) && (b.left < a.right) &&
                (a.top < b.bottom) && (b.top < a.bottom);
            Check(!overlaps, "Tiles must be strictly pairwise disjoint (zero double-blending seam)");
        }
    }
}

// Renders snap directly into one giant unclipped reference buffer, then renders each disjoint
// tile independently and stitches them into a second buffer. Asserts BIT-FOR-BIT 0-byte diff!
void VerifyBitExactStitch(
    const fc::MotionSnapshot& snap,
    const fc::AppConfig& cfg,
    bool showArrow,
    const RECT& bounds,
    const std::vector<RECT>& tiles,
    const char* label) {
    const LONG x0 = std::max(bounds.left,   static_cast<LONG>(std::floor(snap.minX)) - 2);
    const LONG y0 = std::max(bounds.top,    static_cast<LONG>(std::floor(snap.minY)) - 2);
    const LONG x1 = std::min(bounds.right,  static_cast<LONG>(std::ceil(snap.maxX)) + 2);
    const LONG y1 = std::min(bounds.bottom, static_cast<LONG>(std::ceil(snap.maxY)) + 2);
    const int fullW = static_cast<int>(x1 - x0);
    const int fullH = static_cast<int>(y1 - y0);
    Check(fullW > 0 && fullH > 0, label);
    if (fullW <= 0 || fullH <= 0) return;

    fc::SdfRasterizer rast;
    std::vector<uint8_t> refBuf(static_cast<size_t>(fullW) * static_cast<size_t>(fullH) * 4u, 0u);
    {
        fc::RasterTarget rt{};
        rt.bgra = refBuf.data();
        rt.width = fullW;
        rt.height = fullH;
        rt.strideBytes = fullW * 4;
        rt.originX = static_cast<float>(x0);
        rt.originY = static_cast<float>(y0);
        rt.clearBeforeDraw = false;
        rast.RenderToBuffer(rt, snap, cfg, showArrow);
    }

    std::vector<uint8_t> stitchBuf(static_cast<size_t>(fullW) * static_cast<size_t>(fullH) * 4u, 0u);
    std::vector<uint8_t> tileBuf;
    size_t gpuCells = 0;
    int maxError = 0;
    for (const RECT& t : tiles) {
        const int tw = static_cast<int>(t.right - t.left);
        const int th = static_cast<int>(t.bottom - t.top);
        tileBuf.assign(static_cast<size_t>(tw) * static_cast<size_t>(th) * 4u, 0u);

        fc::RasterTarget rt{};
        rt.bgra = tileBuf.data();
        rt.width = tw;
        rt.height = th;
        rt.strideBytes = tw * 4;
        rt.originX = static_cast<float>(t.left);
        rt.originY = static_cast<float>(t.top);
        rt.clearBeforeDraw = false;
        rast.RenderToBuffer(rt, snap, cfg, showArrow);

        // Keep the exact CPU stitch check below. Also compare live-style
        // cleared targets with the same nonzero origin on real hardware.
        if (gGpu) {
            std::vector<uint8_t> hybrid(tileBuf.size(), 0xff);
            rt.bgra = hybrid.data();
            rt.clearBeforeDraw = true;
            rast.RenderToBuffer(rt, snap, cfg, showArrow, gGpu);
            gpuCells += rast.LastGpuTiles();
            for (size_t i = 0; i < hybrid.size(); ++i)
                maxError = std::max(maxError, std::abs(int(hybrid[i]) - int(tileBuf[i])));
        }

        const int ox = static_cast<int>(t.left - x0);
        const int oy = static_cast<int>(t.top - y0);
        for (int y = 0; y < th; ++y) {
            const uint8_t* srcRow = tileBuf.data() + static_cast<size_t>(y) * static_cast<size_t>(tw) * 4u;
            uint8_t* dstRow = stitchBuf.data() + (static_cast<size_t>(oy + y) * static_cast<size_t>(fullW) + static_cast<size_t>(ox)) * 4u;
            std::memcpy(dstRow, srcRow, static_cast<size_t>(tw) * 4u);
        }
    }

    int diffPixels = 0;
    int nonZeroPixels = 0;
    for (size_t i = 0; i < refBuf.size(); i += 4) {
        if (refBuf[i + 3] > 0) ++nonZeroPixels;
        if (refBuf[i + 0] != stitchBuf[i + 0] ||
            refBuf[i + 1] != stitchBuf[i + 1] ||
            refBuf[i + 2] != stitchBuf[i + 2] ||
            refBuf[i + 3] != stitchBuf[i + 3]) {
            ++diffPixels;
        }
    }

    std::printf("[%s] full=%dx%d tiles=%zu nonZeroPx=%d diffPx=%d\n",
                label, fullW, fullH, tiles.size(), nonZeroPixels, diffPixels);
    Check(nonZeroPixels > 1000, "Test scenario must actually render visible trail pixels");
    Check(diffPixels == 0, "Stitched disjoint tiles must be BIT-FOR-BIT identical to unclipped full render");
    if (gGpu) {
        std::printf("[%s] hybrid GPU cells=%zu max channel error=%d\n", label, gpuCells, maxError);
        Check(gpuCells > 0 && maxError <= 2, "4K hybrid output must match CPU within 2/255");
    }
}

} // namespace

int main(int argc, char** argv) {
    fc::GpuTiles gpu;
    if (argc > 1 && std::strcmp(argv[1], "--require-gpu") == 0) {
        const auto deadline = GetTickCount64() + 8000;
        while (!gpu.Ready() && GetTickCount64() < deadline) Sleep(10);
        if (!gpu.Ready()) {
            std::fprintf(stderr, "Hardware compute device unavailable\n");
            return 1;
        }
        gGpu = &gpu;
    }
    const RECT kScreen4K{ 0, 0, 3840, 2159 };
    const float kDpi4K = 1.75f;

    // 1. Everyday small/medium motion stays single-tile (zero overhead)
    {
        fc::AppConfig cfg{};
        fc::MotionEngine eng;
        eng.Reset(1920.0f, 1080.0f, 0.0, kDpi4K);
        double t = 0.0;
        fc::MotionSnapshot snap{};
        for (int i = 1; i <= 10; ++i) {
            t += 1.0 / 120.0;
            eng.PushSample(1920.0f + i * 18.0f, 1080.0f + i * 8.0f, t);
            snap = eng.Step(t, kDpi4K, cfg, true, fc::CursorShape::Arrow);
        }
        auto tiles = fc::D3DRenderer::ComputeDisjointOverlayTiles(snap, cfg, true, kScreen4K);
        VerifyDisjointAndBudget(tiles, kScreen4K, "everyday-single-tile");
        Check(tiles.size() == 1, "Everyday short motion must use exactly 1 overlay tile");
    }

    // 2. Exact user repro: giant fast C-arc sweep (~1800x1100 on 4K @ 175% DPI)
    {
        fc::AppConfig cfg{};
        cfg.preset = fc::ThemePreset::Mist;
        cfg.trailStyle = fc::TrailStyle::Comet;
        cfg.trailDurationMs = 220.0f;
        cfg.sparkParticles = true;
        cfg.slashEffect = true;

        fc::MotionEngine eng;
        const float cx = 1700.0f, cy = 1080.0f, rx = 920.0f, ry = 560.0f;
        eng.Reset(cx + rx * std::cos(-2.5f), cy + ry * std::sin(-2.5f), 0.0, kDpi4K);
        double t = 0.0;
        fc::MotionSnapshot snap{};
        for (int i = 1; i <= 26; ++i) {
            t += 1.0 / 120.0;
            const float u = static_cast<float>(i) / 26.0f;
            const float ang = -2.5f + u * 4.9f; // sweeps wide C-arc across ~1840x1120 px!
            eng.PushSample(cx + rx * std::cos(ang), cy + ry * std::sin(ang), t);
            snap = eng.Step(t, kDpi4K, cfg, true, fc::CursorShape::Arrow);
        }
        auto tiles = fc::D3DRenderer::ComputeDisjointOverlayTiles(snap, cfg, true, kScreen4K);
        VerifyDisjointAndBudget(tiles, kScreen4K, "4k-fast-c-arc");
        Check(tiles.size() >= 2 && tiles.size() <= 8, "Wide 4K C-arc must partition cleanly into 2..8 disjoint tiles");
        VerifyBitExactStitch(snap, cfg, true, kScreen4K, tiles, "4k-fast-c-arc");
    }

    // 3. Extreme full-4K corner-to-corner diagonal whip (~3500x1950 with Fluid trail + sparks + slash)
    {
        fc::AppConfig cfg{};
        cfg.preset = fc::ThemePreset::Skydive;
        cfg.trailStyle = fc::TrailStyle::Fluid;
        cfg.trailDurationMs = 260.0f;
        cfg.sparkParticles = true;
        cfg.slashEffect = true;

        fc::MotionEngine eng;
        eng.Reset(160.0f, 120.0f, 0.0, kDpi4K);
        double t = 0.0;
        fc::MotionSnapshot snap{};
        for (int i = 1; i <= 24; ++i) {
            t += 1.0 / 120.0;
            const float u = static_cast<float>(i) / 24.0f;
            const float x = 160.0f + 3480.0f * u;
            const float y = 120.0f + 1900.0f * u + std::sin(u * kPi) * 260.0f;
            eng.PushSample(x, y, t);
            snap = eng.Step(t, kDpi4K, cfg, true, fc::CursorShape::Arrow);
        }
        auto tiles = fc::D3DRenderer::ComputeDisjointOverlayTiles(snap, cfg, true, kScreen4K);
        VerifyDisjointAndBudget(tiles, kScreen4K, "4k-full-diagonal-fluid");
        VerifyBitExactStitch(snap, cfg, true, kScreen4K, tiles, "4k-full-diagonal-fluid");
    }

    // 4. Full-4K horizontal streak (~3400x180): must fit in 1 single tile with kMaxDibSide=4096
    {
        fc::AppConfig cfg{};
        cfg.trailStyle = fc::TrailStyle::Neon;
        cfg.trailDurationMs = 220.0f;
        cfg.sparkParticles = false;

        fc::MotionEngine eng;
        eng.Reset(200.0f, 1080.0f, 0.0, kDpi4K);
        double t = 0.0;
        fc::MotionSnapshot snap{};
        for (int i = 1; i <= 20; ++i) {
            t += 1.0 / 120.0;
            const float u = static_cast<float>(i) / 20.0f;
            eng.PushSample(200.0f + 3400.0f * u, 1080.0f, t);
            snap = eng.Step(t, kDpi4K, cfg, true, fc::CursorShape::Arrow);
        }
        auto tiles = fc::D3DRenderer::ComputeDisjointOverlayTiles(snap, cfg, true, kScreen4K);
        VerifyDisjointAndBudget(tiles, kScreen4K, "4k-horizontal-streak");
        Check(tiles.size() == 1, "Full-4K horizontal streak fits <=4 MiB and should use 1 single tile");
        VerifyBitExactStitch(snap, cfg, true, kScreen4K, tiles, "4k-horizontal-streak");
    }

    // 5. Beads style + click ripple across wide curved sweep
    {
        fc::AppConfig cfg{};
        cfg.trailStyle = fc::TrailStyle::Beads;
        cfg.trailDurationMs = 240.0f;
        cfg.clickPulse = true;
        cfg.slashEffect = true;

        fc::MotionEngine eng;
        eng.Reset(400.0f, 300.0f, 0.0, kDpi4K);
        eng.OnMouseButton(true, 400.0f, 300.0f, 0.01);
        double t = 0.0;
        fc::MotionSnapshot snap{};
        for (int i = 1; i <= 22; ++i) {
            t += 1.0 / 120.0;
            const float u = static_cast<float>(i) / 22.0f;
            eng.PushSample(400.0f + 2200.0f * u, 300.0f + 1350.0f * u * u, t);
            snap = eng.Step(t, kDpi4K, cfg, true, fc::CursorShape::Arrow);
        }
        auto tiles = fc::D3DRenderer::ComputeDisjointOverlayTiles(snap, cfg, true, kScreen4K);
        VerifyDisjointAndBudget(tiles, kScreen4K, "4k-beads-click");
        VerifyBitExactStitch(snap, cfg, true, kScreen4K, tiles, "4k-beads-click");
    }

    if (gFailures == 0) {
        std::printf("PASS: all disjoint overlay tile tests passed (0 failures)\n");
        return 0;
    }
    std::fprintf(stderr, "TOTAL FAILURES: %d\n", gFailures);
    return 1;
}
