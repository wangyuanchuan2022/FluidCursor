#include "config.h"
#include "cursor_guard.h"
#include "motion_engine.h"
#include "d3d_renderer.h"
#include "settings_ui.h"
#include "tray_ui.h"
#include "uiaccess_installer.h"

#pragma comment(linker, "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='amd64' publicKeyToken='6595b64144ccf1df' language='*'\"")

#include <Windows.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <objbase.h>
#include <timeapi.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

#ifndef PROCESS_POWER_THROTTLING_EXECUTION_SPEED
#define PROCESS_POWER_THROTTLING_EXECUTION_SPEED 0x1
#endif

#ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif

namespace {

using namespace fc;

constexpr UINT WM_APP_UPDATE_TRAY      = WM_APP + 20;
constexpr UINT WM_APP_OPEN_SETTINGS    = WM_APP + 23;

struct HardwareCursorVisualKey {
    ThemePreset preset = ThemePreset::Mist;
    CursorStyle cursorStyle = CursorStyle::Skydive;
    TrailStyle trailStyle = TrailStyle::Comet;
    int arrowSizeTenths = 220;
    int arrowOpacityPct = 94;
    int glowStrengthPct = 18;
    int scalePct = 100;
    std::string customColorHex;
    std::string customAccentHex;
    std::string customTrailHex;

    bool operator==(const HardwareCursorVisualKey& o) const {
        return preset == o.preset &&
               cursorStyle == o.cursorStyle &&
               trailStyle == o.trailStyle &&
               arrowSizeTenths == o.arrowSizeTenths &&
               arrowOpacityPct == o.arrowOpacityPct &&
               glowStrengthPct == o.glowStrengthPct &&
               scalePct == o.scalePct &&
               customColorHex == o.customColorHex &&
               customAccentHex == o.customAccentHex &&
               customTrailHex == o.customTrailHex;
    }
    bool operator!=(const HardwareCursorVisualKey& o) const { return !(*this == o); }
};

HardwareCursorVisualKey MakeHardwareCursorKey(const AppConfig& cfg, float effectiveScale) {
    HardwareCursorVisualKey k{};
    k.preset = cfg.preset;
    k.cursorStyle = cfg.cursorStyle;
    k.trailStyle = cfg.trailStyle;
    k.arrowSizeTenths = static_cast<int>(std::lround(cfg.arrowSize * 10.0f));
    k.arrowOpacityPct = static_cast<int>(std::lround(cfg.arrowOpacity * 100.0f));
    k.glowStrengthPct = static_cast<int>(std::lround(cfg.glowStrength * 100.0f));
    k.scalePct = static_cast<int>(std::lround(effectiveScale * 100.0f));
    k.customColorHex = cfg.customColorHex;
    k.customAccentHex = cfg.customAccentHex;
    k.customTrailHex = cfg.customTrailHex;
    return k;
}

// Explicitly opt out of Windows 11 EcoQoS and Timer-Resolution Throttling.
// Without this, closing the last visible WS_EX_APPWINDOW (e.g. Settings) causes Win11 to
// ignore timeBeginPeriod(1) and throttle our render thread timer to 15.6ms (~64Hz stutter)!
void DisableProcessPowerThrottling() {
    PROCESS_POWER_THROTTLING_STATE pts{};
    pts.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    pts.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED |
                      PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    pts.StateMask = 0;
    if (!SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pts, sizeof(pts))) {
        // Fallback for older Windows 10 builds that do not recognize IGNORE_TIMER_RESOLUTION
        pts.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        pts.StateMask = 0;
        SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pts, sizeof(pts));
    }
}

bool ParseSemverTriplet(const std::string& raw, int out[3]) {
    out[0] = out[1] = out[2] = 0;
    size_t start = 0;
    while (start < raw.size() && (raw[start] == 'v' || raw[start] == 'V' || raw[start] == ' ')) ++start;
    int idx = 0;
    int val = 0;
    bool hasDigit = false;
    for (size_t i = start; i <= raw.size() && idx < 3; ++i) {
        char c = (i < raw.size()) ? raw[i] : '.';
        if (c >= '0' && c <= '9') {
            val = val * 10 + (c - '0');
            hasDigit = true;
        } else if (c == '.' || c == '-' || i == raw.size()) {
            if (!hasDigit) return false;
            out[idx++] = val;
            val = 0;
            hasDigit = false;
            if (c == '-') break;
        } else {
            break;
        }
    }
    return idx >= 2;
}

bool IsVersionNewer(const std::string& remoteTag, const std::string& localVer) {
    int r[3]{}, l[3]{};
    if (!ParseSemverTriplet(remoteTag, r) || !ParseSemverTriplet(localVer, l)) return false;
    for (int i = 0; i < 3; ++i) {
        if (r[i] != l[i]) return r[i] > l[i];
    }
    return false;
}

bool FetchLatestGitHubReleaseTag(std::string& outTag) {
    outTag.clear();
    HINTERNET hSession = WinHttpOpen(
        L"FluidCursor/1.5",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0);
    if (!hSession) return false;

    WinHttpSetTimeouts(hSession, 4000, 4000, 5000, 5000);
    HINTERNET hConnect = WinHttpConnect(hSession, L"api.github.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        return false;
    }

    HINTERNET hRequest = WinHttpOpenRequest(
        hConnect, L"GET", L"/repos/lyfiiu/FluidCursor/releases/latest",
        nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!hRequest) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return false;
    }

    bool ok = false;
    const wchar_t* headers = L"Accept: application/vnd.github+json\r\n";
    if (WinHttpSendRequest(hRequest, headers, static_cast<DWORD>(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(hRequest, nullptr)) {
        DWORD statusCode = 0;
        DWORD statusSize = sizeof(statusCode);
        WinHttpQueryHeaders(
            hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX);
        if (statusCode == 200) {
            std::string body;
            DWORD avail = 0;
            while (WinHttpQueryDataAvailable(hRequest, &avail) && avail > 0 && body.size() < 65536) {
                std::string chunk(avail, '\0');
                DWORD read = 0;
                if (!WinHttpReadData(hRequest, chunk.data(), avail, &read) || read == 0) break;
                chunk.resize(read);
                body += chunk;
            }
            size_t pos = body.find("\"tag_name\"");
            if (pos != std::string::npos) {
                pos = body.find(':', pos + 10);
                if (pos != std::string::npos) {
                    size_t q1 = body.find('"', pos + 1);
                    size_t q2 = (q1 != std::string::npos) ? body.find('"', q1 + 1) : std::string::npos;
                    if (q1 != std::string::npos && q2 != std::string::npos) {
                        outTag = body.substr(q1 + 1, q2 - q1 - 1);
                        ok = !outTag.empty();
                    }
                }
            }
        }
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return ok;
}

struct PendingSample {
    float x;
    float y;
    double t;
};

struct PendingClick {
    bool down;
    float x;
    float y;
    double t;
};

class AppController {
public:
    AppController() {
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        qpcFreq_ = static_cast<double>(freq.QuadPart);
    }

    double NowSec() const {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        return static_cast<double>(now.QuadPart) / qpcFreq_;
    }

    std::wstring GetExeDirectory() const {
        wchar_t buf[MAX_PATH]{};
        GetModuleFileNameW(nullptr, buf, MAX_PATH);
        std::wstring path(buf);
        size_t pos = path.find_last_of(L"\\/");
        return (pos == std::wstring::npos) ? L"." : path.substr(0, pos);
    }

    int Run(HINSTANCE hInstance, const std::wstring& previewOutPath, const std::wstring& shapesOutPath, const std::wstring& recoveryOutPath, bool openSettingsOnStart) {
        hInstance_ = hInstance;
        uiAccessActive_ = CursorGuard::IsCurrentProcessUIAccess();
        std::wstring cfgPath = GetExeDirectory() + L"\\config.json";
        configMgr_ = std::make_unique<ConfigManager>(cfgPath);
        configMgr_->Load();

        // Offline GPU visual verification modes
        if (!previewOutPath.empty() || !shapesOutPath.empty() || !recoveryOutPath.empty()) {
            D3DRenderer renderer;
            if (!renderer.InitializeDeviceOnly()) return 2;
            bool ok = true;
            if (!previewOutPath.empty()) {
                ok = ok && renderer.RenderVerificationSheet(previewOutPath, configMgr_->Get());
            }
            if (!shapesOutPath.empty()) {
                ok = ok && renderer.RenderShapesShowcase(shapesOutPath, configMgr_->Get());
            }
            if (!recoveryOutPath.empty()) {
                ok = ok && renderer.RenderRecoveryShowcase(recoveryOutPath, configMgr_->Get());
            }
            renderer.Shutdown();
            return ok ? 0 : 3;
        }

        // Single-instance check: re-launching FluidCursor.exe when already running focuses/opens Settings!
        // (Acts as a zero-friction safety hatch if the user enabled "Hide Tray Icon".)
        HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\FluidCursor_SingleInstance_Mutex");
        if (!mutex || GetLastError() == ERROR_ALREADY_EXISTS) {
            if (mutex) CloseHandle(mutex);
            if (HWND existing = FindWindowW(L"FluidCursorHostWindowClass", nullptr)) {
                PostMessageW(existing, WM_APP_OPEN_SETTINGS, 0, 0);
            }
            return 0;
        }

        SetProcessShutdownParameters(0x3FF, SHUTDOWN_NORETRY);
        DisableProcessPowerThrottling();

        SpawnCursorGuardian();

        wakeEvent_ = CreateEventW(nullptr, FALSE, TRUE, nullptr);
        stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);

        if (!CreateHostWindow()) {
            CloseHandle(stopEvent_);
            CloseHandle(wakeEvent_);
            CloseHandle(mutex);
            return 1;
        }

        if (!tray_.Initialize(hostHwnd_, !configMgr_->Get().hideTrayIcon)) {
            DestroyWindow(hostHwnd_);
            CloseHandle(stopEvent_);
            CloseHandle(wakeEvent_);
            CloseHandle(mutex);
            return 1;
        }

        RegisterRawMouseInput();
        ApplyHotkeys(configMgr_->Get());

        running_.store(true, std::memory_order_release);
        renderThread_ = std::thread(&AppController::RenderThreadMain, this);

        if (openSettingsOnStart) {
            OpenSettingsWindow();
        }

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (settingsUI_.IsOpen() && IsDialogMessageW(settingsUI_.Handle(), &msg)) {
                continue;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        settingsUI_.Close();

        running_.store(false, std::memory_order_release);
        SetEvent(stopEvent_);
        SetEvent(wakeEvent_);
        if (renderThread_.joinable()) {
            renderThread_.join();
        }

        UnregisterHotKey(hostHwnd_, HOTKEY_TOGGLE_ID);
        UnregisterHotKey(hostHwnd_, HOTKEY_SETTINGS_ID);
        tray_.Shutdown();
        DestroyWindow(hostHwnd_);
        CloseHandle(stopEvent_);
        CloseHandle(wakeEvent_);
        CloseHandle(mutex);

        CursorGuard::EmergencyRestoreSystemCursors();
        return 0;
    }

private:
    void SpawnCursorGuardian() const {
        wchar_t exePath[MAX_PATH]{};
        if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0) return;
        DWORD selfPid = GetCurrentProcessId();
        std::wstring cmdLine = L"\"";
        cmdLine += exePath;
        cmdLine += L"\" --cursor-guardian ";
        cmdLine += std::to_wstring(selfPid);

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        std::vector<wchar_t> cmdBuf(cmdLine.begin(), cmdLine.end());
        cmdBuf.push_back(L'\0');

        if (CreateProcessW(
                exePath,
                cmdBuf.data(),
                nullptr, nullptr, FALSE,
                CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
                nullptr, nullptr, &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }

    bool CreateHostWindow() {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = StaticHostWndProc;
        wc.hInstance = hInstance_;
        wc.lpszClassName = L"FluidCursorHostWindowClass";
        RegisterClassExW(&wc);

        hostHwnd_ = CreateWindowExW(
            0,
            wc.lpszClassName,
            L"FluidCursorHost",
            WS_OVERLAPPEDWINDOW,
            0, 0, 0, 0,
            nullptr, nullptr, hInstance_, this);
        if (hostHwnd_) {
            // Allow normal-IL re-launches to open Settings across UIPI when running with UIAccess
            ChangeWindowMessageFilterEx(hostHwnd_, WM_APP_OPEN_SETTINGS, MSGFLT_ALLOW, nullptr);
            ChangeWindowMessageFilterEx(hostHwnd_, WM_CLOSE, MSGFLT_ALLOW, nullptr);
        }
        return hostHwnd_ != nullptr;
    }

    void ApplyHotkeys(const AppConfig& cfg) {
        if (!hostHwnd_) return;
        UnregisterHotKey(hostHwnd_, HOTKEY_TOGGLE_ID);
        UnregisterHotKey(hostHwnd_, HOTKEY_SETTINGS_ID);
        if (!cfg.enableHotkeys) return;

        UINT mods = 0, vk = 0;
        if (ConfigManager::ParseHotkeySpec(cfg.toggleHotkey, mods, vk)) {
            RegisterHotKey(hostHwnd_, HOTKEY_TOGGLE_ID, mods, vk);
        }
        if (ConfigManager::ParseHotkeySpec(cfg.settingsHotkey, mods, vk)) {
            RegisterHotKey(hostHwnd_, HOTKEY_SETTINGS_ID, mods, vk);
        }
    }

    void ApplyLiveWindowPolicies(const AppConfig& cfg) {
        ApplyHotkeys(cfg);
        ApplyTrayVisibility(cfg);
    }

    void CheckForUpdatesAsync() {
        if (updateCheckInFlight_.exchange(true)) return;
        std::thread([this]() {
            std::string latestTag;
            bool ok = FetchLatestGitHubReleaseTag(latestTag);
            HWND parent = settingsUI_.IsOpen() ? settingsUI_.Handle() : nullptr;
            if (!ok) {
                int ans = MessageBoxW(
                    parent,
                    L"无法连接到 GitHub Releases 检查更新（请检查网络或代理）。\n\n是否直接在浏览器打开发布页面查看？",
                    L"检查更新",
                    MB_YESNO | MB_ICONINFORMATION);
                if (ans == IDYES) {
                    ShellExecuteW(nullptr, L"open", L"https://github.com/lyfiiu/FluidCursor/releases/latest", nullptr, nullptr, SW_SHOWNORMAL);
                }
            } else if (IsVersionNewer(latestTag, kAppVersionA)) {
                int wlen = MultiByteToWideChar(CP_UTF8, 0, latestTag.c_str(), -1, nullptr, 0);
                std::wstring wTag(wlen > 1 ? static_cast<size_t>(wlen - 1) : 0, L'\0');
                if (wlen > 1) MultiByteToWideChar(CP_UTF8, 0, latestTag.c_str(), -1, wTag.data(), wlen);
                std::wstring msg = L"发现新版本 " + wTag + L"（当前版本 v" + kAppVersionW + L"）。\n\n是否前往 GitHub Releases 页面下载最新版？";
                int ans = MessageBoxW(parent, msg.c_str(), L"发现新版本", MB_YESNO | MB_ICONINFORMATION);
                if (ans == IDYES) {
                    ShellExecuteW(nullptr, L"open", L"https://github.com/lyfiiu/FluidCursor/releases/latest", nullptr, nullptr, SW_SHOWNORMAL);
                }
            } else {
                std::wstring msg = std::wstring(L"当前已是最新版本（v") + kAppVersionW + L"）。";
                MessageBoxW(parent, msg.c_str(), L"检查更新", MB_OK | MB_ICONINFORMATION);
            }
            updateCheckInFlight_.store(false);
        }).detach();
    }

    void NotifyDisplayChanged() {
        displayDirty_.store(true, std::memory_order_seq_cst);
        if (wakeEvent_) {
            SetEvent(wakeEvent_);
        }
    }

    void RegisterRawMouseInput() {
        RAWINPUTDEVICE rid{};
        rid.usUsagePage = 0x01;
        rid.usUsage = 0x02;
        rid.dwFlags = RIDEV_INPUTSINK;
        rid.hwndTarget = hostHwnd_;
        RegisterRawInputDevices(&rid, 1, sizeof(rid));
    }

    void HandleRawInput(HRAWINPUT hRaw) {
        UINT size = 0;
        if (GetRawInputData(hRaw, RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER)) != 0 || size == 0) {
            return;
        }
        alignas(RAWINPUT) BYTE stackBuf[64];
        BYTE* bufPtr = stackBuf;
        if (size > sizeof(stackBuf)) {
            if (size > rawBuf_.size()) rawBuf_.resize(size);
            bufPtr = rawBuf_.data();
        }
        if (GetRawInputData(hRaw, RID_INPUT, bufPtr, &size, sizeof(RAWINPUTHEADER)) != size) {
            return;
        }

        const auto* raw = reinterpret_cast<const RAWINPUT*>(bufPtr);
        if (raw->header.dwType != RIM_TYPEMOUSE) return;

        const RAWMOUSE& m = raw->data.mouse;
        POINT pt{};
        if (!GetCursorPos(&pt)) return;
        double now = NowSec();

        bool wake = false;
        {
            std::lock_guard<std::mutex> lk(inputMutex_);
            if (m.lLastX != 0 || m.lLastY != 0) {
                pendingSamples_.push_back({ static_cast<float>(pt.x), static_cast<float>(pt.y), now });
                if (pendingSamples_.size() > 256) {
                    pendingSamples_.erase(pendingSamples_.begin(), pendingSamples_.begin() + 128);
                }
                wake = true;
            }
            if (m.usButtonFlags & (RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_RIGHT_BUTTON_DOWN)) {
                pendingClicks_.push_back({ true, static_cast<float>(pt.x), static_cast<float>(pt.y), now });
                wake = true;
            }
            if (m.usButtonFlags & (RI_MOUSE_LEFT_BUTTON_UP | RI_MOUSE_RIGHT_BUTTON_UP)) {
                pendingClicks_.push_back({ false, static_cast<float>(pt.x), static_cast<float>(pt.y), now });
                wake = true;
            }
        }
        if (wake && renderSleeping_.load(std::memory_order_seq_cst)) {
            SetEvent(wakeEvent_);
        }
    }

    void ApplyTrayVisibility(const AppConfig& cfg) {
        bool en = userEnabled_.load(std::memory_order_acquire);
        tray_.SetVisible(!cfg.hideTrayIcon, en, cfg.preset);
        if (!cfg.hideTrayIcon) {
            tray_.UpdateTooltip(en, cfg.preset);
        }
    }

    void SyncSettingsWindow() {
        if (!settingsUI_.IsOpen()) return;
        AppConfig cfgCopy;
        {
            std::lock_guard<std::mutex> lk(configMutex_);
            cfgCopy = configMgr_->Get();
        }
        settingsUI_.SyncFromState(
            userEnabled_.load(std::memory_order_acquire),
            cfgCopy,
            TrayUI::IsAutoStartEnabled(),
            uiAccessActive_);
    }

    void PromptToggleUIAccess() {
        HWND parent = settingsUI_.IsOpen() ? settingsUI_.Handle() : hostHwnd_;
        if (uiAccessActive_) {
            int ans = MessageBoxW(
                parent,
                L"当前正在运行系统界面覆盖版 (UIAccess)。\n\n点击“是”将卸载 Program Files\\FluidCursor 并清除本机自签名证书。",
                L"卸载系统界面覆盖版",
                MB_YESNO | MB_ICONQUESTION);
            if (ans == IDYES) {
                if (UIAccessInstaller::LaunchElevatedUninstall(parent)) {
                    PostQuitMessage(0);
                }
            }
        } else {
            int ans = MessageBoxW(
                parent,
                L"Windows 系统内核要求窗口具备 UIAccess 权限才能覆盖开始菜单、控制栏与系统输入法选字框。\n\n"
                L"点击“是”后将请求管理员授权并自动完成（无需安装任何 SDK）：\n"
                L"1. 更新 C:\\Program Files\\FluidCursor 中的程序。保留已有配置，缺少配置时导入便携版设置\n"
                L"2. 写入 uiAccess 清单并创建仅本机信任的自签名证书\n"
                L"3. 自动重启为系统界面覆盖版（可随时在设置中一键彻底卸载）\n\n是否继续？",
                L"启用系统界面覆盖 (UIAccess)",
                MB_YESNO | MB_ICONINFORMATION);
            if (ans == IDYES) {
                if (UIAccessInstaller::LaunchElevatedInstall(parent)) {
                    PostQuitMessage(0);
                }
            }
        }
    }

    void OpenSettingsWindow() {
        AppConfig cfgCopy;
        {
            std::lock_guard<std::mutex> lk(configMutex_);
            cfgCopy = configMgr_->Get();
        }

        SettingsCallbacks cb{};
        cb.onConfigChanged = [this](const AppConfig& nextCfg, bool saveToDisk) {
            {
                std::lock_guard<std::mutex> lk(configMutex_);
                configMgr_->UpdateConfig(nextCfg, saveToDisk);
            }
            ApplyLiveWindowPolicies(nextCfg);
            configDirty_.store(true, std::memory_order_release);
            SetEvent(wakeEvent_);
        };
        cb.onEnabledChanged = [this](bool nextEnabled) {
            userEnabled_.store(nextEnabled, std::memory_order_release);
            AppConfig cur;
            {
                std::lock_guard<std::mutex> lk(configMutex_);
                cur = configMgr_->Get();
            }
            ApplyTrayVisibility(cur);
            configDirty_.store(true, std::memory_order_release);
            SetEvent(wakeEvent_);
        };
        cb.onResetDefaults = [this]() {
            AppConfig fresh;
            {
                std::lock_guard<std::mutex> lk(configMutex_);
                configMgr_->ResetToDefaults();
                fresh = configMgr_->Get();
            }
            ApplyLiveWindowPolicies(fresh);
            configDirty_.store(true, std::memory_order_release);
            SetEvent(wakeEvent_);
            SyncSettingsWindow();
        };
        cb.onOpenConfigFile = [this]() {
            HandleCommand(CMD_OPEN_CONFIG);
        };
        cb.onRestoreCursors = []() {
            CursorGuard::EmergencyRestoreSystemCursors();
        };
        cb.onAutoStartChanged = [](bool en) {
            TrayUI::SetAutoStartEnabled(en);
        };
        cb.onToggleUIAccess = [this]() {
            PromptToggleUIAccess();
        };
        cb.onCheckUpdates = [this]() {
            CheckForUpdatesAsync();
        };
        cb.onSettingsClosed = [this]() {
            // Re-assert non-throttled timer resolution after closing the last visible APPWINDOW
            DisableProcessPowerThrottling();
            SetEvent(wakeEvent_);
        };

        settingsUI_.ShowOrFocus(
            hInstance_,
            tray_.Icon(),
            userEnabled_.load(std::memory_order_acquire),
            cfgCopy,
            TrayUI::IsAutoStartEnabled(),
            uiAccessActive_,
            cb);

        // Prompt clean redraw of overlay after Settings window opens
        configDirty_.store(true, std::memory_order_release);
        SetEvent(wakeEvent_);
    }

    void HandleCommand(UINT cmd) {
        bool needTraySync = false;
        bool openConfigFile = false;
        std::wstring cfgPathCopy;
        AppConfig cfgForTray{};

        switch (cmd) {
        case CMD_OPEN_SETTINGS:
            OpenSettingsWindow();
            return;

        case CMD_INSTALL_UIACCESS:
            PromptToggleUIAccess();
            return;

        case CMD_TOGGLE_ENABLE: {
            bool nextEn = !userEnabled_.load(std::memory_order_acquire);
            userEnabled_.store(nextEn, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lk(configMutex_);
                cfgForTray = configMgr_->Get();
            }
            needTraySync = true;
            configDirty_.store(true, std::memory_order_release);
            SetEvent(wakeEvent_);
            break;
        }
        case CMD_PRESET_MIST:
        case CMD_PRESET_SKYDIVE:
        case CMD_PRESET_OBSIDIAN:
        case CMD_PRESET_PURE:
        case CMD_PRESET_INVERT:
        case CMD_PRESET_CUSTOM: {
            ThemePreset nextPreset = ThemePreset::Mist;
            if (cmd == CMD_PRESET_SKYDIVE) nextPreset = ThemePreset::Skydive;
            else if (cmd == CMD_PRESET_OBSIDIAN) nextPreset = ThemePreset::Obsidian;
            else if (cmd == CMD_PRESET_PURE) nextPreset = ThemePreset::Pure;
            else if (cmd == CMD_PRESET_INVERT) nextPreset = ThemePreset::Invert;
            else if (cmd == CMD_PRESET_CUSTOM) nextPreset = ThemePreset::Custom;
            {
                std::lock_guard<std::mutex> lk(configMutex_);
                configMgr_->SetPreset(nextPreset);
                cfgForTray = configMgr_->Get();
            }
            needTraySync = true;
            configDirty_.store(true, std::memory_order_release);
            SetEvent(wakeEvent_);
            break;
        }
        case CMD_STYLE_SKYDIVE:
        case CMD_STYLE_CLASSIC:
        case CMD_STYLE_OSU:
        case CMD_STYLE_DOT: {
            CursorStyle nextStyle = CursorStyle::Skydive;
            if (cmd == CMD_STYLE_CLASSIC) nextStyle = CursorStyle::Classic;
            else if (cmd == CMD_STYLE_OSU) nextStyle = CursorStyle::Osu;
            else if (cmd == CMD_STYLE_DOT) nextStyle = CursorStyle::Dot;
            {
                std::lock_guard<std::mutex> lk(configMutex_);
                configMgr_->SetCursorStyle(nextStyle);
            }
            configDirty_.store(true, std::memory_order_release);
            SetEvent(wakeEvent_);
            break;
        }
        case CMD_TRAIL_COMET:
        case CMD_TRAIL_NEON:
        case CMD_TRAIL_BEADS:
        case CMD_TRAIL_MINIMAL:
        case CMD_TRAIL_FLUID: {
            TrailStyle nextTrail = TrailStyle::Comet;
            if (cmd == CMD_TRAIL_NEON) nextTrail = TrailStyle::Neon;
            else if (cmd == CMD_TRAIL_BEADS) nextTrail = TrailStyle::Beads;
            else if (cmd == CMD_TRAIL_MINIMAL) nextTrail = TrailStyle::Minimal;
            else if (cmd == CMD_TRAIL_FLUID) nextTrail = TrailStyle::Fluid;
            {
                std::lock_guard<std::mutex> lk(configMutex_);
                configMgr_->SetTrailStyle(nextTrail);
            }
            configDirty_.store(true, std::memory_order_release);
            SetEvent(wakeEvent_);
            break;
        }
        case CMD_MORPH_GROW:
        case CMD_MORPH_SPIN: {
            MorphAnimStyle nextMorph = (cmd == CMD_MORPH_SPIN) ? MorphAnimStyle::Spin : MorphAnimStyle::Grow;
            {
                std::lock_guard<std::mutex> lk(configMutex_);
                configMgr_->SetMorphAnimation(nextMorph);
            }
            configDirty_.store(true, std::memory_order_release);
            SetEvent(wakeEvent_);
            break;
        }
        case CMD_AUTOHIDE_OFF:
        case CMD_AUTOHIDE_2S:
        case CMD_AUTOHIDE_5S:
        case CMD_AUTOHIDE_10S: {
            float delaySec = 0.0f;
            if (cmd == CMD_AUTOHIDE_2S) delaySec = 2.0f;
            else if (cmd == CMD_AUTOHIDE_5S) delaySec = 5.0f;
            else if (cmd == CMD_AUTOHIDE_10S) delaySec = 10.0f;
            {
                std::lock_guard<std::mutex> lk(configMutex_);
                configMgr_->SetAutoHideDelaySec(delaySec);
            }
            configDirty_.store(true, std::memory_order_release);
            SetEvent(wakeEvent_);
            break;
        }
        case CMD_TOGGLE_HARDWARE_CURSOR:
            {
                std::lock_guard<std::mutex> lk(configMutex_);
                configMgr_->Mutable().hardwareCursorMode = !configMgr_->Get().hardwareCursorMode;
                configMgr_->Save();
            }
            configDirty_.store(true, std::memory_order_release);
            SetEvent(wakeEvent_);
            break;
        case CMD_TOGGLE_AUTO_REMOTE_HW:
            {
                std::lock_guard<std::mutex> lk(configMutex_);
                configMgr_->Mutable().autoHardwareCursorInRemote = !configMgr_->Get().autoHardwareCursorInRemote;
                configMgr_->Save();
            }
            configDirty_.store(true, std::memory_order_release);
            SetEvent(wakeEvent_);
            break;
        case CMD_TOGGLE_PHYSICS_BLUR:
            {
                std::lock_guard<std::mutex> lk(configMutex_);
                configMgr_->Mutable().physicsMotionBlur = !configMgr_->Get().physicsMotionBlur;
                configMgr_->Save();
            }
            configDirty_.store(true, std::memory_order_release);
            SetEvent(wakeEvent_);
            break;
        case CMD_TOGGLE_SHAKE_LOCATE:
            {
                std::lock_guard<std::mutex> lk(configMutex_);
                configMgr_->Mutable().shakeToLocate = !configMgr_->Get().shakeToLocate;
                configMgr_->Save();
            }
            configDirty_.store(true, std::memory_order_release);
            SetEvent(wakeEvent_);
            break;
        case CMD_TOGGLE_EXCLUDE_CAPTURE:
            {
                std::lock_guard<std::mutex> lk(configMutex_);
                configMgr_->Mutable().excludeFromCapture = !configMgr_->Get().excludeFromCapture;
                configMgr_->Save();
                cfgForTray = configMgr_->Get();
            }
            ApplyLiveWindowPolicies(cfgForTray);
            configDirty_.store(true, std::memory_order_release);
            SetEvent(wakeEvent_);
            break;
        case CMD_TOGGLE_HOTKEYS:
            {
                std::lock_guard<std::mutex> lk(configMutex_);
                configMgr_->Mutable().enableHotkeys = !configMgr_->Get().enableHotkeys;
                configMgr_->Save();
                cfgForTray = configMgr_->Get();
            }
            ApplyLiveWindowPolicies(cfgForTray);
            configDirty_.store(true, std::memory_order_release);
            SetEvent(wakeEvent_);
            break;
        case CMD_TOGGLE_SPEED_COLORS:
            {
                std::lock_guard<std::mutex> lk(configMutex_);
                configMgr_->Mutable().speedColors = !configMgr_->Get().speedColors;
                configMgr_->Save();
            }
            configDirty_.store(true, std::memory_order_release);
            SetEvent(wakeEvent_);
            break;
        case CMD_TOGGLE_SLASH_EFFECT:
            {
                std::lock_guard<std::mutex> lk(configMutex_);
                configMgr_->Mutable().slashEffect = !configMgr_->Get().slashEffect;
                configMgr_->Save();
            }
            configDirty_.store(true, std::memory_order_release);
            SetEvent(wakeEvent_);
            break;
        case CMD_TOGGLE_SPARKS:
            {
                std::lock_guard<std::mutex> lk(configMutex_);
                configMgr_->Mutable().sparkParticles = !configMgr_->Get().sparkParticles;
                configMgr_->Save();
            }
            configDirty_.store(true, std::memory_order_release);
            SetEvent(wakeEvent_);
            break;
        case CMD_CHECK_UPDATES:
            CheckForUpdatesAsync();
            return;
        case CMD_TOGGLE_CLICK_PULSE:
            {
                std::lock_guard<std::mutex> lk(configMutex_);
                configMgr_->Mutable().clickPulse = !configMgr_->Get().clickPulse;
                configMgr_->Save();
            }
            configDirty_.store(true, std::memory_order_release);
            SetEvent(wakeEvent_);
            break;
        case CMD_TOGGLE_FULLSCREEN:
            {
                std::lock_guard<std::mutex> lk(configMutex_);
                configMgr_->Mutable().pauseInFullscreen = !configMgr_->Get().pauseInFullscreen;
                configMgr_->Save();
            }
            configDirty_.store(true, std::memory_order_release);
            SetEvent(wakeEvent_);
            break;
        case CMD_TOGGLE_HIDE_TRAY:
            {
                std::lock_guard<std::mutex> lk(configMutex_);
                configMgr_->Mutable().hideTrayIcon = !configMgr_->Get().hideTrayIcon;
                configMgr_->Save();
                cfgForTray = configMgr_->Get();
            }
            needTraySync = true;
            configDirty_.store(true, std::memory_order_release);
            SetEvent(wakeEvent_);
            break;
        case CMD_OPEN_CONFIG:
            {
                std::lock_guard<std::mutex> lk(configMutex_);
                configMgr_->Save();
                cfgPathCopy = configMgr_->Path();
            }
            openConfigFile = true;
            break;
        case CMD_TOGGLE_AUTOSTART:
            TrayUI::SetAutoStartEnabled(!TrayUI::IsAutoStartEnabled());
            break;
        case CMD_RESTORE_CURSOR:
            CursorGuard::EmergencyRestoreSystemCursors();
            break;
        case CMD_EXIT:
            PostQuitMessage(0);
            break;
        default:
            break;
        }

        if (needTraySync) {
            ApplyTrayVisibility(cfgForTray);
        }
        SyncSettingsWindow();
        if (openConfigFile && !cfgPathCopy.empty()) {
            ShellExecuteW(nullptr, L"open", cfgPathCopy.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    }

    static LRESULT CALLBACK StaticHostWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        AppController* self = nullptr;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = static_cast<AppController*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        } else {
            self = reinterpret_cast<AppController*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        if (self) return self->HostWndProc(hwnd, msg, wParam, lParam);
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    LRESULT HostWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        switch (msg) {
        case WM_INPUT:
            HandleRawInput(reinterpret_cast<HRAWINPUT>(lParam));
            return 0;

        case WM_HOTKEY:
            if (wParam == HOTKEY_TOGGLE_ID) {
                HandleCommand(CMD_TOGGLE_ENABLE);
            } else if (wParam == HOTKEY_SETTINGS_ID) {
                OpenSettingsWindow();
            }
            return 0;

        case WM_TRAY_ICON:
            if (lParam == WM_LBUTTONDBLCLK) {
                OpenSettingsWindow();
            } else if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) {
                AppConfig cfgCopy;
                {
                    std::lock_guard<std::mutex> lk(configMutex_);
                    cfgCopy = configMgr_->Get();
                }
                tray_.ShowContextMenu(
                    hwnd,
                    userEnabled_.load(std::memory_order_acquire),
                    cfgCopy,
                    uiAccessActive_,
                    [this](bool open) {
                        menuOpen_.store(open, std::memory_order_release);
                        SetEvent(wakeEvent_);
                    });
            }
            return 0;

        case WM_COMMAND:
            HandleCommand(LOWORD(wParam));
            return 0;

        case WM_APP_UPDATE_TRAY: {
            AppConfig cfgCopy;
            {
                std::lock_guard<std::mutex> lk(configMutex_);
                cfgCopy = configMgr_->Get();
            }
            ApplyLiveWindowPolicies(cfgCopy);
            SyncSettingsWindow();
            return 0;
        }

        case WM_APP_OPEN_SETTINGS:
            OpenSettingsWindow();
            return 0;

        case WM_SETTINGCHANGE:
            if (wParam == SPI_SETWORKAREA ||
                (lParam && _wcsicmp(reinterpret_cast<const wchar_t*>(lParam), L"TraySettings") == 0)) {
                NotifyDisplayChanged();
            }
            return 0;

        case WM_DISPLAYCHANGE:
        case WM_DPICHANGED:
            NotifyDisplayChanged();
            return 0;

        case WM_POWERBROADCAST:
            if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND) {
                DisableProcessPowerThrottling();
                NotifyDisplayChanged();
            }
            return TRUE;

        case WM_QUERYENDSESSION:
        case WM_ENDSESSION:
            CursorGuard::EmergencyRestoreSystemCursors();
            if (msg == WM_ENDSESSION && wParam) {
                PostQuitMessage(0);
            }
            return TRUE;

        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
    }

    static HANDLE CreateHighResFrameTimer() {
        HANDLE h = CreateWaitableTimerExW(
            nullptr, nullptr,
            CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
            TIMER_ALL_ACCESS);
        if (!h) {
            h = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        }
        return h;
    }

    static void DrainThreadMessages() {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    // Unified message-pumping wait: keeps the render-thread-owned WS_EX_LAYERED overlay HWND
    // 100% responsive during VBlank pacing, idle sleep, and UAC/Lock screen without breaking timing.
    DWORD WaitHandlesWithMessagePump(const HANDLE* handles, DWORD count, DWORD timeoutMs) const {
        if (timeoutMs == 0) {
            DrainThreadMessages();
            return WaitForMultipleObjects(count, handles, FALSE, 0);
        }
        const double deadlineSec = NowSec() + static_cast<double>(timeoutMs) * 0.001;
        for (;;) {
            DrainThreadMessages();
            const double remSec = deadlineSec - NowSec();
            if (remSec <= 0.0) {
                return WaitForMultipleObjects(count, handles, FALSE, 0);
            }
            DWORD remMs = static_cast<DWORD>(std::ceil(remSec * 1000.0));
            if (remMs == 0) remMs = 1;
            DWORD res = MsgWaitForMultipleObjectsEx(
                count, handles, remMs, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            if (res == WAIT_OBJECT_0 + count) {
                DrainThreadMessages();
                continue;
            }
            return res;
        }
    }

    void WaitBoundedSec(HANDLE timer, double seconds) const {
        const double clamped = std::clamp(seconds, 0.0005, 0.060);
        if (timer) {
            LARGE_INTEGER due{};
            due.QuadPart = -static_cast<LONGLONG>(clamped * 10000000.0);
            if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
                HANDLE waitHandles[2] = { stopEvent_, timer };
                WaitHandlesWithMessagePump(waitHandles, 2, static_cast<DWORD>(clamped * 1000.0) + 15);
                return;
            }
        }
        WaitHandlesWithMessagePump(&stopEvent_, 1, static_cast<DWORD>(std::max(1.0, clamped * 1000.0)));
    }

    double ComputeVBlankWaitSec(double fallbackIntervalSec) const {
        const double fallbackWait = std::max(0.001, fallbackIntervalSec - 0.0005);
        DWM_TIMING_INFO ti{};
        ti.cbSize = sizeof(ti);
        if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &ti)) && ti.qpcRefreshPeriod > 0) {
            const double periodSec = static_cast<double>(ti.qpcRefreshPeriod) / qpcFreq_;
            if (periodSec >= 0.002 && periodSec <= 0.050 &&
                std::abs(periodSec - fallbackIntervalSec) <= fallbackIntervalSec * 0.15) {
                LARGE_INTEGER nowQpc{};
                QueryPerformanceCounter(&nowQpc);
                const double safeLead = std::min(0.0022, periodSec * 0.34);

                LONGLONG nextVBlank = static_cast<LONGLONG>(ti.qpcVBlank);
                const LONGLONG periodTicks = static_cast<LONGLONG>(ti.qpcRefreshPeriod);
                const LONGLONG minTarget = nowQpc.QuadPart + static_cast<LONGLONG>(safeLead * qpcFreq_);
                if (nextVBlank <= minTarget) {
                    LONGLONG steps = (minTarget - nextVBlank) / periodTicks + 1;
                    nextVBlank += steps * periodTicks;
                }
                const double waitSec = (static_cast<double>(nextVBlank - nowQpc.QuadPart) / qpcFreq_) - safeLead;
                if (waitSec < 0.0003) {
                    return 0.0;
                }
                if (waitSec <= periodSec * 1.15) {
                    return waitSec;
                }
                return fallbackWait;
            }
        }
        return fallbackWait;
    }

    void RenderThreadMain() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        timeBeginPeriod(1);

        HANDLE frameTimer = CreateHighResFrameTimer();
        std::wstring cfgDir = GetExeDirectory();
        HANDLE cfgChangeHandle = FindFirstChangeNotificationW(
            cfgDir.c_str(), FALSE,
            FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_FILE_NAME);
        if (cfgChangeHandle == INVALID_HANDLE_VALUE) {
            cfgChangeHandle = nullptr;
        }

        AppConfig activeCfg{};
        {
            std::lock_guard<std::mutex> lk(configMutex_);
            activeCfg = configMgr_->Get();
        }

        D3DRenderer renderer;
        CursorGuard cursorGuard;
        MotionEngine motion;

        if (!renderer.InitializeOverlayWindow(hInstance_, activeCfg.excludeFromCapture)) {
            if (cfgChangeHandle) FindCloseChangeNotification(cfgChangeHandle);
            if (frameTimer) CloseHandle(frameTimer);
            timeEndPeriod(1);
            return;
        }
        cursorGuard.Initialize();

        POINT initPt{};
        if (!GetCursorPos(&initPt)) {
            initPt = { 0, 0 };
        }
        motion.Reset(
            static_cast<float>(initPt.x),
            static_cast<float>(initPt.y),
            NowSec(),
            renderer.GetDpiScaleAt(initPt));

        CursorControlMode prevMode = CursorControlMode::Suspended;
        CursorShape prevShape = CursorShape::Arrow;
        POINT lastSeenPt = initPt;
        bool needFinalStaticFrame = true;
        ULONGLONG lastHotReloadCheckMs = GetTickCount64();
        ULONGLONG cfgRetryAtMs = 0;
        bool pendingCfgSignal = false;
        ULONGLONG idleSinceMs = 0;
        bool idleTrimmed = false;

        bool hasBuiltHwKey = false;
        HardwareCursorVisualKey builtHwKey{};
        HardwareCursorVisualKey pendingHwKey{};
        bool hwRebuildPending = false;
        ULONGLONG hwRebuildReadyMs = 0;
        bool prevPreferHardware = false;

        std::vector<PendingSample> localSamples;
        std::vector<PendingClick> localClicks;
        localSamples.reserve(64);
        localClicks.reserve(16);

        MotionSnapshot frameSnap{};
        frameSnap.trail.reserve(MotionEngine::kMaxShaderTrailPoints);
        frameSnap.sparks.reserve(MotionEngine::kMaxSparks);

        auto sleepUntilWakeOrChange = [&](DWORD timeoutMs) {
            renderSleeping_.store(true, std::memory_order_seq_cst);
            bool hasPending = configDirty_.load(std::memory_order_seq_cst) ||
                              displayDirty_.load(std::memory_order_seq_cst);
            if (!hasPending) {
                std::lock_guard<std::mutex> lk(inputMutex_);
                hasPending = !pendingSamples_.empty() || !pendingClicks_.empty();
            }
            if (hasPending) {
                renderSleeping_.store(false, std::memory_order_seq_cst);
                return;
            }

            HANDLE waitHandles[3] = { stopEvent_, wakeEvent_, cfgChangeHandle };
            DWORD count = cfgChangeHandle ? 3u : 2u;
            DWORD res = WaitHandlesWithMessagePump(waitHandles, count, timeoutMs);
            renderSleeping_.store(false, std::memory_order_seq_cst);

            if (cfgChangeHandle && res == WAIT_OBJECT_0 + 2) {
                pendingCfgSignal = true;
            }
        };

        while (running_.load(std::memory_order_acquire)) {
            DrainThreadMessages();

            if (displayDirty_.exchange(false, std::memory_order_acq_rel)) {
                renderer.RefreshMonitorCache();
                needFinalStaticFrame = true;
            }

            ULONGLONG tickMs = GetTickCount64();
            bool cfgWasDirty = configDirty_.exchange(false, std::memory_order_acq_rel);
            bool cfgSignaled = pendingCfgSignal;
            pendingCfgSignal = false;
            if (!cfgSignaled && cfgChangeHandle && WaitForSingleObject(cfgChangeHandle, 0) == WAIT_OBJECT_0) {
                cfgSignaled = true;
            }
            if (cfgSignaled && cfgChangeHandle) {
                if (!FindNextChangeNotification(cfgChangeHandle)) {
                    FindCloseChangeNotification(cfgChangeHandle);
                    cfgChangeHandle = nullptr;
                }
            }
            const bool cfgRetryDue = (cfgRetryAtMs != 0 && tickMs >= cfgRetryAtMs);
            const bool fallbackPollDue = (!cfgChangeHandle && (tickMs - lastHotReloadCheckMs >= 2500));
            if (cfgWasDirty || cfgSignaled || cfgRetryDue || fallbackPollDue) {
                lastHotReloadCheckMs = tickMs;
                bool reloaded = false;
                {
                    std::lock_guard<std::mutex> lk(configMutex_);
                    reloaded = configMgr_->PollHotReload();
                    if (cfgWasDirty || reloaded) {
                        activeCfg = configMgr_->Get();
                        needFinalStaticFrame = true;
                    }
                }
                renderer.SetCaptureExclusion(activeCfg.excludeFromCapture);
                if (reloaded) {
                    cfgRetryAtMs = 0;
                    PostMessageW(hostHwnd_, WM_APP_UPDATE_TRAY, 0, 0);
                } else if (cfgSignaled) {
                    cfgRetryAtMs = tickMs + 200;
                } else if (cfgRetryDue) {
                    cfgRetryAtMs = 0;
                }
            }

            POINT curPt{};
            bool desktopAccessible = (GetCursorPos(&curPt) != FALSE);
            if (!desktopAccessible) {
                curPt = lastSeenPt;
            }

            const bool effectiveEnabled =
                userEnabled_.load(std::memory_order_acquire) &&
                !menuOpen_.load(std::memory_order_acquire);

            const bool inRemoteSession =
                !activeCfg.hardwareCursorMode &&
                activeCfg.autoHardwareCursorInRemote &&
                cursorGuard.IsRemoteSessionActive(tickMs);
            const bool preferHardware = activeCfg.hardwareCursorMode || inRemoteSession;

            if (effectiveEnabled && desktopAccessible && activeCfg.hideSystemArrow && preferHardware) {
                // Unified hardware cursor scale: applies to BOTH manual 0ms hardware cursor mode and auto remote
                // mode so enabling "全程 0 延迟硬件指针" never jumps to oversized host DPI (e.g. 1.75x on 4K/ToDesk/Parsec),
                // and the live "硬件指针缩放" slider always resizes immediately in every hardware-cursor session.
                const float effectiveScale = activeCfg.remoteCursorScale;
                const HardwareCursorVisualKey desiredKey = MakeHardwareCursorKey(activeCfg, effectiveScale);
                const bool needInitial = !hasBuiltHwKey || !cursorGuard.HasCustomHardwareCursors();
                const bool immediateTrigger = needInitial || !prevPreferHardware;

                if (needInitial || desiredKey != builtHwKey) {
                    if (immediateTrigger) {
                        if (!hwRebuildPending || desiredKey != pendingHwKey) {
                            pendingHwKey = desiredKey;
                            hwRebuildPending = true;
                            hwRebuildReadyMs = tickMs;
                        }
                    } else if (!hwRebuildPending || desiredKey != pendingHwKey) {
                        pendingHwKey = desiredKey;
                        hwRebuildPending = true;
                        hwRebuildReadyMs = tickMs + 150;
                    }
                } else {
                    hwRebuildPending = false;
                }

                if (hwRebuildPending && tickMs >= hwRebuildReadyMs) {
                    std::array<HCURSOR, CursorGuard::kSlotCount> newCursors{};
                    std::array<POINT, CursorGuard::kSlotCount> newHotspots{};
                    if (renderer.BuildCustomHardwareCursors(activeCfg, effectiveScale, newCursors, newHotspots)) {
                        cursorGuard.SetCustomHardwareCursors(newCursors, newHotspots);
                        builtHwKey = desiredKey;
                        hasBuiltHwKey = true;
                        hwRebuildPending = false;
                    } else {
                        hwRebuildReadyMs = tickMs + 300;
                    }
                }
            } else {
                hwRebuildPending = false;
            }
            prevPreferHardware = preferHardware;

            CursorGuardState guard = cursorGuard.Update(
                effectiveEnabled,
                activeCfg.hideSystemArrow,
                activeCfg.pauseInFullscreen,
                desktopAccessible,
                curPt,
                renderer.GetOverlayWindows(),
                activeCfg.disabledProcesses,
                preferHardware);

            const bool visible = (guard.mode != CursorControlMode::Suspended);
            const bool showCursorShape = (guard.mode == CursorControlMode::CustomCursorAndTrail);

            if (guard.requestTopmostRefresh) {
                renderer.RefreshOverlayTopmost();
            }

            if (!visible) {
                localSamples.clear();
                localClicks.clear();
                {
                    std::lock_guard<std::mutex> lk(inputMutex_);
                    localSamples.swap(pendingSamples_);
                    localClicks.swap(pendingClicks_);
                }
                if (guard.mode != prevMode || guard.shape != prevShape) {
                    prevMode = guard.mode;
                    prevShape = guard.shape;
                    needFinalStaticFrame = true;
                    motion.Reset(
                        static_cast<float>(curPt.x),
                        static_cast<float>(curPt.y),
                        NowSec(),
                        renderer.GetDpiScaleAt(curPt),
                        guard.shape);
                    lastSeenPt = curPt;
                }
                if (desktopAccessible) {
                    lastSeenPt = curPt;
                }
                if (needFinalStaticFrame) {
                    MotionSnapshot emptySnap{};
                    if (renderer.RenderFrame(emptySnap, activeCfg, false, false, true)) {
                        needFinalStaticFrame = false;
                    }
                    idleSinceMs = 0;
                    idleTrimmed = false;
                } else {
                    if (idleSinceMs == 0) idleSinceMs = tickMs;
                    else if (!idleTrimmed && (tickMs - idleSinceMs >= 5000)) {
                        renderer.TrimIdleMemory();
                        idleTrimmed = true;
                    }
                }

                if (!desktopAccessible) {
                    WaitHandlesWithMessagePump(&stopEvent_, 1, 120);
                } else if (!localSamples.empty() || !localClicks.empty()) {
                    WaitBoundedSec(frameTimer, 0.014);
                } else {
                    DWORD timeoutMs = 200u;
                    if (hwRebuildPending) {
                        DWORD rem = (hwRebuildReadyMs > tickMs) ? static_cast<DWORD>(hwRebuildReadyMs - tickMs) : 1u;
                        timeoutMs = std::min(timeoutMs, std::max<DWORD>(1u, rem));
                    }
                    if (cfgRetryAtMs != 0) {
                        DWORD rem = (cfgRetryAtMs > tickMs) ? static_cast<DWORD>(cfgRetryAtMs - tickMs) : 1u;
                        timeoutMs = std::min(timeoutMs, std::max<DWORD>(1u, rem));
                    }
                    sleepUntilWakeOrChange(timeoutMs);
                }
                continue;
            }

            localSamples.clear();
            localClicks.clear();
            {
                std::lock_guard<std::mutex> lk(inputMutex_);
                localSamples.swap(pendingSamples_);
                localClicks.swap(pendingClicks_);
            }

            double nowSec = NowSec();
            POINT latePt{};
            if (GetCursorPos(&latePt) != FALSE) {
                curPt = latePt;
            }

            const bool prevVisible = (prevMode != CursorControlMode::Suspended);
            if (guard.mode != prevMode || guard.shape != prevShape) {
                prevMode = guard.mode;
                prevShape = guard.shape;
                needFinalStaticFrame = true;
                if (!prevVisible) {
                    motion.Reset(
                        static_cast<float>(curPt.x),
                        static_cast<float>(curPt.y),
                        nowSec,
                        renderer.GetDpiScaleAt(curPt),
                        guard.shape);
                    lastSeenPt = curPt;
                }
            }

            for (const auto& s : localSamples) {
                motion.PushSample(s.x, s.y, s.t);
            }
            if (curPt.x != lastSeenPt.x || curPt.y != lastSeenPt.y) {
                motion.PushSample(static_cast<float>(curPt.x), static_cast<float>(curPt.y), nowSec);
                lastSeenPt = curPt;
                needFinalStaticFrame = true;
            }
            for (const auto& c : localClicks) {
                motion.OnMouseButton(c.down, c.x, c.y, c.t);
                needFinalStaticFrame = true;
            }

            float dpiScale = renderer.GetDpiScaleAt(curPt);
            motion.StepInto(nowSec, dpiScale, activeCfg, showCursorShape, guard.shape, frameSnap);

            if (!frameSnap.isIdle || needFinalStaticFrame) {
                idleSinceMs = 0;
                idleTrimmed = false;
                const bool mustSubmit = frameSnap.isIdle || needFinalStaticFrame || (frameSnap.masterOpacity <= 0.002f);
                bool submitted = renderer.RenderFrame(frameSnap, activeCfg, showCursorShape, true, mustSubmit);
                if (submitted) {
                    needFinalStaticFrame = false;
                }

                if (!frameSnap.isIdle) {
                    if (!submitted) {
                        WaitBoundedSec(frameTimer, 0.002);
                    } else {
                        const double intervalSec = 1.0 / static_cast<double>(std::max(renderer.GetRefreshHzAt(curPt), 30.0f));
                        const double waitSec = ComputeVBlankWaitSec(intervalSec);
                        if (waitSec > 0.0003) {
                            WaitBoundedSec(frameTimer, waitSec);
                        } else {
                            DrainThreadMessages();
                        }
                    }
                }
            } else {
                if (idleSinceMs == 0) {
                    idleSinceMs = tickMs;
                } else if (!idleTrimmed && (tickMs - idleSinceMs >= 5000)) {
                    renderer.TrimIdleMemory();
                    idleTrimmed = true;
                }

                DWORD timeoutMs = (cursorGuard.CurrentSlotMode() == HardwareSlotMode::CustomHardware) ? 1000u : 150u;
                if (hwRebuildPending) {
                    DWORD rem = (hwRebuildReadyMs > tickMs) ? static_cast<DWORD>(hwRebuildReadyMs - tickMs) : 1u;
                    timeoutMs = std::min(timeoutMs, std::max<DWORD>(1u, rem));
                }
                if (frameSnap.nextAutoHideWakeSec > 0.0) {
                    DWORD ahMs = static_cast<DWORD>(std::ceil(frameSnap.nextAutoHideWakeSec * 1000.0));
                    timeoutMs = std::min(timeoutMs, std::max<DWORD>(1u, ahMs));
                }
                if (cfgRetryAtMs != 0) {
                    DWORD rem = (cfgRetryAtMs > tickMs) ? static_cast<DWORD>(cfgRetryAtMs - tickMs) : 1u;
                    timeoutMs = std::min(timeoutMs, std::max<DWORD>(1u, rem));
                }
                sleepUntilWakeOrChange(timeoutMs);
            }
        }

        renderSleeping_.store(false, std::memory_order_seq_cst);
        cursorGuard.Shutdown();
        renderer.Shutdown();
        if (cfgChangeHandle) FindCloseChangeNotification(cfgChangeHandle);
        if (frameTimer) CloseHandle(frameTimer);
        timeEndPeriod(1);
    }

    HINSTANCE hInstance_ = nullptr;
    HWND hostHwnd_ = nullptr;
    HANDLE wakeEvent_ = nullptr;
    HANDLE stopEvent_ = nullptr;
    double qpcFreq_ = 1.0;
    bool uiAccessActive_ = false;

    std::unique_ptr<ConfigManager> configMgr_;
    TrayUI tray_;
    SettingsUI settingsUI_;

    std::mutex configMutex_;
    std::mutex inputMutex_;

    std::vector<PendingSample> pendingSamples_;
    std::vector<PendingClick> pendingClicks_;
    std::vector<BYTE> rawBuf_;

    std::atomic<bool> running_{ false };
    std::atomic<bool> userEnabled_{ true };
    std::atomic<bool> menuOpen_{ false };
    std::atomic<bool> configDirty_{ false };
    std::atomic<bool> displayDirty_{ false };
    std::atomic<bool> updateCheckInFlight_{ false };
    std::atomic<bool> renderSleeping_{ false };

    std::thread renderThread_;
};

LONG WINAPI CrashHandler(EXCEPTION_POINTERS* ep) {
    fc::CursorGuard::EmergencyRestoreSystemCursors();
    if (ep && ep->ExceptionRecord) {
        wchar_t exePath[MAX_PATH]{};
        if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) > 0) {
            std::wstring logPath(exePath);
            size_t slash = logPath.find_last_of(L"\\/");
            logPath = (slash == std::wstring::npos ? L"." : logPath.substr(0, slash)) + L"\\FluidCursor_crash.log";
            std::ofstream ofs(logPath, std::ios::app);
            if (ofs.is_open()) {
                SYSTEMTIME st{};
                GetLocalTime(&st);
                char buf[256]{};
                std::snprintf(
                    buf, sizeof(buf),
                    "[%04u-%02u-%02u %02u:%02u:%02u] FluidCursor v%s crash: code=0x%08lX addr=%p\n",
                    st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
                    fc::kAppVersionA,
                    ep->ExceptionRecord->ExceptionCode,
                    ep->ExceptionRecord->ExceptionAddress);
                ofs << buf;
            }
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

DWORD TryParseGuardianParentPid(const wchar_t* p) {
    if (!p) return 0;
    while (*p == L' ' || *p == L'\t') ++p;
    // Skip argv[0] (quoted or unquoted) so exe paths containing spaces or tokens never confuse parsing
    if (*p == L'"') {
        ++p;
        while (*p && *p != L'"') ++p;
        if (*p == L'"') ++p;
    } else {
        while (*p && *p != L' ' && *p != L'\t') ++p;
    }
    constexpr wchar_t kFlag[] = L"--cursor-guardian";
    constexpr size_t kFlagLen = 17;
    while (*p) {
        while (*p == L' ' || *p == L'\t') ++p;
        if (!*p) break;
        const wchar_t* tokStart = p;
        if (*p == L'"') {
            ++p;
            while (*p && *p != L'"') ++p;
            if (*p == L'"') ++p;
        } else {
            while (*p && *p != L' ' && *p != L'\t') ++p;
        }
        const size_t tokLen = static_cast<size_t>(p - tokStart);
        if (tokLen == kFlagLen && wcsncmp(tokStart, kFlag, kFlagLen) == 0) {
            while (*p == L' ' || *p == L'\t') ++p;
            if (*p >= L'0' && *p <= L'9') {
                return static_cast<DWORD>(wcstoul(p, nullptr, 10));
            }
            return 0;
        }
    }
    return 0;
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int) {
    // Restrict delay-loaded system DLL resolution strictly to System32 (prevents portable-dir DLL hijacking)
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);

    // Ultra-lightweight guardian entry: runs BEFORE CommandLineToArgvW (shell32.dll) and CoInitializeEx
    // (ole32.dll) so the watchdog loads zero Shell/COM/D3D/GDI+ DLLs (~2 MB RAM instead of 56 MB Priv!).
    if (DWORD guardianParentPid = TryParseGuardianParentPid(GetCommandLineW()); guardianParentPid != 0) {
        HANDLE hParent = OpenProcess(SYNCHRONIZE, FALSE, guardianParentPid);
        if (hParent) {
            WaitForSingleObject(hParent, INFINITE);
            CloseHandle(hParent);
        }
        SystemParametersInfoW(SPI_SETCURSORS, 0, nullptr, 0);
        return 0;
    }

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SetUnhandledExceptionFilter(CrashHandler);
    std::atexit(fc::CursorGuard::EmergencyRestoreSystemCursors);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    std::wstring previewPath;
    std::wstring shapesPath;
    std::wstring recoveryPath;
    std::wstring uiAccessSrcExe;
    DWORD installerCallerPid = 0;
    bool openSettingsOnStart = false;
    bool runInstallUIAccess = false;
    bool runUninstallUIAccess = false;

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv) {
        for (int i = 1; i < argc; ++i) {
            if (wcscmp(argv[i], L"--settings") == 0) {
                openSettingsOnStart = true;
            } else if (wcscmp(argv[i], L"--install-uiaccess") == 0) {
                runInstallUIAccess = true;
                if (i + 1 < argc && argv[i + 1][0] != L'-') uiAccessSrcExe = argv[++i];
                if (i + 1 < argc && argv[i + 1][0] != L'-') installerCallerPid = static_cast<DWORD>(wcstoul(argv[++i], nullptr, 10));
            } else if (wcscmp(argv[i], L"--uninstall-uiaccess") == 0) {
                runUninstallUIAccess = true;
                if (i + 1 < argc && argv[i + 1][0] != L'-') installerCallerPid = static_cast<DWORD>(wcstoul(argv[++i], nullptr, 10));
            } else if (i + 1 < argc && wcscmp(argv[i], L"--render-preview") == 0) {
                previewPath = argv[++i];
            } else if (i + 1 < argc && wcscmp(argv[i], L"--render-shapes") == 0) {
                shapesPath = argv[++i];
            } else if (i + 1 < argc && wcscmp(argv[i], L"--render-recovery") == 0) {
                recoveryPath = argv[++i];
            }
        }
        LocalFree(argv);
    }

    if (runInstallUIAccess) {
        int rc = fc::UIAccessInstaller::RunElevatedInstall(uiAccessSrcExe, installerCallerPid);
        CoUninitialize();
        return rc;
    }

    if (runUninstallUIAccess) {
        int rc = fc::UIAccessInstaller::RunElevatedUninstall(installerCallerPid);
        CoUninitialize();
        return rc;
    }

    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);

    AppController app;
    int exitCode = app.Run(hInstance, previewPath, shapesPath, recoveryPath, openSettingsOnStart);

    CoUninitialize();
    return exitCode;
}
