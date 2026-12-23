#include "d3d_renderer.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>

using Microsoft::WRL::ComPtr;

namespace fc {

namespace {

constexpr wchar_t kOverlayClassName[] = L"FluidCursorOverlayClass";
constexpr DWORD kZbidUIAccess = 2;

using CreateWindowInBandFn = HWND(WINAPI*)(
    DWORD dwExStyle,
    LPCWSTR lpClassName,
    LPCWSTR lpWindowName,
    DWORD dwStyle,
    int X, int Y, int nWidth, int nHeight,
    HWND hWndParent,
    HMENU hMenu,
    HINSTANCE hInstance,
    LPVOID lpParam,
    DWORD dwBand);

bool CurrentProcessHasUIAccess() {
    HANDLE hToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken)) {
        return false;
    }
    DWORD uiAccess = 0;
    DWORD retLen = 0;
    bool has = (GetTokenInformation(hToken, TokenUIAccess, &uiAccess, sizeof(uiAccess), &retLen) && uiAccess != 0);
    CloseHandle(hToken);
    return has;
}

float QueryMonitorDpiScale(HMONITOR hMon) {
    UINT dpiX = 96, dpiY = 96;
    if (SUCCEEDED(GetDpiForMonitor(hMon, MDT_EFFECTIVE_DPI, &dpiX, &dpiY)) && dpiX >= 72) {
        return static_cast<float>(dpiX) / 96.0f;
    }
    return 1.0f;
}

float QueryMonitorRefreshHz(HMONITOR hMon) {
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hMon, &mi)) {
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1) {
            return std::clamp(static_cast<float>(dm.dmDisplayFrequency), 30.0f, 360.0f);
        }
    }
    return 60.0f;
}

struct AutoHideTaskbarInfo {
    bool enabled = false;
    UINT edge = ABE_BOTTOM;
    HMONITOR hMon = nullptr;
};

// Pure local Win32 geometry check (zero Explorer RPC) to preserve 1px auto-hide taskbar trigger edge.
AutoHideTaskbarInfo QueryAutoHideTaskbar() {
    AutoHideTaskbarInfo info{};
    HWND tb = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (!tb) return info;

    HMONITOR mon = MonitorFromWindow(tb, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    RECT tbRc{};
    if (!GetMonitorInfoW(mon, &mi) || !GetWindowRect(tb, &tbRc)) {
        return info;
    }

    const bool workEqualsMonitor =
        (mi.rcWork.left == mi.rcMonitor.left) &&
        (mi.rcWork.top == mi.rcMonitor.top) &&
        (mi.rcWork.right == mi.rcMonitor.right) &&
        (mi.rcWork.bottom == mi.rcMonitor.bottom);
    const LONG tbW = tbRc.right - tbRc.left;
    const LONG tbH = tbRc.bottom - tbRc.top;
    if (!workEqualsMonitor && tbW > 8 && tbH > 8) {
        return info;
    }

    info.enabled = true;
    info.hMon = mon;
    const LONG monW = mi.rcMonitor.right - mi.rcMonitor.left;
    const LONG monH = mi.rcMonitor.bottom - mi.rcMonitor.top;
    const LONG cx = (tbRc.left + tbRc.right) / 2;
    const LONG cy = (tbRc.top + tbRc.bottom) / 2;
    if (tbH < tbW) {
        info.edge = (cy < mi.rcMonitor.top + monH / 2) ? ABE_TOP : ABE_BOTTOM;
    } else {
        info.edge = (cx < mi.rcMonitor.left + monW / 2) ? ABE_LEFT : ABE_RIGHT;
    }
    return info;
}

bool SaveBGRA32ToPng(const std::wstring& path, UINT width, UINT height, const std::vector<uint8_t>& bgra) {
    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(
        CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return false;

    ComPtr<IWICStream> stream;
    hr = factory->CreateStream(&stream);
    if (FAILED(hr)) return false;
    hr = stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
    if (FAILED(hr)) return false;

    ComPtr<IWICBitmapEncoder> encoder;
    hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    if (FAILED(hr)) return false;
    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr)) return false;

    ComPtr<IWICBitmapFrameEncode> frame;
    hr = encoder->CreateNewFrame(&frame, nullptr);
    if (FAILED(hr)) return false;
    hr = frame->Initialize(nullptr);
    if (FAILED(hr)) return false;
    hr = frame->SetSize(width, height);
    if (FAILED(hr)) return false;

    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    hr = frame->SetPixelFormat(&fmt);
    if (FAILED(hr)) return false;

    hr = frame->WritePixels(
        height,
        width * 4,
        static_cast<UINT>(bgra.size()),
        const_cast<BYTE*>(bgra.data()));
    if (FAILED(hr)) return false;

    hr = frame->Commit();
    if (FAILED(hr)) return false;
    return SUCCEEDED(encoder->Commit());
}

struct ShapeNormBounds {
    float minX;
    float maxX;
    float minY;
    float maxY;
};

ShapeNormBounds ComputeNormalizedShapeBounds(CursorShape shape, CursorStyle style) {
    auto arrowBase = [&]() -> ShapeNormBounds {
        switch (style) {
        case CursorStyle::Classic: return { -0.08f, 0.74f, -0.08f, 1.12f };
        case CursorStyle::Osu:     return { -0.50f, 0.50f, -0.50f, 0.50f };
        case CursorStyle::Dot:     return { -0.30f, 0.30f, -0.30f, 0.30f };
        default:                   return { -0.08f, 0.80f, -0.08f, 1.08f };
        }
    };
    auto unionBounds = [](ShapeNormBounds a, ShapeNormBounds b) -> ShapeNormBounds {
        return {
            std::min(a.minX, b.minX),
            std::max(a.maxX, b.maxX),
            std::min(a.minY, b.minY),
            std::max(a.maxY, b.maxY)
        };
    };

    const bool centeredStyle = (style == CursorStyle::Osu || style == CursorStyle::Dot);
    switch (shape) {
    case CursorShape::Arrow:
        return arrowBase();
    case CursorShape::AppStarting: {
        float cx = centeredStyle ? 0.62f : 0.84f;
        float cy = centeredStyle ? 0.52f : 0.58f;
        return unionBounds(arrowBase(), { cx - 0.27f, cx + 0.27f, cy - 0.27f, cy + 0.27f });
    }
    case CursorShape::Help:
    case CursorShape::Pin:
    case CursorShape::Person: {
        float cx = centeredStyle ? 0.66f : 0.92f;
        float cy = centeredStyle ? 0.54f : 0.62f;
        return unionBounds(arrowBase(), { cx - 0.22f, cx + 0.22f, cy - 0.30f, cy + 0.32f });
    }
    case CursorShape::Hand:
        return { -0.41f, 0.72f, -0.05f, 1.04f };
    case CursorShape::IBeam:
        return { -0.28f, 0.28f, -0.56f, 0.56f };
    case CursorShape::ResizeH:
        return { -0.53f, 0.53f, -0.26f, 0.26f };
    case CursorShape::ResizeV:
        return { -0.26f, 0.26f, -0.53f, 0.53f };
    case CursorShape::ResizeNWSE:
    case CursorShape::ResizeNESW:
        return { -0.46f, 0.46f, -0.46f, 0.46f };
    case CursorShape::Cross:
        return { -0.54f, 0.54f, -0.54f, 0.54f };
    case CursorShape::MoveAll:
        return { -0.58f, 0.58f, -0.58f, 0.58f };
    case CursorShape::Wait:
        return { -0.46f, 0.46f, -0.46f, 0.46f };
    case CursorShape::No:
        return { -0.47f, 0.47f, -0.47f, 0.47f };
    case CursorShape::UpArrow:
        return { -0.36f, 0.36f, -0.04f, 1.04f };
    default:
        return { -0.60f, 0.60f, -0.60f, 0.60f };
    }
}

HCURSOR CreateStraightAlphaHardwareCursor(int dim, int hotX, int hotY, const uint8_t* straightBgra) {
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(BITMAPV5HEADER);
    bi.bV5Width = dim;
    bi.bV5Height = -dim;
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask   = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask  = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;

    void* bits = nullptr;
    HDC screenDC = GetDC(nullptr);
    HBITMAP hColor = CreateDIBSection(
        screenDC, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screenDC);
    if (!hColor || !bits) {
        if (hColor) DeleteObject(hColor);
        return nullptr;
    }
    std::memcpy(bits, straightBgra, static_cast<size_t>(dim) * static_cast<size_t>(dim) * 4u);

    const size_t maskStride = static_cast<size_t>(((dim + 15) / 16) * 2);
    std::vector<uint8_t> zeroMask(maskStride * static_cast<size_t>(dim), 0u);
    HBITMAP hMask = CreateBitmap(dim, dim, 1, 1, zeroMask.data());
    if (!hMask) {
        DeleteObject(hColor);
        return nullptr;
    }

    ICONINFO ii{};
    ii.fIcon = FALSE;
    ii.xHotspot = static_cast<DWORD>(std::clamp(hotX, 0, dim - 1));
    ii.yHotspot = static_cast<DWORD>(std::clamp(hotY, 0, dim - 1));
    ii.hbmMask = hMask;
    ii.hbmColor = hColor;

    using SetThreadCursorCreationScalingFn = UINT(WINAPI*)(UINT);
    static const SetThreadCursorCreationScalingFn setCursorScaling = []() -> SetThreadCursorCreationScalingFn {
        HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
        return hUser32
            ? reinterpret_cast<SetThreadCursorCreationScalingFn>(GetProcAddress(hUser32, "SetThreadCursorCreationScaling"))
            : nullptr;
    }();
    UINT prevScaling = 0;
    if (setCursorScaling) {
        prevScaling = setCursorScaling(1u /* CURSOR_CREATION_SCALING_NONE */);
    }
    HCURSOR hCur = reinterpret_cast<HCURSOR>(CreateIconIndirect(&ii));
    if (setCursorScaling && prevScaling != 0) {
        setCursorScaling(prevScaling);
    }
    DeleteObject(hMask);
    DeleteObject(hColor);
    return hCur;
}

inline int AlignUp64(int v) noexcept {
    return (v + 63) & ~63;
}

} // namespace

D3DRenderer::D3DRenderer() = default;

D3DRenderer::~D3DRenderer() {
    Shutdown();
}

LRESULT CALLBACK D3DRenderer::OverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_NCHITTEST:
        return HTTRANSPARENT;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_ERASEBKGND:
        return 1;
    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

bool D3DRenderer::RegisterOverlayClass(HINSTANCE hInstance) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = OverlayWndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = kOverlayClassName;
    ATOM atom = RegisterClassExW(&wc);
    return atom != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
}

void D3DRenderer::RefreshMonitorCache() {
    struct MonEntry {
        HMONITOR hMon;
        RECT rect;
    };
    std::vector<MonEntry> found;
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR hMon, HDC, LPRECT lprc, LPARAM data) -> BOOL {
            auto* vec = reinterpret_cast<std::vector<MonEntry>*>(data);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(hMon, &mi)) {
                vec->push_back({ hMon, mi.rcMonitor });
            } else if (lprc) {
                vec->push_back({ hMon, *lprc });
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&found));

    const AutoHideTaskbarInfo autoHideTb = QueryAutoHideTaskbar();

    monitors_.clear();
    monitors_.reserve(found.size());
    bool first = true;
    RECT uRect{ 0, 0, 1920, 1080 };

    for (auto entry : found) {
        RECT raw = entry.rect;
        RECT safe = entry.rect;
        if (autoHideTb.enabled && (autoHideTb.hMon == nullptr || autoHideTb.hMon == entry.hMon)) {
            switch (autoHideTb.edge) {
            case ABE_TOP:    safe.top    += 1; break;
            case ABE_LEFT:   safe.left   += 1; break;
            case ABE_RIGHT:  safe.right  -= 1; break;
            case ABE_BOTTOM:
            default:         safe.bottom -= 1; break;
            }
        } else {
            safe.bottom -= 1;
        }
        if (safe.right <= safe.left || safe.bottom <= safe.top) continue;

        MonitorDesc desc{};
        desc.hMonitor = entry.hMon;
        desc.rawBounds = raw;
        desc.bounds = safe;
        desc.dpiScale = QueryMonitorDpiScale(entry.hMon);
        desc.refreshHz = QueryMonitorRefreshHz(entry.hMon);
        monitors_.push_back(desc);

        if (first) {
            uRect = safe;
            first = false;
        } else {
            uRect.left   = std::min(uRect.left,   safe.left);
            uRect.top    = std::min(uRect.top,    safe.top);
            uRect.right  = std::max(uRect.right,  safe.right);
            uRect.bottom = std::max(uRect.bottom, safe.bottom);
        }
    }

    virtualBounds_ = uRect;
}

bool D3DRenderer::InitializeDeviceOnly() {
    // Strictly headless: never creates an HWND (safe for offline --render-* CLI & unit tests)
    RefreshMonitorCache();
    return true;
}

HWND D3DRenderer::CreateSingleOverlayWindow() {
    if (!hInstance_) return nullptr;

    CreateWindowInBandFn createInBand = nullptr;
    if (CurrentProcessHasUIAccess()) {
        HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
        if (hUser32) {
            createInBand = reinterpret_cast<CreateWindowInBandFn>(
                GetProcAddress(hUser32, "CreateWindowInBand"));
        }
    }

    // Standard UpdateLayeredWindow style (NO WS_EX_NOREDIRECTIONBITMAP, NO SetLayeredWindowAttributes!)
    const DWORD exStyle = WS_EX_LAYERED |
                          WS_EX_TRANSPARENT |
                          WS_EX_TOPMOST |
                          WS_EX_TOOLWINDOW |
                          WS_EX_NOACTIVATE;

    const int initX = monitors_.empty() ? 0 : monitors_[0].bounds.left;
    const int initY = monitors_.empty() ? 0 : monitors_[0].bounds.top;

    HWND hwnd = nullptr;
    if (createInBand) {
        hwnd = createInBand(
            exStyle,
            kOverlayClassName,
            L"FluidCursorOverlay",
            WS_POPUP,
            initX, initY, 1, 1,
            nullptr, nullptr, hInstance_, nullptr,
            kZbidUIAccess);
    }
    if (!hwnd) {
        hwnd = CreateWindowExW(
            exStyle,
            kOverlayClassName,
            L"FluidCursorOverlay",
            WS_POPUP,
            initX, initY, 1, 1,
            nullptr, nullptr, hInstance_, nullptr);
    }
    if (!hwnd) return nullptr;

    SetPropW(hwnd, L"NonRudeHWND", reinterpret_cast<HANDLE>(TRUE));
    const BOOL excludeFromPeek = TRUE;
    DwmSetWindowAttribute(hwnd, DWMWA_EXCLUDED_FROM_PEEK, &excludeFromPeek, sizeof(excludeFromPeek));

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif
    if (excludeFromCapture_) {
        SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);
    }

    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    SetWindowPos(
        hwnd, HWND_TOPMOST,
        initX, initY, 1, 1,
        SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER);
    return hwnd;
}

bool D3DRenderer::EnsureOverlayWindowCount(size_t count) {
    const size_t clamped = std::min(count, static_cast<size_t>(kMaxOverlayWindows));
    while (overlayHwnds_.size() < clamped) {
        HWND hwnd = CreateSingleOverlayWindow();
        if (!hwnd) {
            return !overlayHwnds_.empty();
        }
        overlayHwnds_.push_back(hwnd);
        overlayHasContent_.push_back(false);
        overlayCommittedBlank_.push_back(false);
        SubmitTransparentOneByOne(overlayHwnds_.size() - 1);
    }
    return overlayHwnds_.size() >= clamped;
}

bool D3DRenderer::InitializeOverlayWindow(HINSTANCE hInstance, bool excludeFromCapture) {
    DestroyOverlayWindow();
    RefreshMonitorCache();

    if (!RegisterOverlayClass(hInstance)) {
        return false;
    }

    hInstance_ = hInstance;
    excludeFromCapture_ = excludeFromCapture;

    screenDC_ = GetDC(nullptr);
    memDC_ = CreateCompatibleDC(screenDC_);
    if (!screenDC_ || !memDC_ || !EnsureDibCapacity(kBaseDibSide, kBaseDibSide)) {
        DestroyOverlayWindow();
        return false;
    }

    if (!EnsureOverlayWindowCount(1)) {
        DestroyOverlayWindow();
        return false;
    }
    return true;
}

void D3DRenderer::SetCaptureExclusion(bool excludeFromCapture) {
    if (excludeFromCapture == excludeFromCapture_) return;
    excludeFromCapture_ = excludeFromCapture;
#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif
    for (HWND hwnd : overlayHwnds_) {
        if (hwnd && IsWindow(hwnd)) {
            SetWindowDisplayAffinity(hwnd, excludeFromCapture ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE);
        }
    }
}

void D3DRenderer::RefreshOverlayTopmost() {
    for (HWND hwnd : overlayHwnds_) {
        if (hwnd && IsWindow(hwnd)) {
            SetWindowPos(
                hwnd, HWND_TOPMOST,
                0, 0, 0, 0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS);
        }
    }
}

void D3DRenderer::ReleaseDib() {
    if (memDC_ && oldBitmap_) {
        SelectObject(memDC_, oldBitmap_);
        oldBitmap_ = nullptr;
    }
    if (dibBitmap_) {
        DeleteObject(dibBitmap_);
        dibBitmap_ = nullptr;
    }
    dibBits_ = nullptr;
    dibW_ = 0;
    dibH_ = 0;
    smallDemandSinceMs_ = 0;
}

bool D3DRenderer::EnsureDibCapacity(int reqW, int reqH) {
    if (!memDC_ || reqW <= 0 || reqH <= 0) return false;
    if (dibBitmap_ && dibBits_ && reqW <= dibW_ && reqH <= dibH_) {
        return true;
    }

    // Determine 64px-aligned dimensions strictly obeying dibW * dibH <= kMaxDibPixels (<= 4.0 MiB!)
    // Prefer preserving existing capacity along the other axis if the combined area still fits <= 4.0 MiB,
    // preventing GDI reallocation churn when multi-tile frames mix aspect ratios.
    int desiredW = std::min(kMaxDibSide, AlignUp64(std::max(reqW, kBaseDibSide)));
    int desiredH = std::min(kMaxDibSide, AlignUp64(std::max(reqH, kBaseDibSide)));
    if (dibW_ > 0 && dibH_ > 0) {
        const int growW = std::max(desiredW, dibW_);
        const int growH = std::max(desiredH, dibH_);
        if (static_cast<int64_t>(growW) * static_cast<int64_t>(growH) <= kMaxDibPixels) {
            desiredW = growW;
            desiredH = growH;
        }
    }

    int nextW = desiredW;
    int maxAlignedH = (kMaxDibPixels / nextW) & ~63;
    if (maxAlignedH < 64) maxAlignedH = 64;
    int nextH = std::min(std::min(kMaxDibSide, maxAlignedH), desiredH);

    ReleaseDib();

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = nextW;
    bi.bmiHeader.biHeight = -nextH; // top-down 32bpp BGRA
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(memDC_, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp || !bits) {
        if (bmp) DeleteObject(bmp);
        return false;
    }
    oldBitmap_ = SelectObject(memDC_, bmp);
    dibBitmap_ = bmp;
    dibBits_ = static_cast<uint8_t*>(bits);
    dibW_ = nextW;
    dibH_ = nextH;
    std::memset(dibBits_, 0, static_cast<size_t>(dibW_) * static_cast<size_t>(dibH_) * 4u);
    return true;
}

void D3DRenderer::TrimIdleMemory() {
    gpu_.Trim();
    if (dibBitmap_ && (dibW_ > kBaseDibSide || dibH_ > kBaseDibSide)) {
        ReleaseDib();
        EnsureDibCapacity(kBaseDibSide, kBaseDibSide);
    }
}

void D3DRenderer::SubmitTransparentOneByOne(size_t windowIdx) {
    if (windowIdx >= overlayHwnds_.size()) return;
    HWND hwnd = overlayHwnds_[windowIdx];
    if (!hwnd || !IsWindow(hwnd) || !memDC_ || !dibBits_) return;
    dibBits_[0] = dibBits_[1] = dibBits_[2] = dibBits_[3] = 0;

    POINT ptDst{
        monitors_.empty() ? 0 : monitors_[0].bounds.left,
        monitors_.empty() ? 0 : monitors_[0].bounds.top
    };
    POINT ptSrc{ 0, 0 };
    SIZE sz{ 1, 1 };
    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.SourceConstantAlpha = 255;
    bf.AlphaFormat = AC_SRC_ALPHA;
    UpdateLayeredWindow(hwnd, screenDC_, &ptDst, &sz, memDC_, &ptSrc, 0, &bf, ULW_ALPHA);
    overlayHasContent_[windowIdx] = false;
    overlayCommittedBlank_[windowIdx] = true;
    if (windowIdx == 0) {
        staticCache_.valid = false;
    }
}

void D3DRenderer::SubmitAllTransparent() {
    for (size_t i = 0; i < overlayHwnds_.size(); ++i) {
        if (overlayHasContent_[i] || !overlayCommittedBlank_[i]) {
            SubmitTransparentOneByOne(i);
        }
    }
}

void D3DRenderer::DestroyOverlayWindow() {
    ReleaseDib();
    if (memDC_) {
        DeleteDC(memDC_);
        memDC_ = nullptr;
    }
    if (screenDC_) {
        ReleaseDC(nullptr, screenDC_);
        screenDC_ = nullptr;
    }
    for (HWND hwnd : overlayHwnds_) {
        if (hwnd && IsWindow(hwnd)) {
            RemovePropW(hwnd, L"NonRudeHWND");
            DestroyWindow(hwnd);
        }
    }
    overlayHwnds_.clear();
    overlayHasContent_.clear();
    overlayCommittedBlank_.clear();
    hInstance_ = nullptr;
    staticCache_.valid = false;
}

void D3DRenderer::Shutdown() {
    gpu_.Disable();
    DestroyOverlayWindow();
    monitors_.clear();
}

std::vector<RECT> D3DRenderer::ComputeDisjointOverlayTiles(
    const MotionSnapshot& snap,
    const AppConfig& cfg,
    bool showArrow,
    const RECT& clampBounds,
    int maxTilePixels,
    int maxTileSide,
    int maxTiles) {

    std::vector<RECT> result;
    if (maxTilePixels < 64 * 64 || maxTileSide < 64 || maxTiles < 1) {
        return result;
    }

    const LONG x0 = std::max(clampBounds.left,   static_cast<LONG>(std::floor(snap.minX)) - 2);
    const LONG y0 = std::max(clampBounds.top,    static_cast<LONG>(std::floor(snap.minY)) - 2);
    const LONG x1 = std::min(clampBounds.right,  static_cast<LONG>(std::ceil(snap.maxX)) + 2);
    const LONG y1 = std::min(clampBounds.bottom, static_cast<LONG>(std::ceil(snap.maxY)) + 2);
    if (x1 <= x0 || y1 <= y0) {
        return result;
    }

    auto alignedArea = [](const RECT& r) -> int64_t {
        const LONG rw = r.right - r.left;
        const LONG rh = r.bottom - r.top;
        if (rw <= 0 || rh <= 0) return 0;
        const int aw = AlignUp64(std::max<int>(static_cast<int>(rw), kBaseDibSide));
        const int ah = AlignUp64(std::max<int>(static_cast<int>(rh), kBaseDibSide));
        return static_cast<int64_t>(aw) * static_cast<int64_t>(ah);
    };

    auto fitsBudget = [&](const RECT& r) -> bool {
        const LONG rw = r.right - r.left;
        const LONG rh = r.bottom - r.top;
        if (rw <= 0 || rh <= 0) return true;
        return rw <= maxTileSide && rh <= maxTileSide && alignedArea(r) <= static_cast<int64_t>(maxTilePixels);
    };

    const RECT fullRect{ x0, y0, x1, y1 };
    if (fitsBudget(fullRect) || maxTiles == 1) {
        result.push_back(fullRect);
        return result;
    }

    // Collect exact screen-space AABBs of all active render primitives so BSP tightening
    // eliminates hollow empty space (e.g. inside wide C-arcs / diagonal sweeps) with zero clipping.
    std::vector<RECT> prims;
    prims.reserve(snap.trail.size() + snap.sparks.size() + 4);

    auto addBox = [&](float fx0, float fy0, float fx1, float fy1) {
        LONG bl = std::max(x0, static_cast<LONG>(std::floor(fx0)));
        LONG bt = std::max(y0, static_cast<LONG>(std::floor(fy0)));
        LONG br = std::min(x1, static_cast<LONG>(std::ceil(fx1)));
        LONG bb = std::min(y1, static_cast<LONG>(std::ceil(fy1)));
        if (br > bl && bb > bt) {
            prims.push_back({ bl, bt, br, bb });
        }
    };

    const float dpi = std::max(snap.dpiScale, 0.5f);
    const float cursorSize = cfg.arrowSize * dpi * snap.clickScale;

    float widthMult = 1.0f;
    if (cfg.trailStyle == TrailStyle::Minimal) widthMult = 0.62f;
    else if (cfg.trailStyle == TrailStyle::Neon) widthMult = 1.08f;
    else if (cfg.trailStyle == TrailStyle::Beads) widthMult = 0.92f;
    else if (cfg.trailStyle == TrailStyle::Fluid) widthMult = 1.12f;
    const float rHead = (cfg.trailWidth * 0.5f * widthMult) * dpi;
    const float aaTrail = std::max(0.85f, 0.95f * dpi);
    const int trailStyle = static_cast<int>(cfg.trailStyle);
    const float glowScale = (trailStyle == 1) ? 2.15f : ((trailStyle == 4) ? 2.35f : ((trailStyle == 3) ? 0.85f : 1.35f));
    const float glowRadius = std::max(3.6f * dpi, rHead * glowScale);
    const float fluidPad = (trailStyle == 4) ? (rHead * 0.45f) : 0.0f;

    if (showArrow) {
        const float maxCursorR = cursorSize * 1.55f + 10.0f * dpi + 2.0f;
        addBox(snap.headX - maxCursorR, snap.headY - maxCursorR,
               snap.headX + maxCursorR, snap.headY + maxCursorR);
    }

    const int trailCount = static_cast<int>(std::min(snap.trail.size(), MotionEngine::kMaxShaderTrailPoints));
    const bool hasSlash = cfg.slashEffect && snap.slash > 0.0f && trailCount >= 2;
    if (hasSlash) {
        const float slashScale = std::min(rHead, 7.0f * dpi);
        const float slashR = 2.80f * slashScale + 3.0f;
        addBox(snap.headX - slashR, snap.headY - slashR,
               snap.headX + slashR, snap.headY + slashR);
    }

    if (snap.clickPulse > 0.001f && snap.clickPulse < 0.999f) {
        const float cPad = cursorSize * 1.15f + 2.0f * dpi + 3.0f;
        addBox(snap.clickX - cPad, snap.clickY - cPad,
               snap.clickX + cPad, snap.clickY + cPad);
    }

    if (trailCount >= 2) {
        if (trailStyle == 2) {
            for (int i = 0; i < trailCount; ++i) {
                const auto& nd = snap.trail[static_cast<size_t>(i)];
                const float maxR = nd.radius * 1.05f + glowRadius + aaTrail + 2.0f;
                float bx0 = nd.x - maxR, by0 = nd.y - maxR;
                float bx1 = nd.x + maxR, by1 = nd.y + maxR;
                if (hasSlash && i + 1 < trailCount) {
                    const auto& nextNd = snap.trail[static_cast<size_t>(i + 1)];
                    const float bPad = std::max(0.42f * dpi, nd.radius * 0.65f) + 2.5f;
                    bx0 = std::min(bx0, std::min(nd.x, nextNd.x) - bPad);
                    by0 = std::min(by0, std::min(nd.y, nextNd.y) - bPad);
                    bx1 = std::max(bx1, std::max(nd.x, nextNd.x) + bPad);
                    by1 = std::max(by1, std::max(nd.y, nextNd.y) + bPad);
                }
                addBox(bx0, by0, bx1, by1);
            }
        } else {
            const int segCount = std::min(trailCount - 1, 127);
            for (int i = 0; i < segCount; ++i) {
                const auto& a = snap.trail[static_cast<size_t>(i)];
                const auto& b = snap.trail[static_cast<size_t>(i + 1)];
                float maxR = std::max(a.radius, b.radius) + glowRadius + aaTrail + fluidPad + 2.0f;
                if (i == 0 && showArrow) {
                    maxR += cursorSize * 0.42f;
                }
                addBox(std::min(a.x, b.x) - maxR, std::min(a.y, b.y) - maxR,
                       std::max(a.x, b.x) + maxR, std::max(a.y, b.y) + maxR);
            }
        }
    }

    const size_t sparkCount = std::min(snap.sparks.size(), MotionEngine::kMaxSparks);
    for (size_t i = 0; i < sparkCount; ++i) {
        const auto& sp = snap.sparks[i];
        if (sp.alpha <= 0.001f) continue;
        const float halfLen = std::max(std::sqrt(sp.dx * sp.dx + sp.dy * sp.dy), 0.001f);
        const float pad = halfLen + 4.0f * sp.radius + 3.0f;
        addBox(sp.x - pad, sp.y - pad, sp.x + pad, sp.y + pad);
    }

    if (prims.empty()) {
        prims.push_back(fullRect);
    }

    auto tighten = [&](const RECT& region) -> RECT {
        LONG tl = region.right, tt = region.bottom, tr = region.left, tb = region.top;
        for (const RECT& p : prims) {
            const LONG il = std::max(region.left,   p.left);
            const LONG it = std::max(region.top,    p.top);
            const LONG ir = std::min(region.right,  p.right);
            const LONG ib = std::min(region.bottom, p.bottom);
            if (ir > il && ib > it) {
                tl = std::min(tl, il);
                tt = std::min(tt, it);
                tr = std::max(tr, ir);
                tb = std::max(tb, ib);
            }
        }
        if (tr <= tl || tb <= tt) {
            return { 0, 0, 0, 0 };
        }
        return { tl, tt, tr, tb };
    };

    const RECT root = tighten(fullRect);
    if (root.right <= root.left || root.bottom <= root.top) {
        return result;
    }
    if (fitsBudget(root)) {
        result.push_back(root);
        return result;
    }

    // Top-down disjoint BSP: repeatedly split the worst oversized tile along whichever axis
    // yields the smallest total aligned area (guaranteeing mathematically disjoint zero-seam tiles).
    std::vector<RECT> tiles;
    tiles.reserve(static_cast<size_t>(maxTiles));
    tiles.push_back(root);

    while (static_cast<int>(tiles.size()) < maxTiles) {
        int worstIdx = -1;
        int64_t worstScore = -1;
        for (int i = 0; i < static_cast<int>(tiles.size()); ++i) {
            if (fitsBudget(tiles[i])) continue;
            const LONG rw = tiles[i].right - tiles[i].left;
            const LONG rh = tiles[i].bottom - tiles[i].top;
            if (rw < 2 && rh < 2) continue;
            const int64_t score = alignedArea(tiles[i]);
            if (score > worstScore) {
                worstScore = score;
                worstIdx = i;
            }
        }
        if (worstIdx < 0) {
            break; // All tiles fit within <= 4.0 MiB budget!
        }

        const RECT r = tiles[worstIdx];
        const LONG rw = r.right - r.left;
        const LONG rh = r.bottom - r.top;

        bool canX = (rw >= 2);
        bool canY = (rh >= 2);
        RECT ax{ 0, 0, 0, 0 }, bx{ 0, 0, 0, 0 };
        RECT ay{ 0, 0, 0, 0 }, by{ 0, 0, 0, 0 };
        int64_t areaX = INT64_MAX, maxX = INT64_MAX;
        int64_t areaY = INT64_MAX, maxY = INT64_MAX;

        if (canX) {
            const LONG midX = r.left + rw / 2;
            ax = tighten({ r.left, r.top, midX, r.bottom });
            bx = tighten({ midX, r.top, r.right, r.bottom });
            const int64_t aA = alignedArea(ax);
            const int64_t bA = alignedArea(bx);
            areaX = aA + bA;
            maxX = std::max(aA, bA);
        }
        if (canY) {
            const LONG midY = r.top + rh / 2;
            ay = tighten({ r.left, r.top, r.right, midY });
            by = tighten({ r.left, midY, r.right, r.bottom });
            const int64_t aA = alignedArea(ay);
            const int64_t bA = alignedArea(by);
            areaY = aA + bA;
            maxY = std::max(aA, bA);
        }

        bool chooseX = true;
        if (!canX) {
            chooseX = false;
        } else if (!canY) {
            chooseX = true;
        } else if (rw > maxTileSide && rh <= maxTileSide) {
            chooseX = true;
        } else if (rh > maxTileSide && rw <= maxTileSide) {
            chooseX = false;
        } else if (areaX != areaY) {
            chooseX = (areaX < areaY);
        } else if (maxX != maxY) {
            chooseX = (maxX < maxY);
        } else {
            chooseX = (rw >= rh);
        }

        const RECT c0 = chooseX ? ax : ay;
        const RECT c1 = chooseX ? bx : by;
        const bool v0 = (c0.right > c0.left && c0.bottom > c0.top);
        const bool v1 = (c1.right > c1.left && c1.bottom > c1.top);
        if (!v0 && !v1) {
            break;
        }
        if (v0 && v1) {
            tiles[worstIdx] = c0;
            tiles.push_back(c1);
        } else {
            tiles[worstIdx] = v0 ? c0 : c1;
        }
    }

    return tiles;
}

bool D3DRenderer::RenderFrame(
    const MotionSnapshot& snap,
    const AppConfig& cfg,
    bool showArrow,
    bool visible,
    bool forceSubmit) {

    (void)forceSubmit;
    if (!cfg.gpuAcceleration) gpu_.Disable();
    if (overlayHwnds_.empty() || !IsWindow(overlayHwnds_[0]) || !memDC_) return true;

    const bool hasAnything = visible &&
                             (snap.masterOpacity > 0.002f) &&
                             (showArrow || !snap.trail.empty() || !snap.sparks.empty() || snap.clickPulse > 0.001f);

    if (!hasAnything) {
        SubmitAllTransparent();
        return true;
    }

    // Clamp dirty rect against virtual bounds (respecting 1px auto-hide taskbar inset on single-monitor spans)
    RECT clampBounds = virtualBounds_;
    if (!monitors_.empty()) {
        POINT headPt{ static_cast<LONG>(std::lround(snap.headX)), static_cast<LONG>(std::lround(snap.headY)) };
        for (const auto& m : monitors_) {
            if (PtInRect(&m.rawBounds, headPt)) {
                // If entire dirty rect lies within this single monitor, preserve its exact 1px safe inset
                if (snap.minX >= static_cast<float>(m.rawBounds.left) - 4.0f &&
                    snap.maxX <= static_cast<float>(m.rawBounds.right) + 4.0f &&
                    snap.minY >= static_cast<float>(m.rawBounds.top) - 4.0f &&
                    snap.maxY <= static_cast<float>(m.rawBounds.bottom) + 4.0f) {
                    clampBounds = m.bounds;
                }
                break;
            }
        }
    }

    std::vector<RECT> tiles = ComputeDisjointOverlayTiles(
        snap, cfg, showArrow, clampBounds, kMaxDibPixels, kMaxDibSide, kMaxOverlayWindows);
    if (tiles.empty()) {
        SubmitAllTransparent();
        return true;
    }

    // Active-period eager shrink: if DIB grew > 512x512 during a huge sweep and recent frames for >=0.8s
    // all fit inside a single 256x256 tile, shrink immediately back to 256 KB without waiting for 5s full idle!
    int maxTileW = 0;
    int maxTileH = 0;
    for (const RECT& t : tiles) {
        maxTileW = std::max(maxTileW, static_cast<int>(t.right - t.left));
        maxTileH = std::max(maxTileH, static_cast<int>(t.bottom - t.top));
    }

    if (dibW_ > 512 || dibH_ > 512) {
        const ULONGLONG nowMs = GetTickCount64();
        if (tiles.size() == 1 && maxTileW <= kBaseDibSide && maxTileH <= kBaseDibSide) {
            if (smallDemandSinceMs_ == 0) {
                smallDemandSinceMs_ = nowMs;
            } else if (nowMs - smallDemandSinceMs_ >= 800) {
                ReleaseDib();
            }
        } else {
            smallDemandSinceMs_ = 0;
        }
    } else {
        smallDemandSinceMs_ = 0;
    }

    // Fast path for everyday 1-tile rendering (98%+ of frames, including zero-rasterization move-only cache!)
    if (tiles.size() == 1) {
        for (size_t i = 1; i < overlayHwnds_.size(); ++i) {
            if (overlayHasContent_[i] || !overlayCommittedBlank_[i]) {
                SubmitTransparentOneByOne(i);
            }
        }

        const RECT& tr = tiles[0];
        const LONG x0 = tr.left;
        const LONG y0 = tr.top;
        int w = static_cast<int>(tr.right - tr.left);
        int h = static_cast<int>(tr.bottom - tr.top);

        if (!EnsureDibCapacity(w, h)) {
            return false;
        }
        w = std::min(w, dibW_);
        h = std::min(h, dibH_);

        const bool staticEligible =
            showArrow &&
            snap.morph == 0.0f &&
            snap.trail.empty() &&
            snap.sparks.empty() &&
            snap.clickPulse == 0.0f &&
            snap.shapeBlend >= 0.999f &&
            snap.masterOpacity >= 0.999f &&
            !IsAnimatedCursorShape(static_cast<CursorShape>(snap.currShape));

        const float relHeadX = snap.headX - static_cast<float>(x0);
        const float relHeadY = snap.headY - static_cast<float>(y0);

        if (staticEligible && overlayHasContent_[0] && staticCache_.valid &&
            staticCache_.currShape == snap.currShape &&
            staticCache_.cursorStyle == cfg.cursorStyle &&
            staticCache_.trailStyle == cfg.trailStyle &&
            staticCache_.preset == cfg.preset &&
            staticCache_.arrowSize == cfg.arrowSize &&
            staticCache_.arrowOpacity == cfg.arrowOpacity &&
            staticCache_.glowStrength == cfg.glowStrength &&
            staticCache_.dpiScale == snap.dpiScale &&
            staticCache_.clickScale == snap.clickScale &&
            staticCache_.arrowAngle == snap.arrowAngle &&
            staticCache_.w == w &&
            staticCache_.h == h &&
            staticCache_.relHeadX == relHeadX &&
            staticCache_.relHeadY == relHeadY &&
            staticCache_.customColorHex == cfg.customColorHex &&
            staticCache_.customAccentHex == cfg.customAccentHex &&
            staticCache_.customTrailHex == cfg.customTrailHex) {
            POINT ptDst{ x0, y0 };
            UpdateLayeredWindow(overlayHwnds_[0], nullptr, &ptDst, nullptr, nullptr, nullptr, 0, nullptr, 0);
            return true;
        }

        RasterTarget target{};
        target.bgra = dibBits_;
        target.width = w;
        target.height = h;
        target.strideBytes = dibW_ * 4;
        target.originX = static_cast<float>(x0);
        target.originY = static_cast<float>(y0);
        target.clearBeforeDraw = true;

        // A resting bitmap is reused by subsequent moves. Avoid waking a GPU
        // for that one-off draw unless the user selected GPU-only rendering.
        rasterizer_.RenderToBuffer(target, snap, cfg, showArrow,
                                   staticEligible && cfg.cpuRendering ? nullptr : &gpu_);

        POINT ptDst{ x0, y0 };
        POINT ptSrc{ 0, 0 };
        SIZE sz{ w, h };
        BLENDFUNCTION bf{};
        bf.BlendOp = AC_SRC_OVER;
        bf.SourceConstantAlpha = 255;
        bf.AlphaFormat = AC_SRC_ALPHA;
        UpdateLayeredWindow(overlayHwnds_[0], screenDC_, &ptDst, &sz, memDC_, &ptSrc, 0, &bf, ULW_ALPHA);

        overlayHasContent_[0] = true;
        overlayCommittedBlank_[0] = false;
        if (staticEligible) {
            staticCache_.valid = true;
            staticCache_.currShape = snap.currShape;
            staticCache_.cursorStyle = cfg.cursorStyle;
            staticCache_.trailStyle = cfg.trailStyle;
            staticCache_.preset = cfg.preset;
            staticCache_.arrowSize = cfg.arrowSize;
            staticCache_.arrowOpacity = cfg.arrowOpacity;
            staticCache_.glowStrength = cfg.glowStrength;
            staticCache_.dpiScale = snap.dpiScale;
            staticCache_.clickScale = snap.clickScale;
            staticCache_.arrowAngle = snap.arrowAngle;
            staticCache_.w = w;
            staticCache_.h = h;
            staticCache_.relHeadX = relHeadX;
            staticCache_.relHeadY = relHeadY;
            staticCache_.customColorHex = cfg.customColorHex;
            staticCache_.customAccentHex = cfg.customAccentHex;
            staticCache_.customTrailHex = cfg.customTrailHex;
        } else {
            staticCache_.valid = false;
        }
        return true;
    }

    // Multi-tile disjoint sweep path (2..8 windows, 0 clipping, 0 seams, sharing ONE <=4 MiB DIBSection!)
    staticCache_.valid = false;
    EnsureOverlayWindowCount(tiles.size());
    const size_t activeCount = std::min(tiles.size(), overlayHwnds_.size());

    // Pre-allocate DIB once for (maxTileW, maxTileH) when combined envelope fits <= 4 MiB
    // so all tiles in this frame render with ZERO GDI reallocations.
    const int64_t envArea =
        static_cast<int64_t>(AlignUp64(std::max(maxTileW, kBaseDibSide))) *
        static_cast<int64_t>(AlignUp64(std::max(maxTileH, kBaseDibSide)));
    if (maxTileW <= kMaxDibSide && maxTileH <= kMaxDibSide && envArea <= kMaxDibPixels) {
        if (!EnsureDibCapacity(maxTileW, maxTileH)) {
            return false;
        }
    }

    BLENDFUNCTION bf{};
    bf.BlendOp = AC_SRC_OVER;
    bf.SourceConstantAlpha = 255;
    bf.AlphaFormat = AC_SRC_ALPHA;
    POINT ptSrc{ 0, 0 };

    for (size_t i = 0; i < activeCount; ++i) {
        const RECT& tr = tiles[i];
        const LONG x0 = tr.left;
        const LONG y0 = tr.top;
        int w = static_cast<int>(tr.right - tr.left);
        int h = static_cast<int>(tr.bottom - tr.top);
        if (w <= 0 || h <= 0) {
            if (overlayHasContent_[i] || !overlayCommittedBlank_[i]) {
                SubmitTransparentOneByOne(i);
            }
            continue;
        }
        if (!EnsureDibCapacity(w, h)) {
            return false;
        }
        w = std::min(w, dibW_);
        h = std::min(h, dibH_);

        RasterTarget target{};
        target.bgra = dibBits_;
        target.width = w;
        target.height = h;
        target.strideBytes = dibW_ * 4;
        target.originX = static_cast<float>(x0);
        target.originY = static_cast<float>(y0);
        target.clearBeforeDraw = true;

        rasterizer_.RenderToBuffer(target, snap, cfg, showArrow, &gpu_);

        POINT ptDst{ x0, y0 };
        SIZE sz{ w, h };
        UpdateLayeredWindow(overlayHwnds_[i], screenDC_, &ptDst, &sz, memDC_, &ptSrc, 0, &bf, ULW_ALPHA);
        overlayHasContent_[i] = true;
        overlayCommittedBlank_[i] = false;
    }

    for (size_t i = activeCount; i < overlayHwnds_.size(); ++i) {
        if (overlayHasContent_[i] || !overlayCommittedBlank_[i]) {
            SubmitTransparentOneByOne(i);
        }
    }
    return true;
}

float D3DRenderer::GetDpiScaleAt(POINT pt) const {
    for (const auto& m : monitors_) {
        if (PtInRect(&m.rawBounds, pt)) {
            return m.dpiScale;
        }
    }
    return monitors_.empty() ? 1.0f : monitors_[0].dpiScale;
}

float D3DRenderer::GetRefreshHzAt(POINT pt) const {
    for (const auto& m : monitors_) {
        if (PtInRect(&m.rawBounds, pt)) {
            return m.refreshHz;
        }
    }
    return monitors_.empty() ? 60.0f : monitors_[0].refreshHz;
}

bool D3DRenderer::BuildCustomHardwareCursors(
    const AppConfig& cfg,
    float dpiScale,
    std::array<HCURSOR, 16>& outCursors,
    std::array<POINT, 16>& outHotspots,
    std::array<HardwareCursorBakeMetrics, 16>* outMetrics,
    const std::wstring* debugPreviewPngPath) {

    const float safeScale = std::clamp(dpiScale, 0.20f, 4.0f);
    constexpr int kMaxDim = 128;

    std::array<HCURSOR, 16> tempCursors{};
    std::array<POINT, 16> tempHotspots{};
    std::array<HardwareCursorBakeMetrics, 16> tempMetrics{};

    auto cleanupTemp = [&]() {
        for (auto& h : tempCursors) {
            if (h) {
                DestroyCursor(h);
                h = nullptr;
            }
        }
    };

    const bool wantPreview = (debugPreviewPngPath != nullptr && !debugPreviewPngPath->empty());
    constexpr UINT kCellSize = 144;
    constexpr UINT kPreviewW = kCellSize * 4;
    constexpr UINT kPreviewH = kCellSize * 4;
    std::vector<uint8_t> previewImg;
    if (wantPreview) {
        previewImg.resize(kPreviewW * kPreviewH * 4u, 255u);
        for (UINT y = 0; y < kPreviewH; ++y) {
            for (UINT x = 0; x < kPreviewW; ++x) {
                UINT lx = x % kCellSize;
                UINT ly = y % kCellSize;
                bool border = (lx == 0 || ly == 0);
                bool lightHalf = (lx + ly > kCellSize);
                uint8_t bgB = border ? 90 : (lightHalf ? 242 : 24);
                uint8_t bgG = border ? 96 : (lightHalf ? 238 : 22);
                uint8_t bgR = border ? 104 : (lightHalf ? 236 : 20);
                size_t idx = (static_cast<size_t>(y) * kPreviewW + x) * 4u;
                previewImg[idx + 0] = bgB;
                previewImg[idx + 1] = bgG;
                previewImg[idx + 2] = bgR;
                previewImg[idx + 3] = 255;
            }
        }
    }

    std::vector<uint8_t> premulBuf(static_cast<size_t>(kMaxDim) * static_cast<size_t>(kMaxDim) * 4u, 0u);
    std::vector<uint8_t> straightBuf(static_cast<size_t>(kMaxDim) * static_cast<size_t>(kMaxDim) * 4u, 0u);

    for (size_t i = 0; i < 16; ++i) {
        const CursorShape shape = static_cast<CursorShape>(i);
        const ShapeNormBounds nb = ComputeNormalizedShapeBounds(shape, cfg.cursorStyle);

        const float rawL = std::max(cfg.arrowSize * safeScale, 10.0f);
        const float renderDpi = (safeScale >= 0.90f)
            ? safeScale
            : std::clamp(rawL / 20.0f, 0.55f, 0.90f);
        const float rawPad = 7.0f * renderDpi;
        float minX = nb.minX * rawL - rawPad;
        float maxX = nb.maxX * rawL + rawPad;
        float minY = nb.minY * rawL - rawPad;
        float maxY = nb.maxY * rawL + rawPad;

        const float rawNeedW = maxX - minX;
        const float rawNeedH = maxY - minY;
        const float rawReq = std::ceil(std::max(rawNeedW, rawNeedH)) + 2.0f;

        const int dim = kMaxDim;
        float bakeScale = 1.0f;
        if (rawReq > static_cast<float>(kMaxDim)) {
            bakeScale = static_cast<float>(kMaxDim - 2) / std::max(rawNeedW, rawNeedH);
            minX *= bakeScale;
            maxX *= bakeScale;
            minY *= bakeScale;
            maxY *= bakeScale;
        }

        const float finalL = rawL * bakeScale;
        const float finalDpi = renderDpi * bakeScale;
        const float needW = maxX - minX;
        const float needH = maxY - minY;
        const float extraX = std::max(0.0f, (static_cast<float>(dim) - needW) * 0.5f);
        const float extraY = std::max(0.0f, (static_cast<float>(dim) - needH) * 0.5f);

        int hotX = std::clamp(static_cast<int>(std::floor(-minX + extraX)), 0, dim - 1);
        int hotY = std::clamp(static_cast<int>(std::floor(-minY + extraY)), 0, dim - 1);

        if (i == 0) {
            const int maxHotX = std::max(1, dim - 1 - static_cast<int>(std::ceil(std::max(0.0f, maxX))));
            const int maxHotY = std::max(1, dim - 1 - static_cast<int>(std::ceil(std::max(0.0f, maxY))));
            if (hotX < 8) hotX = std::min(8, maxHotX);
            if (hotY < 8) hotY = std::min(8, maxHotY);
            hotX = std::clamp(hotX, 1, dim - 1);
            hotY = std::clamp(hotY, 1, dim - 1);
        }

        AppConfig bakeCfg = cfg;
        bakeCfg.arrowSize = finalL / finalDpi;
        bakeCfg.speedColors = false;
        bakeCfg.slashEffect = false;
        bakeCfg.sparkParticles = false;

        MotionSnapshot snap{};
        snap.dpiScale = finalDpi;
        snap.timeSec = 0.65f;
        snap.speedDip = 0.0f;
        snap.headX = static_cast<float>(hotX) + 0.5f;
        snap.headY = static_cast<float>(hotY) + 0.5f;
        snap.arrowAngle = MotionEngine::kRestAngleRad;
        snap.morph = 0.0f;
        snap.clickScale = 1.0f;
        snap.masterOpacity = 1.0f;
        snap.prevShape = static_cast<int>(shape);
        snap.currShape = static_cast<int>(shape);
        snap.shapeBlend = 1.0f;
        snap.curveSpin = 0.0f;

        RasterTarget rt{};
        rt.bgra = premulBuf.data();
        rt.width = dim;
        rt.height = dim;
        rt.strideBytes = dim * 4;
        rt.originX = 0.0f;
        rt.originY = 0.0f;
        rt.clearBeforeDraw = true;
        rasterizer_.RenderToBuffer(rt, snap, bakeCfg, true);

        const size_t pixelCount = static_cast<size_t>(dim) * static_cast<size_t>(dim);
        for (size_t p = 0; p < pixelCount; ++p) {
            const uint8_t bP = premulBuf[p * 4 + 0];
            const uint8_t gP = premulBuf[p * 4 + 1];
            const uint8_t rP = premulBuf[p * 4 + 2];
            const uint8_t a  = premulBuf[p * 4 + 3];
            if (a < 4) {
                straightBuf[p * 4 + 0] = 0;
                straightBuf[p * 4 + 1] = 0;
                straightBuf[p * 4 + 2] = 0;
                straightBuf[p * 4 + 3] = 0;
            } else if (a == 255) {
                straightBuf[p * 4 + 0] = bP;
                straightBuf[p * 4 + 1] = gP;
                straightBuf[p * 4 + 2] = rP;
                straightBuf[p * 4 + 3] = 255;
            } else {
                straightBuf[p * 4 + 0] = static_cast<uint8_t>(std::min<int>(255, (static_cast<int>(bP) * 255 + a / 2) / a));
                straightBuf[p * 4 + 1] = static_cast<uint8_t>(std::min<int>(255, (static_cast<int>(gP) * 255 + a / 2) / a));
                straightBuf[p * 4 + 2] = static_cast<uint8_t>(std::min<int>(255, (static_cast<int>(rP) * 255 + a / 2) / a));
                straightBuf[p * 4 + 3] = a;
            }
        }

        HCURSOR hCur = CreateStraightAlphaHardwareCursor(dim, hotX, hotY, straightBuf.data());
        if (!hCur) {
            cleanupTemp();
            return false;
        }
        tempCursors[i] = hCur;
        tempHotspots[i] = { hotX, hotY };
        tempMetrics[i] = { dim, { hotX, hotY }, bakeScale };

        if (wantPreview) {
            const UINT col = static_cast<UINT>(i % 4);
            const UINT row = static_cast<UINT>(i / 4);
            const UINT offX = col * kCellSize + (kCellSize - static_cast<UINT>(dim)) / 2;
            const UINT offY = row * kCellSize + (kCellSize - static_cast<UINT>(dim)) / 2;
            for (int y = 0; y < dim; ++y) {
                for (int x = 0; x < dim; ++x) {
                    const uint8_t* sp = straightBuf.data() + (static_cast<size_t>(y) * static_cast<size_t>(dim) + x) * 4u;
                    const float a = static_cast<float>(sp[3]) / 255.0f;
                    if (a <= 0.001f) continue;
                    size_t dstIdx = (static_cast<size_t>(offY + y) * kPreviewW + (offX + x)) * 4u;
                    previewImg[dstIdx + 0] = static_cast<uint8_t>(std::clamp(sp[0] * a + previewImg[dstIdx + 0] * (1.0f - a), 0.0f, 255.0f));
                    previewImg[dstIdx + 1] = static_cast<uint8_t>(std::clamp(sp[1] * a + previewImg[dstIdx + 1] * (1.0f - a), 0.0f, 255.0f));
                    previewImg[dstIdx + 2] = static_cast<uint8_t>(std::clamp(sp[2] * a + previewImg[dstIdx + 2] * (1.0f - a), 0.0f, 255.0f));
                }
            }
            const UINT hx = offX + static_cast<UINT>(hotX);
            const UINT hy = offY + static_cast<UINT>(hotY);
            for (int d = -2; d <= 2; ++d) {
                if (d == 0) continue;
                UINT px = static_cast<UINT>(std::clamp<int>(static_cast<int>(hx) + d, 0, static_cast<int>(kPreviewW - 1)));
                UINT py = static_cast<UINT>(std::clamp<int>(static_cast<int>(hy) + d, 0, static_cast<int>(kPreviewH - 1)));
                size_t ix = (static_cast<size_t>(hy) * kPreviewW + px) * 4u;
                size_t iy = (static_cast<size_t>(py) * kPreviewW + hx) * 4u;
                previewImg[ix + 0] = 255; previewImg[ix + 1] = 220; previewImg[ix + 2] = 40;
                previewImg[iy + 0] = 255; previewImg[iy + 1] = 220; previewImg[iy + 2] = 40;
            }
        }
    }

    if (wantPreview) {
        SaveBGRA32ToPng(*debugPreviewPngPath, kPreviewW, kPreviewH, previewImg);
    }

    outCursors = tempCursors;
    outHotspots = tempHotspots;
    if (outMetrics) {
        *outMetrics = tempMetrics;
    }
    return true;
}

bool D3DRenderer::RenderVerificationSheet(const std::wstring& outPngPath, const AppConfig& baseCfg) {
    const UINT cellW = 320;
    const UINT cellH = 220;
    const UINT cols = 4;
    const UINT rows = 5;
    const UINT totalW = cellW * cols;
    const UINT totalH = cellH * rows;

    std::vector<uint8_t> premul(static_cast<size_t>(totalW) * totalH * 4u, 0u);

    struct RowSpec {
        ThemePreset preset;
        CursorStyle cStyle;
        TrailStyle tStyle;
        uint8_t bgR, bgG, bgB;
        const char* customColor;
        const char* customAccent;
    };
    const RowSpec rowSpecs[rows] = {
        { ThemePreset::Mist,     CursorStyle::Skydive, TrailStyle::Comet, 17,  18,  21,  "#DCE4F0", "#7EC8FF" },
        { ThemePreset::Skydive,  CursorStyle::Classic, TrailStyle::Neon,  16,  20,  28,  "#DCE4F0", "#7EC8FF" },
        { ThemePreset::Custom,   CursorStyle::Osu,     TrailStyle::Beads, 18,  15,  26,  "#FFE8F5", "#FF66B2" },
        { ThemePreset::Obsidian, CursorStyle::Dot,     TrailStyle::Comet, 246, 248, 251, "#DCE4F0", "#7EC8FF" },
        { ThemePreset::Skydive,  CursorStyle::Skydive, TrailStyle::Fluid, 14,  15,  24,  "#DCE4F0", "#7EC8FF" }
    };

    const float morphStages[cols] = { 0.0f, 0.35f, 0.72f, 1.0f };
    const float dpi = 1.5f;

    for (UINT r = 0; r < rows; ++r) {
        AppConfig cfg = baseCfg;
        cfg.preset = rowSpecs[r].preset;
        cfg.cursorStyle = rowSpecs[r].cStyle;
        cfg.trailStyle = rowSpecs[r].tStyle;
        cfg.customColorHex = rowSpecs[r].customColor;
        cfg.customAccentHex = rowSpecs[r].customAccent;

        for (UINT c = 0; c < cols; ++c) {
            float m = morphStages[c];
            float cx = static_cast<float>(c * cellW) + 215.0f;
            float cy = static_cast<float>(r * cellH) + 88.0f;

            MotionSnapshot snap{};
            snap.dpiScale = dpi;
            snap.timeSec = 1.85f;
            snap.speedDip = m * (2.0f * cfg.morphFullSpeed - cfg.morphStartSpeed);
            snap.headX = cx;
            snap.headY = cy;
            snap.morph = m;
            snap.clickScale = 1.0f;
            snap.masterOpacity = 1.0f;
            const bool isSpin = (cfg.morphAnimation == MorphAnimStyle::Spin);
            snap.curveSpin = isSpin
                ? ((r == 0 && c == 1) ? 0.85f : ((r == 1 && c == 1) ? -0.85f : 0.0f))
                : 0.0f;

            const float travelAngle = -0.35f;
            if (isSpin) {
                float orientBlend = std::clamp((m - 0.14f) / 0.42f, 0.0f, 1.0f);
                orientBlend = orientBlend * orientBlend * (3.0f - 2.0f * orientBlend);
                float delta = travelAngle - MotionEngine::kRestAngleRad;
                while (delta > 3.14159265f) delta -= 6.2831853f;
                while (delta < -3.14159265f) delta += 6.2831853f;
                snap.arrowAngle = MotionEngine::kRestAngleRad + delta * orientBlend;
            } else {
                snap.arrowAngle = MotionEngine::kRestAngleRad;
            }
            snap.slash = (c == 3) ? 1.0f : (c == 2 ? 0.42f : 0.0f);

            if (m > 0.05f) {
                const float trailLen = (c == 1) ? 75.0f : (c == 2 ? 150.0f : 210.0f);
                const float headR = (cfg.trailWidth * 0.5f) * dpi;
                const int N = (cfg.trailStyle == TrailStyle::Beads) ? 14 : 64;
                for (int i = 0; i < N; ++i) {
                    float frac = static_cast<float>(i) / static_cast<float>(N - 1);
                    float u = 1.0f - frac;
                    float dist = frac * trailLen;
                    float curveAngle = travelAngle + 3.14159265f - frac * 0.42f;
                    float px = cx + std::cos(curveAngle) * dist;
                    float py = cy + std::sin(curveAngle) * dist * 0.92f + frac * frac * 22.0f;
                    float rad = (i == 0) ? headR : headR * std::pow(u, 1.18f);
                    float vis = std::clamp(m * 1.4f, 0.0f, 1.0f);
                    float alp = (i == 0) ? vis : vis * std::pow(u, 1.25f);
                    snap.trail.push_back({ px, py, rad, alp });
                }
                if (c == cols - 1 && cfg.sparkParticles) {
                    MotionEngine emitter;
                    emitter.Reset(snap.trail.back().x, snap.trail.back().y, 0.0, dpi);
                    double t = 0.0;
                    for (int j = N - 2; j >= 0; --j) {
                        const auto& point = snap.trail[static_cast<size_t>(j)];
                        t += 0.090 / (N - 1);
                        emitter.PushSample(point.x, point.y, t);
                        snap.sparks = emitter.Step(t, dpi, cfg, true).sparks;
                    }
                }
            }

            RasterTarget rt{};
            rt.bgra = premul.data();
            rt.width = static_cast<int>(totalW);
            rt.height = static_cast<int>(totalH);
            rt.strideBytes = static_cast<int>(totalW * 4);
            rt.originX = 0.0f;
            rt.originY = 0.0f;
            rt.clipX = static_cast<int>(c * cellW + 4);
            rt.clipY = static_cast<int>(r * cellH + 4);
            rt.clipW = static_cast<int>(cellW - 8);
            rt.clipH = static_cast<int>(cellH - 8);
            rt.clearBeforeDraw = false;
            rasterizer_.RenderToBuffer(rt, snap, cfg, true);
        }
    }

    std::vector<uint8_t> finalImg(static_cast<size_t>(totalW) * totalH * 4u, 255u);
    for (UINT y = 0; y < totalH; ++y) {
        UINT r = std::min(y / cellH, rows - 1);
        for (UINT x = 0; x < totalW; ++x) {
            bool border = (x % cellW == 0) || (y % cellH == 0);
            float bgB = border ? 75.0f : static_cast<float>(rowSpecs[r].bgB);
            float bgG = border ? 80.0f : static_cast<float>(rowSpecs[r].bgG);
            float bgR = border ? 90.0f : static_cast<float>(rowSpecs[r].bgR);

            size_t idx = (static_cast<size_t>(y) * totalW + x) * 4u;
            float sB = static_cast<float>(premul[idx + 0]);
            float sG = static_cast<float>(premul[idx + 1]);
            float sR = static_cast<float>(premul[idx + 2]);
            float sA = static_cast<float>(premul[idx + 3]) / 255.0f;

            finalImg[idx + 0] = static_cast<uint8_t>(std::clamp(sB + bgB * (1.0f - sA), 0.0f, 255.0f));
            finalImg[idx + 1] = static_cast<uint8_t>(std::clamp(sG + bgG * (1.0f - sA), 0.0f, 255.0f));
            finalImg[idx + 2] = static_cast<uint8_t>(std::clamp(sR + bgR * (1.0f - sA), 0.0f, 255.0f));
            finalImg[idx + 3] = 255;
        }
    }
    return SaveBGRA32ToPng(outPngPath, totalW, totalH, finalImg);
}

bool D3DRenderer::RenderShapesShowcase(const std::wstring& outPngPath, const AppConfig& baseCfg) {
    const UINT cellW = 240;
    const UINT cellH = 220;
    const UINT cols = 6;
    const UINT rows = 4;
    const UINT totalW = cellW * cols;
    const UINT totalH = cellH * rows;

    std::vector<uint8_t> premul(static_cast<size_t>(totalW) * totalH * 4u, 0u);

    AppConfig cfg = baseCfg;
    cfg.preset = ThemePreset::Skydive;
    cfg.cursorStyle = CursorStyle::Skydive;
    cfg.arrowSize = 26.0f;

    struct CellSpec { int prevS; int currS; float blend; };
    const CellSpec cells[12] = {
        { 0, 0, 1.0f }, { 1, 1, 1.0f }, { 2, 2, 1.0f }, { 3, 3, 1.0f }, { 4, 4, 1.0f }, { 5, 5, 1.0f },
        { 6, 6, 1.0f }, { 7, 7, 1.0f }, { 8, 8, 1.0f }, { 9, 9, 1.0f }, { 10, 10, 1.0f }, { 0, 1, 0.50f }
    };

    for (UINT idx = 0; idx < rows * cols; ++idx) {
        UINT r = idx / cols;
        UINT c = idx % cols;
        float cx = static_cast<float>(c * cellW + cellW / 2);
        float cy = static_cast<float>(r * cellH + cellH / 2);

        MotionSnapshot snap{};
        snap.dpiScale = 2.6f;
        snap.timeSec = 1.25f;
        snap.headX = cx;
        snap.headY = cy;
        snap.morph = 0.0f;
        snap.arrowAngle = MotionEngine::kRestAngleRad;
        snap.clickScale = 1.0f;
        snap.masterOpacity = 1.0f;
        if (r == 2) {
            snap.prevShape = snap.currShape = static_cast<int>(CursorShape::IBeam);
            snap.morph = static_cast<float>(c) / (cols - 1);
        } else if (r == 3) {
            snap.prevShape = static_cast<int>(CursorShape::Grab);
            snap.currShape = static_cast<int>(CursorShape::Grabbing);
            snap.shapeBlend = static_cast<float>(c) / (cols - 1);
        } else {
            snap.prevShape = cells[idx].prevS;
            snap.currShape = cells[idx].currS;
            snap.shapeBlend = cells[idx].blend;
        }

        RasterTarget rt{};
        rt.bgra = premul.data();
        rt.width = static_cast<int>(totalW);
        rt.height = static_cast<int>(totalH);
        rt.strideBytes = static_cast<int>(totalW * 4);
        rt.originX = 0.0f;
        rt.originY = 0.0f;
        rt.clipX = static_cast<int>(c * cellW + 4);
        rt.clipY = static_cast<int>(r * cellH + 4);
        rt.clipW = static_cast<int>(cellW - 8);
        rt.clipH = static_cast<int>(cellH - 8);
        rt.clearBeforeDraw = false;
        rasterizer_.RenderToBuffer(rt, snap, cfg, true);
    }

    std::vector<uint8_t> finalImg(static_cast<size_t>(totalW) * totalH * 4u, 255u);
    for (UINT y = 0; y < totalH; ++y) {
        for (UINT x = 0; x < totalW; ++x) {
            bool border = (x % cellW == 0) || (y % cellH == 0);
            float bgB = border ? 55.0f : 22.0f;
            float bgG = border ? 45.0f : 18.0f;
            float bgR = border ? 40.0f : 14.0f;

            size_t idx = (static_cast<size_t>(y) * totalW + x) * 4u;
            float sB = static_cast<float>(premul[idx + 0]);
            float sG = static_cast<float>(premul[idx + 1]);
            float sR = static_cast<float>(premul[idx + 2]);
            float sA = static_cast<float>(premul[idx + 3]) / 255.0f;

            finalImg[idx + 0] = static_cast<uint8_t>(std::clamp(sB + bgB * (1.0f - sA), 0.0f, 255.0f));
            finalImg[idx + 1] = static_cast<uint8_t>(std::clamp(sG + bgG * (1.0f - sA), 0.0f, 255.0f));
            finalImg[idx + 2] = static_cast<uint8_t>(std::clamp(sR + bgR * (1.0f - sA), 0.0f, 255.0f));
            finalImg[idx + 3] = 255;
        }
    }
    return SaveBGRA32ToPng(outPngPath, totalW, totalH, finalImg);
}

bool D3DRenderer::RenderRecoveryShowcase(const std::wstring& outPngPath, const AppConfig& baseCfg) {
    const UINT cellW = 240;
    const UINT cellH = 170;
    const UINT cols = 6;
    const UINT rows = 12;
    const UINT totalW = cellW * cols;
    const UINT totalH = cellH * rows;

    std::vector<uint8_t> premul(static_cast<size_t>(totalW) * totalH * 4u, 0u);

    const float morphStages[cols] = { 1.0f, 0.78f, 0.56f, 0.34f, 0.14f, 0.0f };
    const ThemePreset allThemes[cols] = {
        ThemePreset::Mist, ThemePreset::Skydive, ThemePreset::Obsidian,
        ThemePreset::Pure, ThemePreset::Invert,  ThemePreset::Custom
    };
    const uint8_t themeBg[cols][3] = {
        { 22, 24, 30 },
        { 16, 22, 34 },
        { 244, 246, 250 },
        { 18, 20, 26 },
        { 244, 246, 250 },
        { 20, 16, 30 }
    };

    const float dpi = 2.0f;
    for (UINT r = 0; r < rows; ++r) {
        for (UINT c = 0; c < cols; ++c) {
            AppConfig cfg = baseCfg;
            cfg.preset = ThemePreset::Skydive;
            cfg.cursorStyle = CursorStyle::Skydive;
            cfg.trailStyle = TrailStyle::Comet;
            cfg.morphAnimation = MorphAnimStyle::Grow;
            cfg.arrowSize = 24.0f;
            cfg.trailWidth = 11.0f;
            cfg.trailOpacity = 0.65f;
            cfg.customColorHex = "#FFE8F5";
            cfg.customAccentHex = "#FF66B2";

            MotionSnapshot snap{};
            snap.dpiScale = dpi;
            snap.timeSec = 1.4f;
            snap.clickScale = 1.0f;
            snap.masterOpacity = 1.0f;
            snap.arrowAngle = MotionEngine::kRestAngleRad;
            snap.prevShape = static_cast<int>(CursorShape::Arrow);
            snap.currShape = static_cast<int>(CursorShape::Arrow);
            snap.shapeBlend = 1.0f;

            float cx = static_cast<float>(c * cellW) + 125.0f;
            float cy = static_cast<float>(r * cellH) + 82.0f;

            auto addTrail = [&](float m, float travelAngle) {
                if (m <= 0.05f) return;
                const float trailLen = 35.0f + m * 80.0f;
                const float headR = (cfg.trailWidth * 0.5f) * dpi;
                const int N = 28;
                for (int i = 0; i < N; ++i) {
                    float frac = static_cast<float>(i) / static_cast<float>(N - 1);
                    float u = 1.0f - frac;
                    float dist = frac * trailLen;
                    float backAng = travelAngle + 3.14159265f;
                    float px = cx + std::cos(backAng) * dist;
                    float py = cy + std::sin(backAng) * dist;
                    float rad = (i == 0) ? headR : headR * std::pow(u, 1.18f);
                    float vis = std::clamp(m * 1.25f, 0.0f, 1.0f);
                    float alp = (i == 0) ? vis : vis * std::pow(u, 1.25f);
                    snap.trail.push_back({ px, py, rad, alp });
                }
            };

            if (r == 0 || r == 1) {
                float m = morphStages[c];
                snap.morph = m;
                float travelAngle = 0.25f;
                if (r == 1) {
                    cfg.morphAnimation = MorphAnimStyle::Spin;
                    snap.curveSpin = (m > 0.1f && m < 0.9f) ? 0.75f : 0.0f;
                    float orientBlend = std::clamp((m - 0.14f) / 0.42f, 0.0f, 1.0f);
                    orientBlend = orientBlend * orientBlend * (3.0f - 2.0f * orientBlend);
                    float delta = travelAngle - MotionEngine::kRestAngleRad;
                    while (delta > 3.14159265f) delta -= 6.2831853f;
                    while (delta < -3.14159265f) delta += 6.2831853f;
                    snap.arrowAngle = MotionEngine::kRestAngleRad + delta * orientBlend;
                }
                cx = static_cast<float>(c * cellW) + 152.0f;
                snap.headX = cx; snap.headY = cy;
                addTrail(m, travelAngle);
            } else if (r == 2 || r == 3) {
                cfg.cursorStyle = CursorStyle::Classic;
                float m = morphStages[c];
                snap.morph = m;
                float travelAngle = (r == 2) ? MotionEngine::kRestAngleRad : (MotionEngine::kRestAngleRad + 3.14159265f);
                cx = static_cast<float>(c * cellW) + (r == 2 ? 95.0f : 145.0f);
                cy = static_cast<float>(r * cellH) + (r == 2 ? 62.0f : 102.0f);
                snap.headX = cx; snap.headY = cy;
                addTrail(m, travelAngle);
            } else if (r == 4) {
                snap.prevShape = snap.currShape = static_cast<int>(CursorShape::Hand);
                snap.morph = morphStages[c];
                cy -= 12.0f;
                snap.headX = cx; snap.headY = cy;
                addTrail(snap.morph, 0.0f);
            } else if (r == 5) {
                snap.prevShape = snap.currShape = static_cast<int>(CursorShape::ResizeH);
                snap.morph = morphStages[c];
                snap.headX = cx; snap.headY = cy;
                addTrail(snap.morph, 0.0f);
            } else if (r == 6) {
                snap.prevShape = snap.currShape = static_cast<int>(CursorShape::No);
                snap.morph = morphStages[c];
                snap.headX = cx; snap.headY = cy;
                addTrail(snap.morph, 0.0f);
            } else if (r == 7) {
                const CursorShape showcaseShapes[cols] = {
                    CursorShape::No, CursorShape::Help, CursorShape::UpArrow,
                    CursorShape::Pin, CursorShape::Person, CursorShape::Arrow
                };
                snap.prevShape = snap.currShape = static_cast<int>(showcaseShapes[c]);
                if (c == 5) cfg.cursorStyle = CursorStyle::Osu;
                snap.morph = 0.0f;
                snap.headX = cx; snap.headY = cy - 10.0f;
            } else if (r == 8) {
                cfg.preset = allThemes[c];
                snap.prevShape = snap.currShape = static_cast<int>(CursorShape::Help);
                snap.morph = 0.0f;
                snap.headX = cx - 10.0f; snap.headY = cy - 14.0f;
            } else if (r == 9) {
                cfg.preset = allThemes[c];
                snap.prevShape = snap.currShape = static_cast<int>(CursorShape::No);
                snap.morph = 0.0f;
                snap.headX = cx; snap.headY = cy;
            } else if (r == 10) {
                const CursorShape panShowcase[cols] = {
                    CursorShape::PanAll, CursorShape::PanV, CursorShape::PanH,
                    CursorShape::PanN, CursorShape::PanSE, CursorShape::PanW
                };
                cfg.preset = allThemes[c];
                snap.prevShape = snap.currShape = static_cast<int>(panShowcase[c]);
                snap.morph = 0.0f;
                snap.headX = cx; snap.headY = cy;
            } else {
                const CursorShape edgeShowcase[cols] = {
                    CursorShape::ZoomIn, CursorShape::ZoomOut, CursorShape::Cell,
                    CursorShape::ColResize, CursorShape::Copy, CursorShape::Alias
                };
                cfg.preset = allThemes[c];
                snap.prevShape = snap.currShape = static_cast<int>(edgeShowcase[c]);
                snap.morph = 0.0f;
                snap.headX = cx - (c >= 4 ? 10.0f : 0.0f);
                snap.headY = cy - (c >= 4 ? 12.0f : 0.0f);
            }

            RasterTarget rt{};
            rt.bgra = premul.data();
            rt.width = static_cast<int>(totalW);
            rt.height = static_cast<int>(totalH);
            rt.strideBytes = static_cast<int>(totalW * 4);
            rt.originX = 0.0f;
            rt.originY = 0.0f;
            rt.clipX = static_cast<int>(c * cellW + 3);
            rt.clipY = static_cast<int>(r * cellH + 3);
            rt.clipW = static_cast<int>(cellW - 6);
            rt.clipH = static_cast<int>(cellH - 6);
            rt.clearBeforeDraw = false;
            rasterizer_.RenderToBuffer(rt, snap, cfg, true);
        }
    }

    std::vector<uint8_t> finalImg(static_cast<size_t>(totalW) * totalH * 4u, 255u);
    for (UINT y = 0; y < totalH; ++y) {
        UINT r = std::min(y / cellH, rows - 1);
        for (UINT x = 0; x < totalW; ++x) {
            UINT c = std::min(x / cellW, cols - 1);
            bool border = (x % cellW == 0) || (y % cellH == 0);
            float bgR = 18.0f, bgG = 22.0f, bgB = 30.0f;
            if (border) {
                bgR = 80.0f; bgG = 86.0f; bgB = 96.0f;
            } else if (r >= 8) {
                if (r == 9 && c == 4) {
                    bgR = 14.0f; bgG = 16.0f; bgB = 22.0f;
                } else {
                    bgR = static_cast<float>(themeBg[c][0]);
                    bgG = static_cast<float>(themeBg[c][1]);
                    bgB = static_cast<float>(themeBg[c][2]);
                }
            }
            size_t idx = (static_cast<size_t>(y) * totalW + x) * 4u;
            float sB = static_cast<float>(premul[idx + 0]);
            float sG = static_cast<float>(premul[idx + 1]);
            float sR = static_cast<float>(premul[idx + 2]);
            float sA = static_cast<float>(premul[idx + 3]) / 255.0f;

            finalImg[idx + 0] = static_cast<uint8_t>(std::clamp(sB + bgB * (1.0f - sA), 0.0f, 255.0f));
            finalImg[idx + 1] = static_cast<uint8_t>(std::clamp(sG + bgG * (1.0f - sA), 0.0f, 255.0f));
            finalImg[idx + 2] = static_cast<uint8_t>(std::clamp(sR + bgR * (1.0f - sA), 0.0f, 255.0f));
            finalImg[idx + 3] = 255;
        }
    }
    return SaveBGRA32ToPng(outPngPath, totalW, totalH, finalImg);
}

} // namespace fc
