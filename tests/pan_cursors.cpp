// cl /std:c++20 /EHsc /utf-8 /DUNICODE /D_UNICODE /DNOMINMAX tests\pan_cursors.cpp user32.lib gdi32.lib dwmapi.lib advapi32.lib magnification.lib
#include "../src/cursor_guard.cpp"
#include <cstdio>

using fc::CursorShape;

struct ExpectEntry {
    int id;
    CursorShape expected;
};

bool VerifyDll(const wchar_t* path, const ExpectEntry* entries, size_t count, const char* label) {
    HMODULE mod = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    if (!mod) {
        std::printf("SKIP %s (not found)\n", label);
        return true;
    }
    int okCount = 0;
    for (size_t i = 0; i < count; ++i) {
        // Test all real Windows DPI cursor sizes (100%=32, 125%=40, 150%=48, 200%=64, 300%=96)
        for (int sz : {32, 40, 48, 64, 96}) {
            auto cur = static_cast<HCURSOR>(LoadImageW(mod, MAKEINTRESOURCEW(entries[i].id), IMAGE_CURSOR, sz, sz, 0));
            if (!cur) continue;
            CursorShape grabGot = fc::MatchGrabCursor(cur);
            CursorShape got = (grabGot != CursorShape::Count) ? grabGot : fc::MatchPanCursor(cur);
            DestroyCursor(cur);
            if (got != entries[i].expected) {
                std::printf("FAIL %s id=%d sz=%d: expected=%d got=%d\n",
                            label, entries[i].id, sz,
                            static_cast<int>(entries[i].expected), static_cast<int>(got));
                FreeLibrary(mod);
                return false;
            }
            ++okCount;
        }
    }
    FreeLibrary(mod);
    std::printf("PASS %s (%d size variants matched 100%%)\n", label, okCount);
    return true;
}

int wmain(int argc, wchar_t** argv) {
    // 1. Negative & synonym test: no standard Windows system cursor may ever be misclassified as a different shape
    struct SysCheck { LPCWSTR id; CursorShape selfShape; };
    for (auto sc : {
            SysCheck{IDC_ARROW, CursorShape::Arrow}, SysCheck{IDC_HAND, CursorShape::Hand},
            SysCheck{IDC_IBEAM, CursorShape::IBeam}, SysCheck{IDC_SIZEWE, CursorShape::ResizeH},
            SysCheck{IDC_SIZENS, CursorShape::ResizeV}, SysCheck{IDC_SIZENWSE, CursorShape::ResizeNWSE},
            SysCheck{IDC_SIZENESW, CursorShape::ResizeNESW}, SysCheck{IDC_CROSS, CursorShape::Cross},
            SysCheck{IDC_SIZEALL, CursorShape::MoveAll}, SysCheck{IDC_APPSTARTING, CursorShape::AppStarting},
            SysCheck{IDC_WAIT, CursorShape::Wait}, SysCheck{IDC_NO, CursorShape::No},
            SysCheck{IDC_HELP, CursorShape::Help}, SysCheck{IDC_UPARROW, CursorShape::UpArrow}}) {
        HCURSOR c = LoadCursorW(nullptr, sc.id);
        if (c) {
            CursorShape got = fc::MatchPanCursor(c);
            if (got != CursorShape::Count && got != sc.selfShape) {
                std::printf("FAIL negative test: system cursor %zu misclassified as %d!\n",
                            reinterpret_cast<size_t>(sc.id), static_cast<int>(got));
                return 1;
            }
        }
    }
    std::printf("PASS system cursors negative & synonym test\n");

    static constexpr ExpectEntry kChrome[] = {
        { 50110, CursorShape::Alias   },
        { 50111, CursorShape::Cell    },
        { 50113, CursorShape::Copy    },
        { 50116, CursorShape::PanE    },
        { 50117, CursorShape::PanAll  },
        { 50118, CursorShape::PanH    },
        { 50119, CursorShape::PanV    },
        { 50120, CursorShape::PanN    },
        { 50121, CursorShape::PanNE   },
        { 50122, CursorShape::PanNW   },
        { 50123, CursorShape::PanS    },
        { 50124, CursorShape::PanSE   },
        { 50125, CursorShape::PanSW   },
        { 50126, CursorShape::PanW    },
        { 50129, CursorShape::ZoomIn  },
        { 50130, CursorShape::ZoomOut }
    };
    static constexpr ExpectEntry kComctl[] = {
        { 106, CursorShape::ColResize },
        { 107, CursorShape::ColResize },
        { 108, CursorShape::Hand      },
        { 109, CursorShape::PanV      },
        { 110, CursorShape::PanH      },
        { 111, CursorShape::PanAll    },
        { 112, CursorShape::PanN      },
        { 113, CursorShape::PanS      },
        { 114, CursorShape::PanE      },
        { 115, CursorShape::PanW      },
        { 116, CursorShape::PanNE     },
        { 117, CursorShape::PanNW     },
        { 118, CursorShape::PanSE     },
        { 119, CursorShape::PanSW     },
        { 135, CursorShape::RowResize }
    };
    static constexpr ExpectEntry kOle[] = {
        { 1, CursorShape::No }
    };

    bool ok = true;
    ok &= VerifyDll(L"C:\\Windows\\System32\\comctl32.dll", kComctl, std::size(kComctl), "comctl32.dll");
    ok &= VerifyDll(L"C:\\Windows\\System32\\ole32.dll", kOle, std::size(kOle), "ole32.dll");
    if (argc >= 2) {
        ok &= VerifyDll(argv[1], kChrome, std::size(kChrome), "chrome.dll");
    }
    return ok ? 0 : 2;
}
