#include "cursor_guard.h"

#include <dwmapi.h>
#include <magnification.h>
#include <shellapi.h>
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <cwctype>

#pragma comment(lib, "Magnification.lib")

namespace fc {

namespace {

// Standard Win32 OEM cursor resource IDs for SetSystemCursor (now 11 unified shapes including Wait/AppStarting!)
struct SlotSpec {
    DWORD ocrId;
    LPCWSTR idcId;
    CursorShape shape;
};

static const SlotSpec kSlots[] = {
    { 32512, IDC_ARROW,                CursorShape::Arrow       }, // OCR_NORMAL
    { 32649, IDC_HAND,                 CursorShape::Hand        }, // OCR_HAND
    { 32513, IDC_IBEAM,                CursorShape::IBeam       }, // OCR_IBEAM
    { 32644, IDC_SIZEWE,               CursorShape::ResizeH     }, // OCR_SIZEWE
    { 32645, IDC_SIZENS,               CursorShape::ResizeV     }, // OCR_SIZENS
    { 32642, IDC_SIZENWSE,             CursorShape::ResizeNWSE  }, // OCR_SIZENWSE
    { 32643, IDC_SIZENESW,             CursorShape::ResizeNESW  }, // OCR_SIZENESW
    { 32515, IDC_CROSS,                CursorShape::Cross       }, // OCR_CROSS
    { 32646, IDC_SIZEALL,              CursorShape::MoveAll     }, // OCR_SIZEALL
    { 32650, IDC_APPSTARTING,          CursorShape::AppStarting }, // OCR_APPSTARTING
    { 32514, IDC_WAIT,                 CursorShape::Wait        }, // OCR_WAIT
    { 32648, IDC_NO,                   CursorShape::No          }, // OCR_NO
    { 32651, IDC_HELP,                 CursorShape::Help        }, // Help (32651)
    { 32516, IDC_UPARROW,              CursorShape::UpArrow     }, // OCR_UP
    { 32671, MAKEINTRESOURCEW(32671),  CursorShape::Pin         }, // Pin (Win10/11)
    { 32672, MAKEINTRESOURCEW(32672),  CursorShape::Person      }  // Person (Win10/11)
};
static_assert(std::size(kSlots) == static_cast<size_t>(CursorShape::Grab));

// The render thread normally owns this override. The emergency entry point
// can also run on the UI thread. Never show a cursor we did not suppress.
std::atomic<bool> grabHidden{false};

void RestoreGrabCursor() {
    if (grabHidden.exchange(false) && !MagShowSystemCursor(TRUE)) {
        grabHidden.store(true); // Retry after a secure desktop switch.
    }
}

// Inspect the visible glyph, not its owning window or resource ID. The same
// hand may arrive in a larger transparent bitmap or with inverted colors.
struct GrabFeatures {
    uint64_t silhouette = 0;
    uint64_t interior = 0;
    int aspect = 0;
    uint32_t smallKey = 0;
};

GrabFeatures MeasureGrab(DWORD* pixels, int w, int h, int hotX, int hotY) {
    // Drawing on both black and white lets us distinguish transparent pixels
    // from actual black ink for monochrome, masked and alpha cursors alike.
    auto luminance = [](DWORD p) {
        return (int(p & 255) + 2 * int((p >> 8) & 255) + int((p >> 16) & 255)) / 4;
    };
    int left = w, top = h, right = 0, bottom = 0;
    for (int i = 0; i < w * h; ++i) {
        const int black = luminance(pixels[i]);
        const int white = luminance(pixels[i + w * h]);
        const int transmission = white - black;
        pixels[i] = 0;
        if (transmission > 127 || transmission < 0) continue;
        pixels[i] = (black + white >= 255) ? 2 : 1;
        left = std::min(left, i % w);
        right = std::max(right, i % w);
        top = std::min(top, i / w);
        bottom = std::max(bottom, i / w);
    }
    const int width = right - left + 1, height = bottom - top + 1;
    if (width < 6 || height < 6 || hotX < left || hotX > right ||
        hotY < top || hotY > bottom) return {};

    GrabFeatures result{};
    // At small sizes a one-pixel finger gap may disappear entirely. Keep
    // an exact FNV-1a key of the cropped, palette-independent pixel classes.
    if (width <= 16 && height <= 16) {
        uint32_t key = (2166136261u ^ (width * 256 + height)) * 16777619u;
        DWORD outline = 0;
        for (int y = top; y <= bottom; ++y) {
            for (int x = left; x <= right; ++x) {
                const DWORD p = pixels[y * w + x];
                if (p && !outline) outline = p;
                key = (key ^ (!p ? 0u : p == outline ? 1u : 2u)) * 16777619u;
            }
        }
        result.smallKey = key;
    }
    if (width < 9 || height < 9) return result;

    // Pool a 32x32 normalized sampling grid into 8x8 cells. The outer mask
    // locates the thumb and knuckles. Interior contrast captures finger gaps.
    int light[64]{}, dark[64]{};
    int palmBalance = 0;
    for (int y = 0; y < 32; ++y) {
        const int row = (top + (2 * y + 1) * height / 64) * w + left;
        for (int x = 0; x < 32; ++x) {
            const DWORD p = pixels[row + (2 * x + 1) * width / 64];
            if (!p) continue;
            const int cell = (y / 4) * 8 + x / 4;
            if (p == 2) ++light[cell];
            else ++dark[cell];
            if (x >= 10 && x < 22 && y >= 16 && y < 24)
                palmBalance += p == 2 ? 1 : -1;
        }
    }
    // A circular brush and a closed hand can have nearly identical outlines.
    // Require a solid palm and separated fingers above it before matching.
    if (std::abs(palmBalance) < 54) return result;
    const DWORD fill = palmBalance > 0 ? 2 : 1;
    if (pixels[(top + height / 2) * w + left + width / 2] != fill) return result;
    int fingers = 0;
    for (int y = top; y < top + height * 2 / 5 && fingers < 3; ++y) {
        int runs = 0;
        bool inside = false;
        for (int x = left; x <= right; ++x) {
            const bool next = pixels[y * w + x] == fill;
            if (next && !inside) ++runs;
            inside = next;
        }
        fingers = std::max(fingers, runs);
    }
    if (fingers < (height < 15 ? 2 : 3)) return result;
    result.aspect = 100 * width / height;
    for (int i = 0; i < 64; ++i) {
        if (light[i] + dark[i] >= 8) result.silhouette |= 1ULL << i;
        if ((palmBalance >= 0 ? light[i] : dark[i]) >= 8) result.interior |= 1ULL << i;
    }
    return result;
}

GrabFeatures ReadGrabFeatures(HCURSOR cursor) {
    ICONINFO info{};
    if (!GetIconInfo(cursor, &info)) return {};
    BITMAP mask{};
    if (info.hbmMask) {
        GetObjectW(info.hbmMask, sizeof(mask), &mask);
        DeleteObject(info.hbmMask);
    }
    const bool monochrome = !info.hbmColor;
    const int width = mask.bmWidth, height = monochrome ? mask.bmHeight / 2 : mask.bmHeight;
    if (info.hbmColor) DeleteObject(info.hbmColor);
    if (info.fIcon || width < 9 || height < 9 || width > 256 || height > 256) return {};
    // Undo Windows' enlargement of square color resources. Monochrome
    // cursors can lose their single-pixel finger gaps if rescaled again.
    const bool scaled = !monochrome && width == height && width > 32;
    const int w = scaled ? 32 : width;
    const int h = scaled ? 32 : height;

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -2 * h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return {};
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = bitmap ? SelectObject(dc, bitmap) : nullptr;
    GrabFeatures features{};
    if (old && bits) {
        auto pixels = static_cast<DWORD*>(bits);
        std::fill_n(pixels, w * h, 0u);
        std::fill_n(pixels + w * h, w * h, 0xffffffu);
        if (DrawIconEx(dc, 0, 0, cursor, w, h, 0, nullptr, DI_NORMAL) &&
            DrawIconEx(dc, 0, h, cursor, w, h, 0, nullptr, DI_NORMAL) && GdiFlush()) {
            features = MeasureGrab(pixels, w, h, MulDiv(info.xHotspot, w, width), MulDiv(info.yHotspot, h, height));
        }
    }
    if (old) SelectObject(dc, old);
    if (bitmap) DeleteObject(bitmap);
    DeleteDC(dc);
    return features;
}

uint64_t MirrorCells(uint64_t cells) {
    // Reverse bits within each of the eight rows for left-handed variants.
    constexpr uint64_t a = 0x5555555555555555ULL, b = 0x3333333333333333ULL, c = 0x0f0f0f0f0f0f0f0fULL;
    cells = ((cells >> 1) & a) | ((cells & a) << 1);
    cells = ((cells >> 2) & b) | ((cells & b) << 2);
    return ((cells >> 4) & c) | ((cells & c) << 4);
}

CursorShape MatchGrabCursor(HCURSOR cursor) {
    const GrabFeatures glyph = ReadGrabFeatures(cursor);
    if (glyph.smallKey) {
        // Downsampled 16..27 px resources that lose distinguishing detail.
        // Only exact pixel-class matches bypass the normal geometry checks.
        static constexpr uint32_t smallOpen[] = {
            0xebac08ae, 0x08246a93, 0x4c6da6a2, 0x35a3b480, 0x12c590e4, // Chromium
            0x703fd1fa, 0x857691cf, 0xaa905687, 0xe13fa840, 0x54586182, 0x2276e3f6, 0x0f3422be, // Windows
            0x3938f6ab, 0xe9902f22, 0xc78566e2, 0x4f0e852f, 0x6cc5f305, // Monochrome
            0x386a8b1f, 0x091b6322, 0x8d77159d, 0x9078cfe5,
        };
        static constexpr uint32_t smallClosed[] = {
            0x16e15e5e, 0x9eb4e68e, 0x3e121ab5, 0x94aa215d, // Chromium
            0x0e8bba89, 0xd8ff074f, 0x8b112a57, 0xd2ed5d55,
            0x0c8fffa4, 0x4302f12c, 0xc9e43fbe, 0xca62be22, 0x981f3dac, // Windows
            0x3a49cbe2, 0xda61d39a, 0x4e99e0c7, 0xbd6e4f86, 0x2e8fec8d,
        };
        for (auto key : smallOpen) if (glyph.smallKey == key) return CursorShape::Grab;
        for (auto key : smallClosed) if (glyph.smallKey == key) return CursorShape::Grabbing;
    }
    if (!glyph.aspect) return CursorShape::Count;
    // Coarse silhouette, fill and width/height (%) from the cursor families.
    // Include low-DPI variants where downsampling removes a finger gap.
    static constexpr GrabFeatures open[] = {
        {0x3c7c7efffcfc7c30ULL, 0x183c7e7ff8383410ULL, 100}, // Chromium
        {0x7c7efffffcfcfe7cULL, 0x387c7efff8787c10ULL, 100},
        {0x3c7c7efffffc7c38ULL, 0x183c7e7e7cfc3400ULL, 100},
        {0x78fcfefffcfcfc38ULL, 0x307cfefaf8f83810ULL, 75},  // Qt
        {0x7c7efefffcfc7e18ULL, 0x387c7efcfcfc3400ULL, 85},  // Windows pan
        {0x7c7c7efffffe7e38ULL, 0x383c7e7efcbc3e00ULL, 100}, // Monochrome open hand
        {0x7c7e7e7ffffe7e3eULL, 0x00383e7a782c2a00ULL, 100},
        {0x787cfefffefc7e10ULL, 0x387c7c7ab8b43400ULL, 100},
        {0x3c3c7e7ffffe7e18ULL, 0x003c3e7e7d7c3a08ULL, 100},
        {0x7c7cfefffffc7e38ULL, 0x387c7cfefc343400ULL, 100},
        {0x3c3c7ffffffefe3eULL, 0x183c3e7ffcfc3a00ULL, 100},
        {0x383c7e7ffefc3e10ULL, 0x00383c7a78343400ULL, 100},
    };
    static constexpr GrabFeatures closed[] = {
        {0x3e7e7ffffffe7e3cULL, 0x1c3c7e7ffe7c3c00ULL, 100}, // Chromium
        {0x3c7e7efffffe7e3cULL, 0x001c3e7e7e3c3c18ULL, 100},
        {0x3c7e7f7ffefe7c10ULL, 0x003c7e7e7c7c2000ULL, 100},
        {0x3e7efffffffe7e08ULL, 0x003e7f7ffe2c2c00ULL, 108},
        {0x3e7f7fffffffff7eULL, 0x1c3e7f7ffffe2e28ULL, 100},
        {0x3c7effffffff7e3cULL, 0x187c7efffffc3c04ULL, 100}, // Qt
        {0x7c7cfefffffc7c38ULL, 0x387c7e7efcfc3c00ULL, 106}, // Windows pan
        {0x7cfefefffffefe38ULL, 0x787c7efefcfc7c00ULL, 100},
    };
    const uint64_t mirrorOuter = MirrorCells(glyph.silhouette), mirrorInner = MirrorCells(glyph.interior);
    auto distance = [&](const auto& family) {
        int best = 128;
        for (const auto& ref : family) {
            int normal = std::popcount(glyph.silhouette ^ ref.silhouette) + std::popcount(glyph.interior ^ ref.interior);
            int mirrored = std::popcount(mirrorOuter ^ ref.silhouette) + std::popcount(mirrorInner ^ ref.interior);
            best = std::min(best, std::min(normal, mirrored) + std::abs(glyph.aspect - ref.aspect) / 3);
        }
        return best;
    };
    // Mirror-symmetric pan/scroll indicators can look like Qt's fist.
    if (glyph.silhouette == mirrorOuter && glyph.interior == mirrorInner) return CursorShape::Count;
    const int opened = distance(open), folded = distance(closed);
    // Prefer the original pointer over a weak or ambiguous match. Allow
    // at most ten differing cells across the two masks including aspect cost.
    if (std::min(opened, folded) > 10 || opened == folded) return CursorShape::Count;
    return opened < folded ? CursorShape::Grab : CursorShape::Grabbing;
}

struct PanFeatures {
    uint64_t silhouette = 0;
    uint64_t dark = 0;
    int aspect = 0;
};

PanFeatures ReadPanFeatures(HCURSOR cursor) {
    ICONINFO info{};
    if (!GetIconInfo(cursor, &info)) return {};
    BITMAP mask{};
    if (info.hbmMask) {
        GetObjectW(info.hbmMask, sizeof(mask), &mask);
        DeleteObject(info.hbmMask);
    }
    const bool monochrome = !info.hbmColor;
    const int width = mask.bmWidth, height = monochrome ? mask.bmHeight / 2 : mask.bmHeight;
    if (info.hbmColor) DeleteObject(info.hbmColor);
    if (info.fIcon || width < 9 || height < 9 || width > 256 || height > 256) return {};
    const bool scaled = !monochrome && width == height && width > 32;
    const int w = scaled ? 32 : width;
    const int h = scaled ? 32 : height;

    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -2 * h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return {};
    void* bits = nullptr;
    HBITMAP bitmap = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = bitmap ? SelectObject(dc, bitmap) : nullptr;
    PanFeatures out{};
    if (old && bits) {
        auto* pixels = static_cast<DWORD*>(bits);
        std::fill_n(pixels, w * h, 0u);
        std::fill_n(pixels + w * h, w * h, 0xffffffu);
        if (DrawIconEx(dc, 0, 0, cursor, w, h, 0, nullptr, DI_NORMAL) &&
            DrawIconEx(dc, 0, h, cursor, w, h, 0, nullptr, DI_NORMAL) && GdiFlush()) {
            auto lum = [](DWORD p) {
                return (int(p & 255) + 2 * int((p >> 8) & 255) + int((p >> 16) & 255)) / 4;
            };
            int left = w, top = h, right = -1, bottom = -1;
            for (int i = 0; i < w * h; ++i) {
                const int bk = lum(pixels[i]);
                const int wh = lum(pixels[i + w * h]);
                const int tr = wh - bk;
                if (tr > 127 || tr < 0) { pixels[i] = 0; continue; }
                pixels[i] = (bk + wh >= 255) ? 2 : 1; // 1=dark, 2=light
                left = std::min(left, i % w);
                right = std::max(right, i % w);
                top = std::min(top, i / w);
                bottom = std::max(bottom, i / w);
            }
            const int cw = right - left + 1;
            const int ch = bottom - top + 1;
            if (cw >= 5 && ch >= 5) {
                int cTot[64]{}, cDark[64]{};
                for (int y = 0; y < 32; ++y) {
                    const int row = (top + (2 * y + 1) * ch / 64) * w + left;
                    for (int x = 0; x < 32; ++x) {
                        const DWORD p = pixels[row + (2 * x + 1) * cw / 64];
                        if (!p) continue;
                        const int cell = (y / 4) * 8 + x / 4;
                        ++cTot[cell];
                        if (p == 1) ++cDark[cell];
                    }
                }
                for (int i = 0; i < 64; ++i) {
                    if (cTot[i] >= 6) out.silhouette |= 1ULL << i;
                    if (cDark[i] >= 3) out.dark |= 1ULL << i;
                }
                out.aspect = 100 * cw / ch;
            }
        }
    }
    if (old) SelectObject(dc, old);
    if (bitmap) DeleteObject(bitmap);
    DeleteDC(dc);
    return out;
}

// Recognizes middle-click autoscroll / pan cursors from Chromium (Chrome/Edge/Electron/VS Code)
// and native Windows comctl32 without misclassifying system cursors, brushes, or grab hands.
CursorShape MatchPanCursor(HCURSOR cursor) {
    const PanFeatures f = ReadPanFeatures(cursor);
    if (!f.aspect || !f.silhouette || !f.dark) return CursorShape::Count;

    struct PanRef {
        uint64_t sil;
        uint64_t dark;
        int aspect;
        CursorShape shape;
        int maxDist;
    };
    static constexpr PanRef kRefs[] = {
        // Chromium / Chrome / Edge / Electron / VS Code pan cursors
        { 0x3c7effffffff7e3cULL, 0x7edb99ffff99db7eULL, 100, CursorShape::PanAll, 14 },
        { 0x3c7effffffff7e3cULL, 0x7ec381ffff81c37eULL, 100, CursorShape::PanH,   14 },
        { 0x3c7effffffff7e3cULL, 0x7edb99999999db7eULL, 100, CursorShape::PanV,   14 },
        { 0x3c7e7e3cffffff3cULL, 0x183c3c00007e3c18ULL,  76, CursorShape::PanN,   16 },
        { 0x0f0fcffff8f8fcfcULL, 0x040e0fc6e0f0f878ULL, 100, CursorShape::PanNE,  16 },
        { 0x7076ffffffff7670ULL, 0x002066e7e7662000ULL, 130, CursorShape::PanE,   16 },
        { 0xfcfcf8f8ffcf0f0fULL, 0x78f8f0e0c60f0e04ULL, 100, CursorShape::PanSE,  16 },
        { 0x3cffffff3c7e7e3cULL, 0x183c7e00003c3c18ULL,  76, CursorShape::PanS,   16 },
        { 0x3f3f1f1ffff3f0f0ULL, 0x1e1f0f0763f07020ULL, 100, CursorShape::PanSW,  16 },
        { 0x0e6effffffff6e0eULL, 0x000466e7e7660400ULL, 130, CursorShape::PanW,   16 },
        { 0xf0f0f3ff1f1f3f3fULL, 0x2070f063070f1f1eULL, 100, CursorShape::PanNW,  16 },

        // Native Windows comctl32 middle-click autoscroll cursors
        { 0x183c66dbdb663c18ULL, 0x183c42dbdb423c18ULL, 100, CursorShape::PanAll, 12 },
        { 0x187eff1818ff7e18ULL, 0x187e7e18187e7e18ULL,  61, CursorShape::PanV,   12 },
        { 0x246666ffff666624ULL, 0x006666ffff666600ULL, 162, CursorShape::PanH,   12 },
        { 0x183c18ffff7e3c18ULL, 0x18181800ff7e3c18ULL, 100, CursorShape::PanN,   11 },
        { 0x183c7effff183c18ULL, 0x183c7eff00181818ULL, 100, CursorShape::PanS,   11 },
        { 0x18387affff7a3818ULL, 0x103070f7f7703010ULL, 100, CursorShape::PanE,   11 },
        { 0x181c5effff5e1c18ULL, 0x080c0eefef0e0c08ULL, 100, CursorShape::PanW,   11 },
        { 0x86cfeff6f8fcfeffULL, 0x06c7e7f0f8fcfefeULL, 100, CursorShape::PanNE,  16 },
        { 0x61f3f76f1f3f7fffULL, 0x60e3e70f1f3f7f7fULL, 100, CursorShape::PanNW,  16 },
        { 0xfffefcf8f6efcf86ULL, 0xfefefcf8f0e7c706ULL, 100, CursorShape::PanSE,  16 },
        { 0xff7f3f1f6ff7f361ULL, 0x7f7f3f1f0fe7e360ULL, 100, CursorShape::PanSW,  16 },

        // Browser (Chrome/Edge/Electron) & Windows edge-case cursors:
        // Nearest-neighbor selection separates ZoomIn ('+') vs ZoomOut ('-') and PanAll/H/V cleanly across all DPI scales.
        { 0x80403e3f3f3f3f1eULL, 0xc0e07e2d3f3f2d1eULL, 100, CursorShape::ZoomIn,    12 },
        { 0x80403e3f3f3f3f1eULL, 0xc0e07e213f3f211eULL, 100, CursorShape::ZoomOut,   12 },
        { 0x3c3cffffffff3c3cULL, 0x3c34f7e781f7343cULL, 100, CursorShape::Cell,      12 },
        { 0x30381f3f1f4ff761ULL, 0x30391f3d31096741ULL,  71, CursorShape::Copy,      14 },
        { 0x30191f3f1f7ff3e0ULL, 0x38391f79112de7e1ULL,  68, CursorShape::Alias,     14 },
        { 0x18185affff5a1818ULL, 0x181818ffff181818ULL, 100, CursorShape::ColResize,  8 },
        { 0x18187effff7e1818ULL, 0x181818ffff181818ULL, 100, CursorShape::ColResize,  8 },
        { 0x1c1c1effff5e1c1cULL, 0x1c1c1cffff5e1c1cULL, 100, CursorShape::ColResize,  5 },
        { 0x183c3cffff3c3c18ULL, 0x181818ffff181818ULL, 100, CursorShape::RowResize,  8 },
        { 0x181c18ffffff3c18ULL, 0x181c18ffffff1c18ULL, 100, CursorShape::RowResize,  5 },
        { 0xff313131313131ffULL, 0xff313131313131ffULL,  77, CursorShape::VertText,  12 },
        { 0xbd818181818181bdULL, 0xbd818181818181bdULL,  52, CursorShape::VertText,  12 },
        { 0x181818ffff181818ULL, 0x0018187e7e181800ULL, 100, CursorShape::Cross,     10 },
        { 0x7cfcfeffff7c0c0cULL, 0x7c848285ff7c1c0cULL,  77, CursorShape::Hand,      12 },
        { 0x3c7ef3fbdfcf7e3cULL, 0x3c7ef3fbdfcf7e3cULL, 100, CursorShape::No,        10 }
    };

    int bestDist = 999;
    CursorShape bestShape = CursorShape::Count;
    for (const auto& ref : kRefs) {
        const int dSil = std::popcount(f.silhouette ^ ref.sil);
        const int dDark = std::popcount(f.dark ^ ref.dark);
        const int dAsp = std::abs(f.aspect - ref.aspect) / 6;
        const int total = dSil + dDark + dAsp;
        if (total <= ref.maxDist && total < bestDist) {
            bestDist = total;
            bestShape = ref.shape;
        }
    }
    return bestShape;
}

bool IsWindowCloaked(HWND hwnd) {
    DWORD cloaked = 0;
    HRESULT hr = DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    return SUCCEEDED(hr) && cloaked != 0;
}

bool IsOwnOverlay(HWND hwnd, const std::vector<HWND>& overlays) {
    for (HWND o : overlays) {
        if (o == hwnd) return true;
    }
    return false;
}

struct TokenPrivilegeInfo {
    bool elevated = false;
    bool uiAccess = false;
    DWORD integrityRid = SECURITY_MANDATORY_MEDIUM_RID;
};

TokenPrivilegeInfo QueryTokenPrivileges(HANDLE hProc) {
    TokenPrivilegeInfo info{};
    HANDLE hToken = nullptr;
    if (!OpenProcessToken(hProc, TOKEN_QUERY, &hToken)) {
        return info;
    }

    TOKEN_ELEVATION elev{};
    DWORD retLen = 0;
    if (GetTokenInformation(hToken, TokenElevation, &elev, sizeof(elev), &retLen)) {
        info.elevated = (elev.TokenIsElevated != 0);
    }

    DWORD uiAccess = 0;
    if (GetTokenInformation(hToken, TokenUIAccess, &uiAccess, sizeof(uiAccess), &retLen)) {
        info.uiAccess = (uiAccess != 0);
    }

    BYTE ilBuf[256]{};
    if (GetTokenInformation(hToken, TokenIntegrityLevel, ilBuf, sizeof(ilBuf), &retLen)) {
        auto* til = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(ilBuf);
        if (til && til->Label.Sid) {
            UCHAR subAuthCount = *GetSidSubAuthorityCount(til->Label.Sid);
            if (subAuthCount > 0) {
                info.integrityRid = *GetSidSubAuthority(til->Label.Sid, subAuthCount - 1);
            }
        }
    }

    CloseHandle(hToken);
    return info;
}

bool EqualsIgnoreCase(const wchar_t* a, const wchar_t* b) {
    return _wcsicmp(a, b) == 0;
}

// Windows 10/11 Z-Order Band IDs (returned by user32!GetWindowBand)
constexpr DWORD kZbidDefault                = 0;
constexpr DWORD kZbidDesktop                = 1;
constexpr DWORD kZbidUIAccess               = 2;
constexpr DWORD kZbidImmersiveBackground    = 12;
constexpr DWORD kZbidGenuineWindows         = 14;
constexpr DWORD kZbidImmersiveRestricted    = 15;
constexpr DWORD kZbidLock                   = 17;
constexpr DWORD kZbidAboveLockUX            = 18;

// Returns true when `targetBand` sits strictly above `selfBand` in Windows' visual Z-band hierarchy.
bool IsBandAboveSelf(DWORD targetBand, DWORD selfBand) {
    if (targetBand == kZbidDefault || targetBand == selfBand) return false;
    if (targetBand == kZbidImmersiveBackground) return false; // sits below standard desktop

    if (selfBand == kZbidDesktop || selfBand == kZbidDefault) {
        // Every non-desktop, non-background band (UIAccess, Immersive Notification / OpenWith,
        // Shell Flyouts, System Tools, Lock, etc.) renders strictly above ZBID_DESKTOP.
        return true;
    }

    if (selfBand == kZbidUIAccess) {
        // ZBID_UIACCESS renders above standard immersive/shell/system-tools bands,
        // but still sits below Genuine Windows, Restricted, Lock, and Above-Lock UX bands.
        return targetBand == kZbidGenuineWindows ||
               targetBand == kZbidImmersiveRestricted ||
               targetBand == kZbidLock ||
               targetBand == kZbidAboveLockUX ||
               targetBand > kZbidAboveLockUX;
    }

    return targetBand > selfBand;
}

bool IsSecuritySystemProcessName(const wchar_t* exeName) {
    static const wchar_t* kSecProcs[] = {
        L"LockApp.exe",
        L"CredentialUIBroker.exe",
        L"ConsentUI.exe",
        L"SmartScreen.exe",
        L"UserAccountBroker.exe"
    };
    for (const wchar_t* k : kSecProcs) {
        if (EqualsIgnoreCase(exeName, k)) return true;
    }
    return false;
}

// Chromium's window class is shared with Electron games. Only exempt browser
// executables, even for popup video windows that have no browser chrome.
bool IsBrowserProcessName(const wchar_t* name) {
    static constexpr const wchar_t* browsers[] = {
        L"chrome.exe", L"msedge.exe", L"firefox.exe", L"brave.exe", L"chromium.exe",
        L"vivaldi.exe", L"opera.exe", L"arc.exe", L"zen.exe", L"waterfox.exe",
        L"360se.exe", L"360chrome.exe", L"360chromex.exe", L"qqbrowser.exe",
        L"sogouexplorer.exe", L"maxthon.exe", L"floorp.exe"
    };
    for (const auto* browser : browsers) {
        if (EqualsIgnoreCase(name, browser)) return true;
    }
    return false;
}

bool IsCollapsedAutoHideTaskbarStrip(HWND hwnd) {
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, 64) <= 0) return false;
    if (!EqualsIgnoreCase(cls, L"Shell_TrayWnd") && !EqualsIgnoreCase(cls, L"Shell_SecondaryTrayWnd")) {
        return false;
    }
    RECT rc{};
    if (!GetWindowRect(hwnd, &rc)) return false;
    return (rc.right - rc.left <= 4) || (rc.bottom - rc.top <= 4);
}

bool IsTaskbarThumbnail(HWND hwnd) {
    wchar_t cls[64]{};
    return GetClassNameW(hwnd, cls, 64) > 0 && EqualsIgnoreCase(cls, L"TaskListThumbnailWnd");
}

bool IsNonOccludingTooltip(HWND hwnd) {
    wchar_t cls[64]{};
    if (GetClassNameW(hwnd, cls, 64) <= 0) return false;
    return EqualsIgnoreCase(cls, L"tooltips_class32") ||
           EqualsIgnoreCase(cls, L"SysShadow");
}

bool QueryProcessBaseName(HWND hwnd, std::wstring& outName) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0) return false;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return false;
    wchar_t path[1024]{};
    DWORD length = static_cast<DWORD>(std::size(path));
    const BOOL found = QueryFullProcessImageNameW(process, 0, path, &length);
    CloseHandle(process);
    if (!found || length == 0) return false;
    const wchar_t* slash = wcsrchr(path, L'\\');
    outName = slash ? (slash + 1) : path;
    return !outName.empty();
}

} // namespace

CursorGuard::CursorGuard() = default;

CursorGuard::~CursorGuard() {
    Shutdown();
}

bool CursorGuard::IsCurrentProcessUIAccess() {
    return QueryTokenPrivileges(GetCurrentProcess()).uiAccess;
}

bool CursorGuard::CreateTransparentCursorSlots() {
    // Give each slot its own unique transparent 32x32 cursor object so Windows maintains
    // a distinct shared HCURSOR handle per slot, enabling exact 1:1 shape identification!
    BYTE andMask[128];
    BYTE xorMask[128];
    std::memset(andMask, 0xFF, sizeof(andMask));
    std::memset(xorMask, 0x00, sizeof(xorMask));

    for (size_t i = 0; i < kSlotCount; ++i) {
        // Use a non-zero sentinel hotspot (17, 19) for slot 0 (standard Arrow hotspot is (0, 0))
        // so in-place SPI_SETCURSORS resets are reliably detected even when HCURSOR handle value is reused.
        const int hotX = (i == 0) ? 17 : static_cast<int>(i);
        const int hotY = (i == 0) ? 19 : 0;
        transparentCursors_[i] = CreateCursor(
            GetModuleHandleW(nullptr),
            hotX, hotY,
            32, 32,
            andMask, xorMask);
        if (!transparentCursors_[i]) return false;
    }
    return true;
}

bool CursorGuard::Initialize() {
    if (initialized_) return true;

    // Start from clean Windows cursors so we capture genuine native originals
    EmergencyRestoreSystemCursors();

    auto selfPriv = QueryTokenPrivileges(GetCurrentProcess());
    selfElevated_ = selfPriv.elevated;
    selfUIAccess_ = selfPriv.uiAccess;
    selfOverlayBand_ = selfUIAccess_ ? kZbidUIAccess : kZbidDesktop;
    selfBandQueried_ = false;
    cachedParsecHwnd_ = nullptr;
    lastRemoteCheckMs_ = 0;
    cachedRemoteActive_ = false;

    HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
    if (hUser32) {
        getWindowBand_ = reinterpret_cast<GetWindowBandFn>(GetProcAddress(hUser32, "GetWindowBand"));
    }

    slotActive_.fill(false);
    slotModified_.fill(false);
    slotMode_ = HardwareSlotMode::Native;
    for (size_t i = 0; i < kSlotCount; ++i) {
        HCURSOR shared = LoadCursorW(nullptr, kSlots[i].idcId);
        sharedHandles_[i] = shared;
        if (shared) {
            HCURSOR copy = static_cast<HCURSOR>(CopyIcon(shared));
            if (copy) {
                savedCursors_[i] = copy;
                slotActive_[i] = true;
            }
        }
    }

    if (!CreateTransparentCursorSlots()) {
        return false;
    }
    initialized_ = true;
    return true;
}

void CursorGuard::Shutdown() {
    slotMode_ = HardwareSlotMode::Native;
    selfBandQueried_ = false;
    lastRestoreAttemptMs_ = 0;
    cachedParsecHwnd_ = nullptr;
    lastRemoteCheckMs_ = 0;
    cachedRemoteActive_ = false;
    EmergencyRestoreSystemCursors();
    if (magInitialized_) {
        MagUninitialize();
        magInitialized_ = false;
        grabHidden.store(false);
    }
    grabCacheUntil_ = retryMagAfter_ = 0;

    for (size_t i = 0; i < kSlotCount; ++i) {
        if (transparentCursors_[i]) {
            DestroyCursor(transparentCursors_[i]);
            transparentCursors_[i] = nullptr;
        }
        if (customHardwareCursors_[i]) {
            DestroyCursor(customHardwareCursors_[i]);
            customHardwareCursors_[i] = nullptr;
        }
        if (savedCursors_[i]) {
            DestroyCursor(savedCursors_[i]);
            savedCursors_[i] = nullptr;
        }
        sharedHandles_[i] = nullptr;
    }
    hasCustomHardwareCursors_ = false;
    slotActive_.fill(false);
    slotModified_.fill(false);
    initialized_ = false;
}

void CursorGuard::EmergencyRestoreSystemCursors() {
    RestoreGrabCursor();
    SystemParametersInfoW(SPI_SETCURSORS, 0, nullptr, 0);
}

void CursorGuard::SetCustomHardwareCursors(
    const std::array<HCURSOR, kSlotCount>& cursors,
    const std::array<POINT, kSlotCount>& hotspots) {
    // Reject partial/invalid sets so existing valid hardware cursors are never overwritten with nulls
    for (size_t i = 0; i < kSlotCount; ++i) {
        if (!cursors[i]) {
            for (HCURSOR h : cursors) {
                if (h) DestroyCursor(h);
            }
            return;
        }
    }

    for (size_t i = 0; i < kSlotCount; ++i) {
        if (customHardwareCursors_[i]) {
            DestroyCursor(customHardwareCursors_[i]);
        }
        customHardwareCursors_[i] = cursors[i];
    }
    customSlot0Hotspot_ = hotspots[0];
    hasCustomHardwareCursors_ = true;

    // If CustomHardware is currently active, immediately push the refreshed 16 cursor slots
    if (initialized_ && slotMode_ == HardwareSlotMode::CustomHardware) {
        ApplySlotMode(HardwareSlotMode::CustomHardware, true);
    }
}

bool CursorGuard::IsRemoteSessionActive(ULONGLONG nowMs) {
    if (GetSystemMetrics(SM_REMOTESESSION) != 0 || GetSystemMetrics(SM_REMOTECONTROL) != 0) {
        cachedRemoteActive_ = true;
        return true;
    }

    // O(1) fast path: verify cached Parsec window handle + class prefix (prevents HWND reuse spoofing)
    if (cachedParsecHwnd_) {
        if (IsWindow(cachedParsecHwnd_)) {
            wchar_t cls[48]{};
            int len = GetClassNameW(cachedParsecHwnd_, cls, 48);
            if (len >= 18 && wcsncmp(cls, L"ParsecMinFrameRate", 18) == 0) {
                cachedRemoteActive_ = true;
                return true;
            }
        }
        // Cached Parsec HWND vanished or was recycled: immediately rescan once so window recreation
        // never falsely drops out of remote hardware cursor mode.
        cachedParsecHwnd_ = nullptr;
        lastRemoteCheckMs_ = 0;
    }

    if (lastRemoteCheckMs_ != 0 && (nowMs - lastRemoteCheckMs_ < 2500)) {
        return cachedRemoteActive_;
    }
    lastRemoteCheckMs_ = nowMs;

    HWND foundParsec = nullptr;
    EnumWindows([](HWND hwnd, LPARAM lParam) -> BOOL {
        wchar_t cls[48]{};
        int len = GetClassNameW(hwnd, cls, 48);
        if (len >= 18 && wcsncmp(cls, L"ParsecMinFrameRate", 18) == 0) {
            *reinterpret_cast<HWND*>(lParam) = hwnd;
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&foundParsec));

    cachedParsecHwnd_ = foundParsec;
    cachedRemoteActive_ = (foundParsec != nullptr);
    return cachedRemoteActive_;
}

void CursorGuard::ApplySlotMode(HardwareSlotMode targetMode, bool forceReinstall) {
    if (targetMode != HardwareSlotMode::Transparent) {
        RestoreGrabCursor();
    }
    if (!initialized_) return;

    if (targetMode == HardwareSlotMode::CustomHardware && !hasCustomHardwareCursors_) {
        targetMode = HardwareSlotMode::Native;
    }

    // Self-heal if Windows or another app externally called SPI_SETCURSORS while we armed non-native slots.
    // Verify both shared handle identity and slot 0's non-zero sentinel hotspot every 500ms.
    if (!forceReinstall && targetMode != HardwareSlotMode::Native &&
        slotMode_ == targetMode && slotModified_[0]) {
        HCURSOR curArrow = LoadCursorW(nullptr, kSlots[0].idcId);
        bool resetDetected = (curArrow && curArrow != sharedHandles_[0]);
        const ULONGLONG nowMs = GetTickCount64();
        if (!resetDetected && curArrow && (nowMs - lastSlotVerifyMs_ >= 500)) {
            lastSlotVerifyMs_ = nowMs;
            ICONINFO ii{};
            if (GetIconInfo(curArrow, &ii)) {
                if (ii.hbmMask) DeleteObject(ii.hbmMask);
                if (ii.hbmColor) DeleteObject(ii.hbmColor);
                const DWORD expectX = (targetMode == HardwareSlotMode::CustomHardware)
                    ? static_cast<DWORD>(customSlot0Hotspot_.x)
                    : 17u;
                const DWORD expectY = (targetMode == HardwareSlotMode::CustomHardware)
                    ? static_cast<DWORD>(customSlot0Hotspot_.y)
                    : 19u;
                if (ii.xHotspot != expectX || ii.yHotspot != expectY) {
                    resetDetected = true;
                }
            }
        }
        if (resetDetected) {
            slotModified_.fill(false);
            slotMode_ = HardwareSlotMode::Native;
            lastSlotVerifyMs_ = nowMs;
        }
    }

    if (!forceReinstall && slotMode_ == targetMode) return;

    if (targetMode == HardwareSlotMode::Transparent || targetMode == HardwareSlotMode::CustomHardware) {
        // RAII guard: keep Win11 CURSOR_CREATION_SCALING_NONE active around CopyIcon in CustomHardware
        // mode so copied system cursor handles never inherit thread-default DPI scaling.
        struct ScopedCursorCreationScalingNone {
            using Fn = UINT(WINAPI*)(UINT);
            Fn fn = nullptr;
            UINT prev = 0;
            explicit ScopedCursorCreationScalingNone(bool active) {
                if (!active) return;
                static const Fn cachedFn = []() -> Fn {
                    HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
                    return hUser32
                        ? reinterpret_cast<Fn>(GetProcAddress(hUser32, "SetThreadCursorCreationScaling"))
                        : nullptr;
                }();
                fn = cachedFn;
                if (fn) prev = fn(1u /* CURSOR_CREATION_SCALING_NONE */);
            }
            ~ScopedCursorCreationScalingNone() {
                if (fn && prev != 0) fn(prev);
            }
        } scalingGuard(targetMode == HardwareSlotMode::CustomHardware);

        const auto& srcArray = (targetMode == HardwareSlotMode::CustomHardware)
            ? customHardwareCursors_
            : transparentCursors_;
        const bool modeChanging = (slotMode_ != targetMode) || forceReinstall;
        bool anyApplied = false;
        for (size_t i = 0; i < kSlotCount; ++i) {
            if (!slotActive_[i] || !srcArray[i]) continue;
            if (modeChanging || !slotModified_[i]) {
                HCURSOR copy = static_cast<HCURSOR>(CopyIcon(srcArray[i]));
                if (copy) {
                    if (SetSystemCursor(copy, kSlots[i].ocrId)) {
                        slotModified_[i] = true;
                    } else {
                        DestroyCursor(copy);
                    }
                }
            }
            if (slotModified_[i]) {
                sharedHandles_[i] = LoadCursorW(nullptr, kSlots[i].idcId);
                anyApplied = true;
            }
        }
        slotMode_ = anyApplied ? targetMode : HardwareSlotMode::Native;
        if (anyApplied) {
            lastRestoreAttemptMs_ = 0;
            lastSlotVerifyMs_ = GetTickCount64();
        }
    } else {
        // Restore Native Windows system cursors
        ULONGLONG nowMs = GetTickCount64();
        if (lastRestoreAttemptMs_ != 0 && (nowMs - lastRestoreAttemptMs_ < 250)) {
            return;
        }
        lastRestoreAttemptMs_ = nowMs;

        bool anyStillModified = false;
        for (size_t i = 0; i < kSlotCount; ++i) {
            if (!slotModified_[i]) continue;
            bool slotRestored = false;
            if (savedCursors_[i]) {
                HCURSOR copy = static_cast<HCURSOR>(CopyIcon(savedCursors_[i]));
                if (copy) {
                    if (SetSystemCursor(copy, kSlots[i].ocrId)) {
                        slotRestored = true;
                    } else {
                        DestroyCursor(copy);
                    }
                }
            }
            if (slotRestored) {
                slotModified_[i] = false;
                sharedHandles_[i] = LoadCursorW(nullptr, kSlots[i].idcId);
            } else {
                anyStillModified = true;
            }
        }

        if (anyStillModified) {
            if (nowMs - lastEmergencyRestoreMs_ >= 1000) {
                lastEmergencyRestoreMs_ = nowMs;
                if (SystemParametersInfoW(SPI_SETCURSORS, 0, nullptr, 0) != FALSE) {
                    slotModified_.fill(false);
                    anyStillModified = false;
                }
            }
            for (size_t i = 0; i < kSlotCount; ++i) {
                if (slotActive_[i]) {
                    sharedHandles_[i] = LoadCursorW(nullptr, kSlots[i].idcId);
                }
            }
        }

        if (!anyStillModified) {
            slotMode_ = HardwareSlotMode::Native;
            lastRestoreAttemptMs_ = 0;
        }
    }
}

bool CursorGuard::TryAppCursor(HCURSOR cursor, ULONGLONG now, CursorShape& shape) {
    if (!cursor || !initialized_ || now < retryMagAfter_) return false;
    // Cache misses as well as hits, but expire them in case Windows reuses handles.
    if (cursor != grabCursor_ || now >= grabCacheUntil_) {
        grabCursor_ = cursor;
        grabCacheUntil_ = now + 1000;
        cachedGrab_ = MatchGrabCursor(cursor);
        if (cachedGrab_ == CursorShape::Count) {
            cachedGrab_ = MatchPanCursor(cursor);
        }
    }
    if (cachedGrab_ == CursorShape::Count) return false;

    // An application-owned HCURSOR cannot be hidden via SetSystemCursor. This
    // temporary override leaves GetCursorInfo intact for the next frame.
    if (!grabHidden.load()) {
        if (!magInitialized_) magInitialized_ = MagInitialize() != FALSE;
        if (!magInitialized_ || !MagShowSystemCursor(FALSE)) {
            retryMagAfter_ = now + 2000;
            return false;
        }
        grabHidden.store(true);
    }
    shape = cachedGrab_;
    // Some applications keep the open hand set for the entire drag.
    const int primary = GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
    if (shape == CursorShape::Grab && (GetAsyncKeyState(primary) & 0x8000)) {
        shape = CursorShape::Grabbing;
    }
    return true;
}

bool CursorGuard::DetectShapeFromHandle(HCURSOR hCur, CursorShape& outShape) const {
    if (!hCur) return false;
    for (size_t i = 0; i < kSlotCount; ++i) {
        if (!slotModified_[i]) continue;
        if ((sharedHandles_[i] && hCur == sharedHandles_[i]) ||
            hCur == LoadCursorW(nullptr, kSlots[i].idcId)) {
            outShape = kSlots[i].shape;
            return true;
        }
    }
    return false;
}

bool CursorGuard::IsFullscreenAppActive(HWND fg) const {
    // Pure local Win32 check (zero Explorer/Shell RPC like SHQueryUserNotificationState,
    // which can block when installers refresh Shell icons or Explorer is busy).
    if (!fg || !IsWindowVisible(fg) || IsIconic(fg)) return false;

    wchar_t cls[64]{};
    GetClassNameW(fg, cls, 64);
    if (wcscmp(cls, L"Progman") == 0 ||
        wcscmp(cls, L"WorkerW") == 0 ||
        wcscmp(cls, L"Shell_TrayWnd") == 0 ||
        wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0) {
        return false;
    }

    LONG_PTR style = GetWindowLongPtrW(fg, GWL_STYLE);
    if ((style & WS_CAPTION) != 0) {
        return false;
    }

    RECT wr{};
    if (!GetWindowRect(fg, &wr)) return false;
    HMONITOR mon = MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return false;

    if (wr.left <= mi.rcMonitor.left + 1 &&
        wr.top <= mi.rcMonitor.top + 1 &&
        wr.right >= mi.rcMonitor.right - 1 &&
        wr.bottom >= mi.rcMonitor.bottom - 1) {
        if (IsWindowCloaked(fg)) return false;
        std::wstring baseName;
        if (!QueryProcessBaseName(fg, baseName)) return true;
        return !IsBrowserProcessName(baseName.c_str());
    }
    return false;
}

bool CursorGuard::IsDisabledProcessForeground(
    HWND fg,
    const std::vector<std::string>& disabledProcesses) const {
    if (disabledProcesses.empty() || !fg || !IsWindowVisible(fg) || IsIconic(fg)) {
        return false;
    }
    std::wstring baseName;
    if (!QueryProcessBaseName(fg, baseName)) return false;

    std::wstring baseNoExt = baseName;
    if (baseNoExt.size() > 4 && _wcsicmp(baseNoExt.c_str() + baseNoExt.size() - 4, L".exe") == 0) {
        baseNoExt.resize(baseNoExt.size() - 4);
    }
    for (const auto& entry : disabledProcesses) {
        if (entry.empty()) continue;
        int wlen = MultiByteToWideChar(CP_UTF8, 0, entry.c_str(), -1, nullptr, 0);
        if (wlen <= 1) continue;
        std::wstring target(static_cast<size_t>(wlen - 1), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, entry.c_str(), -1, target.data(), wlen);
        if (_wcsicmp(baseName.c_str(), target.c_str()) == 0 ||
            _wcsicmp(baseNoExt.c_str(), target.c_str()) == 0) {
            return true;
        }
    }
    return false;
}

// Returns true ONLY when Windows strictly forbids our overlay from sitting above this window:
//  - Strictly higher Z-Order Band (authoritative user32!GetWindowBand)
//  - Security/Lock/UAC dialog process
//  - Elevated/UIAccess topmost process when FluidCursor itself lacks matching privilege
// NOTE: Does NOT blindly blacklist same-band ZBID_DESKTOP windows like Shell_TrayWnd (Win11 Taskbar),
// ApplicationFrameWindow (Win11 Settings/Store/Terminal), or TopLevelWindowForOverflowXamlIsland!
bool CursorGuard::IsStrictlyUnliftableWindow(HWND hitHwnd, HWND rootHwnd, DWORD selfBand) const {
    HWND bandTarget = rootHwnd ? rootHwnd : hitHwnd;
    if (!bandTarget) return false;

    // 1. Authoritative kernel Z-Order Band comparison
    if (getWindowBand_) {
        DWORD targetBand = 0;
        if (getWindowBand_(bandTarget, &targetBand) && IsBandAboveSelf(targetBand, selfBand)) {
            return true;
        }
        if (hitHwnd && hitHwnd != bandTarget) {
            DWORD hitBand = 0;
            if (getWindowBand_(hitHwnd, &hitBand) && IsBandAboveSelf(hitBand, selfBand)) {
                return true;
            }
        }
    }

    DWORD pid = 0;
    GetWindowThreadProcessId(bandTarget, &pid);
    if (pid == 0 || pid == GetCurrentProcessId()) {
        return false;
    }

    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) {
        // Access denied indicates a protected / elevated / PPL system process
        return (GetLastError() == ERROR_ACCESS_DENIED);
    }

    bool unliftable = false;
    auto priv = QueryTokenPrivileges(hProc);

    // Check if the window is actually topmost before treating an elevated app as unliftable
    // (a normal non-topmost elevated window sits BELOW our WS_EX_TOPMOST overlay cleanly!).
    LONG_PTR exStyle = GetWindowLongPtrW(bandTarget, GWL_EXSTYLE);
    bool targetIsTopmost = (exStyle & WS_EX_TOPMOST) != 0;
    if (targetIsTopmost &&
        ((!selfElevated_ && !selfUIAccess_ && priv.elevated) ||
         (!selfUIAccess_ && priv.uiAccess) ||
         (!selfElevated_ && !selfUIAccess_ && priv.integrityRid >= SECURITY_MANDATORY_HIGH_RID))) {
        unliftable = true;
    }

    if (!unliftable) {
        wchar_t pathBuf[MAX_PATH]{};
        DWORD pathLen = MAX_PATH;
        if (QueryFullProcessImageNameW(hProc, 0, pathBuf, &pathLen) && pathLen > 0) {
            const wchar_t* slash = wcsrchr(pathBuf, L'\\');
            const wchar_t* exeName = slash ? (slash + 1) : pathBuf;
            if (IsSecuritySystemProcessName(exeName)) {
                unliftable = true;
            }
        }
    }

    CloseHandle(hProc);
    return unliftable;
}

bool CursorGuard::IsPointOccludedAboveOverlays(
    POINT pt,
    const std::vector<HWND>& overlayWindows,
    bool& outRequestTopmost,
    bool& outHardOccluded) {

    outRequestTopmost = false;
    outHardOccluded = false;

    if (!selfBandQueried_ && !overlayWindows.empty() && getWindowBand_) {
        DWORD queried = 0;
        if (getWindowBand_(overlayWindows[0], &queried) && queried != kZbidDefault) {
            selfOverlayBand_ = queried;
            selfBandQueried_ = true;
        }
    }

    // Fast path: check window directly under cursor for hung-app safety or strictly higher OS band
    HWND hit = WindowFromPoint(pt);
    if (hit) {
        HWND hitRoot = GetAncestor(hit, GA_ROOT);
        if (!hitRoot) hitRoot = hit;
        if (!IsOwnOverlay(hitRoot, overlayWindows)) {
            if (IsHungAppWindow(hitRoot)) {
                return true;
            }
            if (hitRoot != cachedHitRoot_) {
                cachedHitRoot_ = hitRoot;
                cachedHitUnliftable_ = IsStrictlyUnliftableWindow(hit, hitRoot, selfOverlayBand_);
                lastZOrderPollMs_ = 0; // re-verify live Z-order immediately on top-level window transition
            }
            if (cachedHitUnliftable_) {
                outHardOccluded = true;
                return true;
            }
        }
    }

    const ULONGLONG nowMs = GetTickCount64();
    if (nowMs - lastZOrderPollMs_ < 64) {
        return cachedZOrderOccluded_;
    }
    lastZOrderPollMs_ = nowMs;
    cachedZOrderOccluded_ = false;

    if (overlayWindows.empty()) return false;

    HWND targetOverlay = nullptr;
    for (HWND o : overlayWindows) {
        RECT r{};
        if (GetWindowRect(o, &r) && PtInRect(&r, pt)) {
            targetOverlay = o;
            break;
        }
    }
    // Account for the intentional 1px anti-MPO / auto-hide taskbar edge inset so touching the
    // outermost screen pixel does not flash back to the native cursor.
    if (!targetOverlay) {
        for (HWND o : overlayWindows) {
            RECT r{};
            if (GetWindowRect(o, &r)) {
                if (pt.x >= r.left - 2 && pt.x <= r.right + 2 &&
                    pt.y >= r.top - 2 && pt.y <= r.bottom + 2) {
                    targetOverlay = o;
                    break;
                }
            }
        }
    }
    // Single movable UpdateLayeredWindow overlay: cursor may have jumped away from the previous frame's
    // dirty rect or the overlay may be in its 1x1 transparent blank state. As long as pt lies on a real
    // monitor and overlayWindows[0] is a valid visible window, use it as the DWM Z-order anchor.
    if (!targetOverlay && !overlayWindows.empty() &&
        IsWindow(overlayWindows[0]) &&
        MonitorFromPoint(pt, MONITOR_DEFAULTTONULL) != nullptr) {
        targetOverlay = overlayWindows[0];
    }
    // Never suppress the native cursor on an unattached monitor or a hidden overlay.
    if (!targetOverlay || !IsWindowVisible(targetOverlay) || IsIconic(targetOverlay) ||
        IsWindowCloaked(targetOverlay)) {
        cachedZOrderOccluded_ = true;
        return true;
    }

    // Ground-truth DWM compositor Z-order walk: ONLY yield if a visible, non-cloaked window
    // covering `pt` is ACTUALLY sitting above `targetOverlay` AND cannot be lifted over!
    int inspected = 0;
    for (HWND w = GetWindow(targetOverlay, GW_HWNDPREV);
         w != nullptr && inspected < 256;
         w = GetWindow(w, GW_HWNDPREV), ++inspected) {

        if (IsOwnOverlay(w, overlayWindows)) continue;
        if (!IsWindowVisible(w) || IsIconic(w)) continue;

        RECT wr{};
        if (!GetWindowRect(w, &wr)) continue;
        if (wr.right - wr.left <= 2 || wr.bottom - wr.top <= 2) continue;
        if (!PtInRect(&wr, pt)) continue;

        // A thumbnail may use a transparent layered host while Peek is animating.
        const bool thumbnail = IsTaskbarThumbnail(w);
        LONG_PTR exStyle = GetWindowLongPtrW(w, GWL_EXSTYLE);
        if (!thumbnail && (exStyle & WS_EX_TRANSPARENT) && (exStyle & WS_EX_LAYERED)) continue;

        if (IsWindowCloaked(w)) continue;

        // Never fight the 2px collapsed auto-hide taskbar trigger strip or transient hover tooltips
        if (IsCollapsedAutoHideTaskbarStrip(w) || IsNonOccludingTooltip(w)) {
            continue;
        }

        if (!IsStrictlyUnliftableWindow(w, w, selfOverlayBand_)) {
            // Same-band topmost popup (e.g. clicked Taskbar, Tray Overflow, #32768 context menu,
            // Win11 Settings popup): lift our overlay smoothly above it!
            if (w != lastLiftAttemptHwnd_) {
                lastLiftAttemptHwnd_ = w;
                liftAttemptsForHwnd_ = 0;
                lastLiftAttemptMs_ = 0;
            }
            if (liftAttemptsForHwnd_ == 0 || (nowMs - lastLiftAttemptMs_ >= 280)) {
                ++liftAttemptsForHwnd_;
                lastLiftAttemptMs_ = nowMs;
                outRequestTopmost = true;
                lastZOrderPollMs_ = 0;
                // Grace window while async SWP_ASYNCWINDOWPOS completes so same-band lifts don't flash native cursor
                if (!thumbnail && liftAttemptsForHwnd_ <= 2) {
                    return false;
                }
            }
            if (!thumbnail && liftAttemptsForHwnd_ <= 2 && (nowMs - lastLiftAttemptMs_ < 90)) {
                return false;
            }
        } else {
            outHardOccluded = true;
        }

        cachedZOrderOccluded_ = true;
        return true;
    }

    // No visible window above our overlay at `pt`: reset stubborn-lift tracker
    lastLiftAttemptHwnd_ = nullptr;
    liftAttemptsForHwnd_ = 0;
    return false;
}

CursorGuardState CursorGuard::Update(
    bool userEnabled,
    bool wantHideSystemCursors,
    bool pauseInFullscreen,
    bool desktopAccessible,
    POINT cursorPt,
    const std::vector<HWND>& overlayWindows,
    const std::vector<std::string>& disabledProcesses,
    bool preferHardwareCursor) {

    CursorGuardState result{};
    result.mode = CursorControlMode::Suspended;
    result.shape = CursorShape::Arrow;

    if (!desktopAccessible) {
        ApplySlotMode(HardwareSlotMode::Native);
        return result;
    }

    if (!userEnabled || overlayWindows.empty()) {
        ApplySlotMode(HardwareSlotMode::Native);
        return result;
    }

    const ULONGLONG nowMs = GetTickCount64();
    if (pauseInFullscreen || !disabledProcesses.empty()) {
        HWND foreground = GetForegroundWindow();
        if (foreground != lastForeground_ || nowMs - lastFullscreenCheckMs_ >= 250) {
            lastForeground_ = foreground;
            lastFullscreenCheckMs_ = nowMs;
            cachedFullscreen_ =
                (pauseInFullscreen && IsFullscreenAppActive(foreground)) ||
                IsDisabledProcessForeground(foreground, disabledProcesses);
        }
        if (cachedFullscreen_) {
            ApplySlotMode(HardwareSlotMode::Native);
            return result;
        }
    }

    const bool wantCustomHw = wantHideSystemCursors && preferHardwareCursor && hasCustomHardwareCursors_;

    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    if (!GetCursorInfo(&ci) || (ci.flags & CURSOR_SHOWING) == 0) {
        // When Windows hides the cursor (e.g. "Hide pointer while typing" or unfocused remote window),
        // keep armed slots intact — and in CustomHardware mode pre-arm the 16 custom slots so the very
        // first frame when the pointer reappears never flashes Windows' native white arrow!
        RestoreGrabCursor();
        if (wantCustomHw) {
            ApplySlotMode(HardwareSlotMode::CustomHardware);
            result.hardwareCursorActive = (slotMode_ == HardwareSlotMode::CustomHardware);
        }
        return result;
    }

    bool requestTopmost = false;
    bool hardOccluded = false;
    bool rawOccluded = IsPointOccludedAboveOverlays(cursorPt, overlayWindows, requestTopmost, hardOccluded);
    result.requestTopmostRefresh = requestTopmost;
    if (rawOccluded != occludedState_) {
        if (hardOccluded) {
            occludedState_ = rawOccluded;
            lastOcclusionChangeMs_ = nowMs;
        } else {
            const ULONGLONG debounceMs = rawOccluded ? 55 : 40;
            if (nowMs - lastOcclusionChangeMs_ >= debounceMs) {
                occludedState_ = rawOccluded;
                lastOcclusionChangeMs_ = nowMs;
            }
        }
    } else {
        lastOcclusionChangeMs_ = nowMs;
    }

    if (wantCustomHw) {
        // Physical 0.0ms hardware cursor mode:
        //  - NEVER invoke MagShowSystemCursor(FALSE) so remote sessions (even with excludeFromCapture) never lose cursor.
        //  - Arm CustomHardware BEFORE occlusion early return so moving over taskbar/Start menu/elevated windows
        //    keeps our custom hardware cursor visible without flashing back to the native white arrow.
        RestoreGrabCursor();
        ApplySlotMode(HardwareSlotMode::CustomHardware);
        result.hardwareCursorActive = (slotMode_ == HardwareSlotMode::CustomHardware);

        if (occludedState_) {
            return result; // Hide overlay trail behind occluding window while keeping hardware cursor active
        }
        CursorShape detected = CursorShape::Arrow;
        if (DetectShapeFromHandle(ci.hCursor, detected)) {
            result.shape = detected;
        }
        result.mode = CursorControlMode::TrailOnly;
        return result;
    }

    if (occludedState_) {
        ApplySlotMode(HardwareSlotMode::Native);
        return result;
    }

    if (!wantHideSystemCursors) {
        ApplySlotMode(HardwareSlotMode::Native);
        result.mode = CursorControlMode::TrailOnly;
        return result;
    }

    // Hide all 16 standard system slots (including IDC_WAIT / IDC_APPSTARTING!)
    // so our unified GPU SDF renderer draws every shape & animated spinner smoothly!
    ApplySlotMode(HardwareSlotMode::Transparent);

    CursorShape detected = CursorShape::Arrow;
    const bool standard = DetectShapeFromHandle(ci.hCursor, detected);
    const bool appShape = !standard && TryAppCursor(ci.hCursor, nowMs, detected);
    if (!appShape) RestoreGrabCursor();
    if (standard || appShape) {
        result.mode = CursorControlMode::CustomCursorAndTrail;
        result.shape = detected;
        return result;
    }

    // Unrecognized custom application cursor (e.g. Photoshop brush):
    // OS still shows the genuine custom cursor; we render trail only when fast-moving.
    result.mode = CursorControlMode::TrailOnly;
    result.shape = CursorShape::Arrow;
    return result;
}

} // namespace fc
