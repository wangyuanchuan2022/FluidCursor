#pragma once

#include "config.h"
#include "motion_engine.h"
#include "sdf_rasterizer.h"

#include <Windows.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace fc {

struct MonitorDesc {
    HMONITOR hMonitor = nullptr;
    RECT bounds{};           // Physical virtual screen coordinates (inset 1px on auto-hide taskbar/bottom edge)
    RECT rawBounds{};        // Full physical monitor bounds
    float dpiScale = 1.0f;
    float refreshHz = 60.0f;
};

struct HardwareCursorBakeMetrics {
    int dim = 128;
    POINT hotspot{ 0, 0 };
    float appliedScale = 1.0f;
};

// Pure CPU 16x16 tile-culled SDF + movable WS_EX_LAYERED (UpdateLayeredWindow) renderer.
// Uses 1 overlay HWND for everyday motion and lazily partitions giant 4K sweeps into up to 8
// strictly disjoint tight strip windows sharing a single <=4 MiB DIBSection (0 clipping, 0 seams, <15 MB Commit).
class D3DRenderer {
public:
    static constexpr int kMaxDibPixels      = 1048576; // 4.0 MiB hard single-DIB Commit ceiling
    static constexpr int kMaxDibSide        = 4096;    // Supports full 4K horizontal/vertical strips
    static constexpr int kBaseDibSide       = 256;     // Idle/everyday pooled DIB dimension (256 KB)
    static constexpr int kMaxOverlayWindows = 8;       // Covers full 4K (3840x2160) with <=4 MiB/tile

    D3DRenderer();
    ~D3DRenderer();

    // Pure geometry helper: partitions snap's clamped dirty region into strictly disjoint,
    // non-overlapping screen-space RECTs (each <= maxTilePixels) with zero trail clipping.
    static std::vector<RECT> ComputeDisjointOverlayTiles(
        const MotionSnapshot& snap,
        const AppConfig& cfg,
        bool showArrow,
        const RECT& clampBounds,
        int maxTilePixels = kMaxDibPixels,
        int maxTileSide = kMaxDibSide,
        int maxTiles = kMaxOverlayWindows);

    // Headless initialization (does NOT create any HWND; used by offline --render-* CLI & unit tests)
    bool InitializeDeviceOnly();

    // Render-thread live overlay window lifecycle (overlay HWND strictly owned by render thread)
    bool InitializeOverlayWindow(HINSTANCE hInstance, bool excludeFromCapture = false);
    void DestroyOverlayWindow();
    void Shutdown();

    // Refresh monitor DPI/refresh/bounds cache (call on display/DPI/workarea change on render thread)
    void RefreshMonitorCache();

    // Render-thread window policy updates (zero cross-thread Win32k contention)
    void SetCaptureExclusion(bool excludeFromCapture);
    void RefreshOverlayTopmost();

    // Shrink pooled DIBSection back to 256x256 (256 KB) when idle
    void TrimIdleMemory();

    // Render one frame directly into pooled 32bpp premultiplied DIBSection and commit via UpdateLayeredWindow.
    bool RenderFrame(
        const MotionSnapshot& snap,
        const AppConfig& cfg,
        bool showArrow,
        bool visible,
        bool forceSubmit = false);

    // CPU-synthesize all 16 standard Windows system cursor slots (Arrow..Person) as 32bpp Straight-Alpha
    // ARGB hardware HCURSOR handles using the exact same SDF engine for physical 0.0ms latency.
    bool BuildCustomHardwareCursors(
        const AppConfig& cfg,
        float dpiScale,
        std::array<HCURSOR, 16>& outCursors,
        std::array<POINT, 16>& outHotspots,
        std::array<HardwareCursorBakeMetrics, 16>* outMetrics = nullptr,
        const std::wstring* debugPreviewPngPath = nullptr);

    // Query DPI scale and native refresh rate of the monitor containing point
    float GetDpiScaleAt(POINT pt) const;
    float GetRefreshHzAt(POINT pt) const;

    // Retrieve active overlay HWNDs (for Z-order occlusion checks)
    const std::vector<HWND>& GetOverlayWindows() const { return overlayHwnds_; }

    // Offline visual verification sheets (pure CPU SDF -> WIC PNG)
    bool RenderVerificationSheet(const std::wstring& outPngPath, const AppConfig& cfg);
    bool RenderShapesShowcase(const std::wstring& outPngPath, const AppConfig& cfg);
    bool RenderRecoveryShowcase(const std::wstring& outPngPath, const AppConfig& cfg);

    // Direct access for unit-test benchmarking
    SdfRasterizer& Rasterizer() { return rasterizer_; }

private:
    static LRESULT CALLBACK OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static bool RegisterOverlayClass(HINSTANCE hInstance);

    HWND CreateSingleOverlayWindow();
    bool EnsureOverlayWindowCount(size_t count);
    bool EnsureDibCapacity(int reqW, int reqH);
    void ReleaseDib();
    void SubmitTransparentOneByOne(size_t windowIdx);
    void SubmitAllTransparent();

    SdfRasterizer rasterizer_;
    std::vector<MonitorDesc> monitors_;
    RECT virtualBounds_{ 0, 0, 1920, 1080 };

    HINSTANCE hInstance_ = nullptr;
    std::vector<HWND> overlayHwnds_;
    std::vector<bool> overlayHasContent_;
    std::vector<bool> overlayCommittedBlank_;
    HDC screenDC_ = nullptr;
    HDC memDC_ = nullptr;
    HBITMAP dibBitmap_ = nullptr;
    HGDIOBJ oldBitmap_ = nullptr;
    uint8_t* dibBits_ = nullptr;
    int dibW_ = 0;
    int dibH_ = 0;

    bool excludeFromCapture_ = false;
    ULONGLONG smallDemandSinceMs_ = 0;

    // Fast move-only cache: when slow-moving a static resting cursor (morph==0, no trail/sparks/click),
    // the rendered DIB is 100% pixel-identical; UpdateLayeredWindow moves pptDst alone in ~20 us!
    struct StaticBitmapKey {
        bool valid = false;
        int currShape = -1;
        CursorStyle cursorStyle = CursorStyle::Skydive;
        TrailStyle trailStyle = TrailStyle::Comet;
        ThemePreset preset = ThemePreset::Mist;
        float arrowSize = 0.0f;
        float arrowOpacity = 0.0f;
        float glowStrength = 0.0f;
        float dpiScale = 0.0f;
        float clickScale = 0.0f;
        float arrowAngle = 0.0f;
        int w = 0;
        int h = 0;
        float relHeadX = 0.0f;
        float relHeadY = 0.0f;
        std::string customColorHex;
        std::string customAccentHex;
        std::string customTrailHex;
    } staticCache_;
};

} // namespace fc
