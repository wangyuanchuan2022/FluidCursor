// cl /std:c++20 /EHsc /utf-8 /DNOMINMAX /DUNICODE /D_UNICODE /Isrc tests\recovery_grow.cpp src\motion_engine.cpp src\config.cpp
#include "config.h"
#include "motion_engine.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <string>

namespace {

constexpr float kPi = 3.14159265358979323846f;

float AngleDiff(float a, float b) {
    float d = std::fmod(a - b + kPi, 2.0f * kPi);
    if (d < 0.0f) d += 2.0f * kPi;
    return d - kPi;
}

bool TestDefaultAndConfigPersistence() {
    fc::AppConfig def{};
    if (def.morphAnimation != fc::MorphAnimStyle::Grow) {
        std::printf("FAIL: default morphAnimation is not Grow\n");
        return false;
    }

    // Legacy config without morphAnimation field must default to Grow
    wchar_t tempDir[MAX_PATH]{};
    GetTempPathW(MAX_PATH, tempDir);
    std::wstring legacyPath = std::wstring(tempDir) + L"fc_test_legacy_cfg.json";
    {
        std::ofstream ofs(legacyPath, std::ios::trunc);
        ofs << "{\n  \"preset\": \"obsidian\",\n  \"cursorStyle\": \"classic\"\n}\n";
    }
    fc::ConfigManager mgr(legacyPath);
    if (!mgr.Load() || mgr.Get().morphAnimation != fc::MorphAnimStyle::Grow ||
        mgr.Get().preset != fc::ThemePreset::Obsidian) {
        std::printf("FAIL: legacy config load did not preserve settings or default to Grow\n");
        DeleteFileW(legacyPath.c_str());
        return false;
    }

    // Roundtrip Spin -> disk -> reload -> Grow
    mgr.SetMorphAnimation(fc::MorphAnimStyle::Spin);
    fc::ConfigManager mgr2(legacyPath);
    if (!mgr2.Load() || mgr2.Get().morphAnimation != fc::MorphAnimStyle::Spin) {
        std::printf("FAIL: Spin roundtrip failed\n");
        DeleteFileW(legacyPath.c_str());
        return false;
    }
    mgr2.SetMorphAnimation(fc::MorphAnimStyle::Grow);
    fc::ConfigManager mgr3(legacyPath);
    if (!mgr3.Load() || mgr3.Get().morphAnimation != fc::MorphAnimStyle::Grow) {
        std::printf("FAIL: Grow roundtrip failed\n");
        DeleteFileW(legacyPath.c_str());
        return false;
    }
    DeleteFileW(legacyPath.c_str());
    std::printf("PASS config defaults & persistence\n");
    return true;
}

bool TestGrowZeroRotationBothDirections() {
    fc::AppConfig cfg{};
    cfg.morphAnimation = fc::MorphAnimStyle::Grow;
    cfg.morphInMs = 75.0f;
    cfg.morphOutMs = 135.0f;

    fc::MotionEngine engine;
    const float dpi = 1.5f;
    double t = 1.0;
    const double dt = 1.0 / 144.0;
    float cx = 500.0f, cy = 500.0f;
    engine.Reset(cx, cy, t, dpi);

    // Curved high-speed arc swipe (melt-in 0 -> 1)
    float peakMorph = 0.0f;
    for (int i = 0; i < 45; ++i) {
        t += dt;
        float theta = static_cast<float>(i) * 0.085f;
        float x = cx + std::cos(theta) * 260.0f * dpi;
        float y = cy + std::sin(theta) * 260.0f * dpi;
        engine.PushSample(x, y, t);
        auto snap = engine.Step(t, dpi, cfg, true);
        peakMorph = std::max(peakMorph, snap.morph);
        if (std::abs(AngleDiff(snap.arrowAngle, fc::MotionEngine::kRestAngleRad)) > 1e-4f) {
            std::printf("FAIL Grow melt-in rotated: angle=%.4f\n", snap.arrowAngle);
            return false;
        }
        if (std::abs(snap.curveSpin) > 1e-5f) {
            std::printf("FAIL Grow melt-in non-zero curveSpin=%.4f\n", snap.curveSpin);
            return false;
        }
    }
    if (peakMorph < 0.75f) {
        std::printf("FAIL Grow swipe did not morph high enough: peakMorph=%.3f\n", peakMorph);
        return false;
    }

    // Abrupt stop (bloom-out 1 -> 0): must remain locked to kRestAngleRad throughout recovery
    fc::MotionSnapshot last{};
    for (int i = 0; i < 160; ++i) {
        t += dt;
        last = engine.Step(t, dpi, cfg, true);
        if (std::abs(AngleDiff(last.arrowAngle, fc::MotionEngine::kRestAngleRad)) > 1e-4f) {
            std::printf("FAIL Grow recovery rotated at step %d: angle=%.4f\n", i, last.arrowAngle);
            return false;
        }
        if (std::abs(last.curveSpin) > 1e-5f) {
            std::printf("FAIL Grow recovery curveSpin=%.4f\n", last.curveSpin);
            return false;
        }
    }
    if (!last.isIdle || last.morph > 0.002f) {
        std::printf("FAIL Grow did not settle idle: morph=%.4f isIdle=%d\n", last.morph, last.isIdle ? 1 : 0);
        return false;
    }

    std::printf("PASS Grow bidirectional zero-rotation (peakMorph=%.2f -> idle)\n", peakMorph);
    return true;
}

bool TestSpinClassicAndLiveSwitchToGrow() {
    fc::AppConfig cfg{};
    cfg.morphAnimation = fc::MorphAnimStyle::Spin;

    fc::MotionEngine engine;
    const float dpi = 1.0f;
    double t = 1.0;
    const double dt = 1.0 / 120.0;
    engine.Reset(200.0f, 300.0f, t, dpi);

    // High-speed rightward-arc swipe in Spin mode must rotate away from kRestAngleRad
    float maxAngleDev = 0.0f;
    for (int i = 0; i < 36; ++i) {
        t += dt;
        float theta = static_cast<float>(i) * 0.06f;
        float x = 200.0f + static_cast<float>(i) * 20.0f;
        float y = 300.0f + std::sin(theta) * 90.0f;
        engine.PushSample(x, y, t);
        auto snap = engine.Step(t, dpi, cfg, true);
        maxAngleDev = std::max(maxAngleDev, std::abs(AngleDiff(snap.arrowAngle, fc::MotionEngine::kRestAngleRad)));
    }
    if (maxAngleDev < 0.5f) {
        std::printf("FAIL Spin mode did not rotate: maxAngleDev=%.3f\n", maxAngleDev);
        return false;
    }

    // Live-switch to Grow mid-motion: must smoothly return to kRestAngleRad without instant jump or stall
    cfg.morphAnimation = fc::MorphAnimStyle::Grow;
    auto firstAfterSwitch = engine.Step(t + dt, dpi, cfg, true);
    t += dt;
    float devFirst = std::abs(AngleDiff(firstAfterSwitch.arrowAngle, fc::MotionEngine::kRestAngleRad));
    if (devFirst < 0.05f) {
        std::printf("FAIL live switch Spin->Grow snapped abruptly instead of smoothing\n");
        return false;
    }

    fc::MotionSnapshot finalSnap{};
    for (int i = 0; i < 160; ++i) {
        t += dt;
        finalSnap = engine.Step(t, dpi, cfg, true);
    }
    if (std::abs(AngleDiff(finalSnap.arrowAngle, fc::MotionEngine::kRestAngleRad)) > 0.003f || !finalSnap.isIdle) {
        std::printf("FAIL live switch Spin->Grow did not settle cleanly: dev=%.4f idle=%d\n",
                    std::abs(AngleDiff(finalSnap.arrowAngle, fc::MotionEngine::kRestAngleRad)),
                    finalSnap.isIdle ? 1 : 0);
        return false;
    }

    std::printf("PASS Spin classic intact (maxDev=%.2f rad) & live switch Spin->Grow smooth\n", maxAngleDev);
    return true;
}

bool TestAll18CursorShapesEnumAndDefaults() {
    static_assert(static_cast<int>(fc::CursorShape::No) == 11);
    static_assert(static_cast<int>(fc::CursorShape::Help) == 12);
    static_assert(static_cast<int>(fc::CursorShape::UpArrow) == 13);
    static_assert(static_cast<int>(fc::CursorShape::Pin) == 14);
    static_assert(static_cast<int>(fc::CursorShape::Person) == 15);
    static_assert(static_cast<int>(fc::CursorShape::Grab) == 16);
    static_assert(static_cast<int>(fc::CursorShape::Grabbing) == 17);
    static_assert(static_cast<int>(fc::CursorShape::PanAll) == 18);
    static_assert(static_cast<int>(fc::CursorShape::PanNW) == 28);
    static_assert(static_cast<int>(fc::CursorShape::ZoomIn) == 29);
    static_assert(static_cast<int>(fc::CursorShape::Alias) == 36);
    static_assert(static_cast<int>(fc::CursorShape::Count) == 37);

    fc::AppConfig cfg{};
    fc::MotionEngine engine;
    double t = 0.0;
    engine.Reset(100.0f, 100.0f, t, 1.0f, fc::CursorShape::Arrow);
    for (int s = 0; s < static_cast<int>(fc::CursorShape::Count); ++s) {
        t += 0.25;
        auto snap = engine.Step(t, 1.0f, cfg, true, static_cast<fc::CursorShape>(s));
        if (snap.currShape != s) {
            std::printf("FAIL shape enum step for %d\n", s);
            return false;
        }
    }
    std::printf("PASS all 37 CursorShape enum states\n");
    return true;
}

} // namespace

int main() {
    bool ok = true;
    ok &= TestDefaultAndConfigPersistence();
    ok &= TestGrowZeroRotationBothDirections();
    ok &= TestSpinClassicAndLiveSwitchToGrow();
    ok &= TestAll18CursorShapesEnumAndDefaults();
    return ok ? 0 : 1;
}
