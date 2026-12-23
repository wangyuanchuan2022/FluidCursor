#include "sdf_rasterizer.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace fc {

namespace {

constexpr float kPi = 3.14159265359f;

constexpr int kShapeArrow       = 0;
constexpr int kShapeHand        = 1;
constexpr int kShapeIBeam       = 2;
constexpr int kShapeResizeH     = 3;
constexpr int kShapeResizeV     = 4;
constexpr int kShapeResizeNWSE  = 5;
constexpr int kShapeResizeNESW  = 6;
constexpr int kShapeCross       = 7;
constexpr int kShapeMoveAll     = 8;
constexpr int kShapeAppStarting = 9;
constexpr int kShapeWait        = 10;
constexpr int kShapeNo          = 11;
constexpr int kShapeHelp        = 12;
constexpr int kShapeUpArrow     = 13;
constexpr int kShapePin         = 14;
constexpr int kShapePerson      = 15;
constexpr int kShapeGrab        = 16;
constexpr int kShapeGrabbing    = 17;
constexpr int kShapePanAll      = 18;
constexpr int kShapePanV        = 19;
constexpr int kShapePanH        = 20;
constexpr int kShapePanN        = 21;
constexpr int kShapePanNW       = 28;
constexpr int kShapeZoomIn      = 29;
constexpr int kShapeZoomOut     = 30;
constexpr int kShapeCell        = 31;
constexpr int kShapeColResize   = 32;
constexpr int kShapeRowResize   = 33;
constexpr int kShapeVertText    = 34;
constexpr int kShapeCopy        = 35;
constexpr int kShapeAlias       = 36;

constexpr uint8_t kTileCursor    = 1u << 0;
constexpr uint8_t kTileClick     = 1u << 1;
constexpr uint8_t kTileSlashHead = 1u << 2;
constexpr uint8_t kTileTrail     = 1u << 3;

struct Vec2 {
    float x, y;
};

struct Vec3 {
    float x, y, z;
};

inline Vec2 operator+(Vec2 a, Vec2 b) noexcept { return { a.x + b.x, a.y + b.y }; }
inline Vec2 operator-(Vec2 a, Vec2 b) noexcept { return { a.x - b.x, a.y - b.y }; }
inline Vec2 operator*(Vec2 a, float s) noexcept { return { a.x * s, a.y * s }; }
inline Vec2 operator/(Vec2 a, float s) noexcept { return { a.x / s, a.y / s }; }

inline Vec3 operator+(Vec3 a, Vec3 b) noexcept { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
inline Vec3 operator*(Vec3 a, float s) noexcept { return { a.x * s, a.y * s, a.z * s }; }

inline float Saturate(float x) noexcept {
    return x < 0.0f ? 0.0f : (x > 1.0f ? 1.0f : x);
}

inline float Lerp(float a, float b, float t) noexcept {
    return a + (b - a) * t;
}

inline Vec2 Lerp(Vec2 a, Vec2 b, float t) noexcept {
    return { a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t };
}

inline Vec3 Lerp(Vec3 a, Vec3 b, float t) noexcept {
    return { a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t };
}

inline Vec3 Saturate(Vec3 v) noexcept {
    return { Saturate(v.x), Saturate(v.y), Saturate(v.z) };
}

inline float SmoothStep(float e0, float e1, float x) noexcept {
    float t = Saturate((x - e0) / (e1 - e0));
    return t * t * (3.0f - 2.0f * t);
}

inline float Dot(Vec2 a, Vec2 b) noexcept {
    return a.x * b.x + a.y * b.y;
}

inline float Length(Vec2 v) noexcept {
    return std::sqrt(v.x * v.x + v.y * v.y);
}

inline float SMin(float a, float b, float k) noexcept {
    if (k <= 1e-4f) return a < b ? a : b;
    float h = std::max(k - std::abs(a - b), 0.0f) / k;
    return (a < b ? a : b) - h * h * k * 0.25f;
}

inline float SMax(float a, float b, float k) noexcept {
    return -SMin(-a, -b, k);
}

inline float SdSegment(Vec2 p, Vec2 a, Vec2 b) noexcept {
    Vec2 pa = p - a;
    Vec2 ba = b - a;
    float h = Saturate(Dot(pa, ba) / std::max(Dot(ba, ba), 1e-6f));
    return Length(pa - ba * h);
}

inline float SdRoundedBox(Vec2 p, Vec2 b, float r) noexcept {
    float qx = std::abs(p.x) - b.x + r;
    float qy = std::abs(p.y) - b.y + r;
    float mx = qx > 0.0f ? qx : 0.0f;
    float my = qy > 0.0f ? qy : 0.0f;
    return std::min(std::max(qx, qy), 0.0f) + std::sqrt(mx * mx + my * my) - r;
}

inline float SdArcRing(Vec2 p, float spinAngle, float halfAperture, float radius, float thick) noexcept {
    float ca = std::cos(-spinAngle);
    float sa = std::sin(-spinAngle);
    Vec2 q{ p.x * ca - p.y * sa, std::abs(p.x * sa + p.y * ca) };
    Vec2 sc{ std::cos(halfAperture), std::sin(halfAperture) };
    float d = (sc.y * q.x > sc.x * q.y)
        ? Length(q - sc * radius)
        : std::abs(Length(q) - radius);
    return d - thick;
}

inline float SdTriangle(Vec2 p, Vec2 p0, Vec2 p1, Vec2 p2) noexcept {
    Vec2 e0 = p1 - p0;
    Vec2 e1 = p2 - p1;
    Vec2 e2 = p0 - p2;

    Vec2 v0 = p - p0;
    Vec2 v1 = p - p1;
    Vec2 v2 = p - p2;

    Vec2 pq0 = v0 - e0 * Saturate(Dot(v0, e0) / std::max(Dot(e0, e0), 1e-6f));
    Vec2 pq1 = v1 - e1 * Saturate(Dot(v1, e1) / std::max(Dot(e1, e1), 1e-6f));
    Vec2 pq2 = v2 - e2 * Saturate(Dot(v2, e2) / std::max(Dot(e2, e2), 1e-6f));

    float crossArea = e0.x * e2.y - e0.y * e2.x;
    float s = (crossArea >= 0.0f) ? 1.0f : -1.0f;

    float d0x = Dot(pq0, pq0), d0y = s * (v0.x * e0.y - v0.y * e0.x);
    float d1x = Dot(pq1, pq1), d1y = s * (v1.x * e1.y - v1.y * e1.x);
    float d2x = Dot(pq2, pq2), d2y = s * (v2.x * e2.y - v2.y * e2.x);

    float minX = std::min(std::min(d0x, d1x), d2x);
    float minY = std::min(std::min(d0y, d1y), d2y);

    float inside = (minY > 0.0f) ? -1.0f : 1.0f;
    return std::sqrt(std::max(minX, 0.0f)) * inside;
}

inline bool IsArrowLikeShape(int s) noexcept {
    return (s == kShapeArrow || s == kShapeAppStarting || s == kShapeHelp ||
            s == kShapePin || s == kShapePerson || s == kShapeCopy || s == kShapeAlias);
}

inline bool IsResizeShape(int s) noexcept {
    return (s >= kShapeResizeH && s <= kShapeResizeNESW);
}

inline bool IsPanCenterShape(int s) noexcept {
    return (s >= kShapePanAll && s <= kShapePanH);
}

inline bool IsPanDirShape(int s) noexcept {
    return (s >= kShapePanN && s <= kShapePanNW);
}

inline bool IsPanShape(int s) noexcept {
    return (s >= kShapePanAll && s <= kShapePanNW);
}

inline float PanDirAngle(int s) noexcept {
    return (-0.5f * kPi) + static_cast<float>(s - kShapePanN) * (0.25f * kPi);
}

inline float ResizeAxisAngle(int s) noexcept {
    if (s == kShapeResizeH) return 0.0f;
    if (s == kShapeResizeV) return kPi * 0.5f;
    if (s == kShapeResizeNWSE) return kPi * 0.25f;
    return -kPi * 0.25f;
}

inline float LerpAngleShortest(float a, float b, float t) noexcept {
    float d = b - a;
    if (d >  kPi) d -= 2.0f * kPi;
    if (d < -kPi) d += 2.0f * kPi;
    return a + d * t;
}

inline float LerpSymmetricAxis(float a, float b, float t) noexcept {
    float d = b - a;
    if (d >  kPi * 0.5f) d -= kPi;
    if (d < -kPi * 0.5f) d += kPi;
    return a + d * t;
}

float SdGrabShape(Vec2 rel, float L, float grip) noexcept {
    Vec2 p = rel / std::max(L, 1.0f);
    float palm = SdRoundedBox(p - Vec2{ 0.025f, 0.110f }, Vec2{ 0.330f, 0.260f }, 0.205f);
    float index  = SdSegment(p, Vec2{ -0.222f,  0.012f }, Lerp(Vec2{ -0.337f, -0.448f }, Vec2{ -0.234f, -0.224f }, grip)) - 0.084f;
    float middle = SdSegment(p, Vec2{ -0.057f, -0.030f }, Lerp(Vec2{ -0.105f, -0.556f }, Vec2{ -0.063f, -0.267f }, grip)) - 0.086f;
    float ring   = SdSegment(p, Vec2{  0.106f, -0.025f }, Lerp(Vec2{  0.132f, -0.485f }, Vec2{  0.106f, -0.236f }, grip)) - 0.081f;
    float little = SdSegment(p, Vec2{  0.252f,  0.051f }, Lerp(Vec2{  0.360f, -0.321f }, Vec2{  0.260f, -0.187f }, grip)) - 0.074f;
    float fingers = std::min(std::min(index, middle), std::min(ring, little));
    float hand = SMin(palm, fingers, 0.058f);

    float tuck = SmoothStep(0.08f, 0.93f, grip);
    Vec2 thumbTip = Lerp(Vec2{ -0.523f, -0.123f }, Vec2{ -0.102f, 0.032f }, tuck);
    Vec2 thumbBase{ -0.175f, 0.219f };
    float thumb = SdSegment(p, thumbBase, thumbTip) - 0.095f;
    hand = SMin(hand, thumb, 0.078f);

    float curl = SmoothStep(0.30f, 1.0f, grip);
    float groove1 = Length(Vec2{ p.x + 0.149f, std::max(0.0f, p.y + 0.142f) });
    float groove2 = Length(Vec2{ p.x - 0.023f, std::max(0.0f, p.y + 0.161f) });
    float groove3 = Length(Vec2{ p.x - 0.183f, std::max(0.0f, p.y + 0.109f) });
    hand = std::max(hand, 0.008f - std::min(groove1, std::min(groove2, groove3)) - 0.125f * (1.0f - curl));
    return hand * L;
}

// Precomputed per-frame geometry for SkydiveDart & ClassicArrow (eliminates all pow/sin/cos from per-pixel loop!)
struct PrecompDart {
    Vec2 fwd, side;
    Vec2 A, B, C;
    float backX = 0.0f;
    float rCorner = 0.0f;
    float halfW = 0.0f;
    float triBlend = 0.0f;
    bool hasTri = false;
    bool isClassic = false;
    // Skydive notch
    float notchVis = 0.0f;
    Vec2 notchCenter{ 0.0f, 0.0f };
    float notchR = 0.0f;
    float notchK = 0.0f;
    // Classic stem
    float stemVis = 0.0f;
    float stemStart = 0.0f;
    float stemEnd = 0.0f;
    float stemR = 0.0f;
    float stemK = 0.0f;

    static PrecompDart Build(float L, float rHead, float ca, float sa, float morph, float curveSpin, int cursorStyle, bool growMode) noexcept {
        PrecompDart d{};
        d.fwd = { ca, sa };
        d.side = { -sa, ca };
        d.isClassic = (cursorStyle == 1);

        const float baseTipR = d.isClassic ? (L * 0.055f) : (L * 0.100f);
        const float bodyLen  = d.isClassic ? (L * 0.82f)  : L;
        const float baseW    = d.isClassic ? (L * 0.385f) : (L * 0.435f);
        const float midPulse = std::sin(Saturate(morph) * kPi);
        const float targetHeadR = rHead * (1.0f - 0.12f * midPulse);

        float ax = 0.0f, asym = 0.0f;
        if (growMode) {
            const float grow = 1.0f - Saturate(morph);
            const float gTip    = SmoothStep(0.04f, 0.72f, grow);
            const float gLen    = std::pow(SmoothStep(0.02f, 0.88f, grow), 0.82f);
            const float gWing   = std::pow(SmoothStep(0.06f, 0.90f, grow), 0.92f);
            const float gCorner = SmoothStep(0.04f, 0.68f, grow);

            d.rCorner = Lerp(targetHeadR, baseTipR, gCorner);
            ax        = Lerp(0.0f, -baseTipR, gTip);
            d.backX   = Lerp(0.0f, -(bodyLen - baseTipR), gLen);
            d.halfW   = Lerp(0.0f, std::max(baseW - baseTipR, 0.5f), gWing);
            asym      = 0.0f;
            if (d.isClassic) d.stemVis = SmoothStep(0.36f, 0.94f, grow);
            else d.notchVis = SmoothStep(0.32f, 0.92f, grow);
        } else {
            const float mWing   = SmoothStep(0.06f, d.isClassic ? 0.78f : 0.80f, morph);
            const float mLen    = SmoothStep(0.08f, 0.88f, morph);
            const float mCorner = SmoothStep(0.18f, 0.88f, morph);
            const float mMerge  = SmoothStep(0.32f, 0.96f, morph);

            d.rCorner = Lerp(baseTipR, targetHeadR, mCorner);
            const float pivotX = Lerp(d.isClassic ? (-L * 0.38f) : (-L * 0.40f), 0.0f, mMerge);
            ax        = Lerp(-baseTipR, pivotX, mLen);
            d.backX   = Lerp(-(bodyLen - baseTipR), pivotX, mLen);
            d.halfW   = Lerp(std::max(baseW - baseTipR, 0.5f), 0.0f, std::pow(mWing, 0.85f));
            asym      = std::clamp(curveSpin, -1.0f, 1.0f) * midPulse * (d.isClassic ? 0.15f : 0.18f);
            if (d.isClassic) d.stemVis = 1.0f - SmoothStep(0.04f, 0.54f, morph);
            else d.notchVis = 1.0f - SmoothStep(0.05f, 0.52f, morph);
        }

        d.A = { ax, 0.0f };
        d.hasTri = (d.halfW > 0.15f && std::abs(ax - d.backX) > 0.15f);
        if (d.hasTri) {
            const float bxOff = d.isClassic ? 0.0f : (asym * L * 0.08f);
            d.B = { d.backX + bxOff,  std::max(d.halfW * (1.0f + asym), 0.0f) };
            d.C = { d.backX - bxOff, -std::max(d.halfW * (1.0f - asym), 0.0f) };
            d.triBlend = SmoothStep(0.15f, 1.0f, d.halfW);
        }

        if (!d.isClassic && d.notchVis > 0.001f) {
            const float notchPush = (1.0f - d.notchVis) * L * 0.72f;
            d.notchCenter = { -(L * 1.18f + notchPush), 0.0f };
            d.notchR = L * 0.39f;
            d.notchK = L * 0.09f;
        }
        if (d.isClassic && d.stemVis > 0.01f) {
            d.stemStart = d.backX * 0.78f;
            d.stemEnd = Lerp(d.backX, -(L * 1.12f), d.stemVis);
            d.stemR = L * 0.088f * d.stemVis;
            d.stemK = 0.045f * L * d.stemVis;
        }
        return d;
    }

    inline float Eval(Vec2 rel) const noexcept {
        Vec2 pLocal{ Dot(rel, fwd), Dot(rel, side) };
        float dSeg = SdSegment(pLocal, A, Vec2{ backX, 0.0f }) - rCorner;
        float dTri = dSeg;
        if (hasTri) {
            float triRaw = SdTriangle(pLocal, A, B, C) - rCorner;
            dTri = (triBlend >= 0.9999f) ? triRaw : Lerp(dSeg, triRaw, triBlend);
        }
        if (!isClassic) {
            if (notchVis > 0.001f) {
                float dNotch = Length(pLocal - notchCenter) - notchR;
                dTri = SMax(dTri, -dNotch, notchK);
            }
        } else {
            if (stemVis > 0.01f) {
                float dStem = SdSegment(pLocal, Vec2{ stemStart, 0.0f }, Vec2{ stemEnd, 0.0f }) - stemR;
                dTri = SMin(dTri, dStem, stemK);
            }
        }
        return dTri;
    }
};

float SdOsuCursor(Vec2 rel, float L, float rHead, float morph, bool growMode) noexcept {
    float dist = Length(rel);
    float ringR = L * 0.40f;
    float ringT = L * 0.078f;
    float dRing = std::abs(dist - ringR) - ringT;
    float dDot  = dist - (L * 0.105f);
    float dRest = std::min(dRing, dDot);

    if (morph <= 0.001f) return dRest;
    float midPulse = std::sin(Saturate(morph) * kPi);
    float targetHeadR = rHead * (1.0f - 0.12f * midPulse);
    float dBall = dist - targetHeadR;

    if (growMode) {
        float grow = 1.0f - Saturate(morph);
        float gExpand = SmoothStep(0.06f, 0.92f, grow);
        float curR = Lerp(std::max(targetHeadR * 0.45f, L * 0.08f), ringR, gExpand);
        float curT = Lerp(targetHeadR * 0.55f, ringT, SmoothStep(0.08f, 0.92f, grow));
        float curDotR = Lerp(targetHeadR * 0.72f, L * 0.105f, SmoothStep(0.08f, 0.90f, grow));
        float dGrown = std::min(std::abs(dist - curR) - curT, dist - curDotR);
        return Lerp(dGrown, dBall, SmoothStep(0.68f, 0.98f, morph));
    }
    return Lerp(dRest, dBall, SmoothStep(0.06f, 0.82f, morph));
}

float SdDotCursor(Vec2 rel, float L, float rHead, float ca, float sa, float morph, bool growMode) noexcept {
    float restR = L * 0.26f;
    float midPulse = std::sin(Saturate(morph) * kPi);
    float rCur = Lerp(restR, rHead * (1.0f - 0.10f * midPulse), SmoothStep(0.05f, 0.85f, morph));
    if (growMode) {
        return Length(rel) - rCur;
    }

    Vec2 fwd{ ca, sa };
    Vec2 side{ -sa, ca };
    Vec2 pLocal{ Dot(rel, fwd), Dot(rel, side) };
    float stretch = midPulse * L * 0.24f;
    return SdSegment(pLocal, Vec2{ 0.0f, 0.0f }, Vec2{ -stretch, 0.0f }) - rCur;
}

float SdArrowShape(Vec2 rel, float L, float rHead, float ca, float sa, float morph, int cursorStyle, bool growMode, const PrecompDart& dart) noexcept {
    switch (cursorStyle) {
    case 1:  return dart.Eval(rel);
    case 2:  return SdOsuCursor(rel, L, rHead, morph, growMode);
    case 3:  return SdDotCursor(rel, L, rHead, ca, sa, morph, growMode);
    default: return dart.Eval(rel);
    }
}

float SdHandShape(Vec2 rel, float L) noexcept {
    constexpr float ca = 0.99452f;
    constexpr float sa = -0.10453f;
    Vec2 p{ rel.x * ca - rel.y * sa, rel.x * sa + rel.y * ca };

    float dIndex  = SdSegment(p, Vec2{ 0.0f,     0.105f * L }, Vec2{ 0.0f,     0.58f * L }) - 0.100f * L;
    float dMiddle = SdSegment(p, Vec2{ 0.195f * L, 0.35f * L }, Vec2{ 0.195f * L, 0.62f * L }) - 0.095f * L;
    float dRing   = SdSegment(p, Vec2{ 0.380f * L, 0.40f * L }, Vec2{ 0.380f * L, 0.65f * L }) - 0.090f * L;
    float dPinky  = SdSegment(p, Vec2{ 0.545f * L, 0.48f * L }, Vec2{ 0.545f * L, 0.70f * L }) - 0.082f * L;

    float dFingers = std::min(std::min(dIndex, dMiddle), std::min(dRing, dPinky));
    float dPalm = SdRoundedBox(p - Vec2{ 0.245f * L, 0.74f * L }, Vec2{ 0.355f * L, 0.215f * L }, 0.165f * L);
    float dThumb = SdSegment(p, Vec2{ -0.02f * L, 0.78f * L }, Vec2{ -0.23f * L, 0.54f * L }) - 0.095f * L;

    float dBody = SMin(dFingers, dPalm, 0.055f * L);
    return SMin(dBody, dThumb, 0.065f * L);
}

float SdIBeamShape(Vec2 rel, float L, float rHead, float morph) noexcept {
    float close = SmoothStep(0.0f, 0.96f, morph);
    float halfH = 0.48f * L * (1.0f - close);
    float serifW = 0.20f * L * (1.0f - SmoothStep(0.0f, 0.68f, morph));
    float thick = Lerp(0.056f * L, rHead, SmoothStep(0.12f, 0.96f, morph));

    float dStem = SdSegment(rel, Vec2{ 0.0f, -halfH }, Vec2{ 0.0f, halfH }) - thick;
    float dTop  = SdSegment(rel, Vec2{ -serifW, -halfH }, Vec2{ serifW, -halfH }) - (thick * 0.92f);
    float dBot  = SdSegment(rel, Vec2{ -serifW,  halfH }, Vec2{ serifW,  halfH }) - (thick * 0.92f);

    return SMin(dStem, std::min(dTop, dBot), 0.075f * L * (1.0f - close));
}

float SdResizeAxisShape(Vec2 rel, float L, float axisAngle) noexcept {
    float ca = std::cos(-axisAngle);
    float sa = std::sin(-axisAngle);
    Vec2 p{ rel.x * ca - rel.y * sa, rel.x * sa + rel.y * ca };
    Vec2 q{ std::abs(p.x), p.y };

    float dShaft = SdSegment(q, Vec2{ 0.0f, 0.0f }, Vec2{ 0.36f * L, 0.0f }) - 0.058f * L;
    float tipR = 0.052f * L;
    float dHead = SdTriangle(q, Vec2{ 0.50f * L - tipR, 0.0f }, Vec2{ 0.24f * L, 0.195f * L }, Vec2{ 0.24f * L, -0.195f * L }) - tipR;
    return SMin(dShaft, dHead, 0.038f * L);
}

float SdCrossShape(Vec2 rel, float L) noexcept {
    float arm = 0.46f * L;
    float r = 0.056f * L;
    float dH = SdSegment(rel, Vec2{ -arm, 0.0f }, Vec2{ arm, 0.0f }) - r;
    float dV = SdSegment(rel, Vec2{ 0.0f, -arm }, Vec2{ 0.0f, arm }) - r;
    return SMin(dH, dV, 0.045f * L);
}

float SdMoveAllShape(Vec2 rel, float L) noexcept {
    Vec2 q{ std::abs(rel.x), std::abs(rel.y) };
    if (q.y > q.x) std::swap(q.x, q.y);

    float dShaft = SdSegment(q, Vec2{ 0.0f, 0.0f }, Vec2{ 0.42f * L, 0.0f }) - 0.052f * L;
    float tipR = 0.042f * L;
    float dHead = SdTriangle(q, Vec2{ 0.56f * L - tipR, 0.0f }, Vec2{ 0.35f * L, 0.145f * L }, Vec2{ 0.35f * L, -0.145f * L }) - tipR;
    return SMin(dShaft, dHead, 0.030f * L);
}

float SdWaitShape(Vec2 rel, float L, float timeSec) noexcept {
    float spinA = timeSec * 5.0f;
    float halfSpan = 1.35f + 0.55f * std::sin(timeSec * 2.5f);
    float dArc1 = SdArcRing(rel, spinA, halfSpan, 0.36f * L, 0.068f * L);
    float dDot  = Length(rel) - 0.075f * L;
    return std::min(dArc1, dDot);
}

float SdResizeAxisShapeGrow(Vec2 rel, float L, float axisAngle, float rHead, float morph) noexcept {
    float grow = 1.0f - Saturate(morph);
    float arm = std::pow(SmoothStep(0.05f, 0.92f, grow), 0.86f);
    float headW = SmoothStep(0.12f, 0.92f, grow);
    float gSharp = SmoothStep(0.06f, 0.80f, grow);
    float midPulse = std::sin(Saturate(morph) * kPi);
    float targetHeadR = rHead * (1.0f - 0.12f * midPulse);

    float ca = std::cos(-axisAngle);
    float sa = std::sin(-axisAngle);
    Vec2 p{ rel.x * ca - rel.y * sa, rel.x * sa + rel.y * ca };
    Vec2 q{ std::abs(p.x), p.y };

    float rShaft = Lerp(targetHeadR, 0.058f * L, gSharp);
    float dShaft = SdSegment(q, Vec2{ 0.0f, 0.0f }, Vec2{ 0.36f * L * arm, 0.0f }) - rShaft;

    float tipR = Lerp(targetHeadR, 0.052f * L, gSharp);
    float tipX = Lerp(0.0f, 0.50f * L - 0.052f * L, arm);
    float backX = Lerp(0.0f, 0.24f * L, arm);
    float wingH = 0.195f * L * headW;
    float dOut = dShaft;
    if (wingH > 0.15f && (tipX - backX) > 0.15f) {
        float dHead = SdTriangle(q, Vec2{ tipX, 0.0f }, Vec2{ backX, wingH }, Vec2{ backX, -wingH }) - tipR;
        dOut = SMin(dShaft, dHead, 0.038f * L * headW);
    }
    return Lerp(dOut, Length(rel) - targetHeadR, SmoothStep(0.72f, 0.98f, morph));
}

float SdCrossShapeGrow(Vec2 rel, float L, float rHead, float morph) noexcept {
    float grow = 1.0f - Saturate(morph);
    float arm = 0.46f * L * std::pow(SmoothStep(0.05f, 0.92f, grow), 0.86f);
    float midPulse = std::sin(Saturate(morph) * kPi);
    float targetHeadR = rHead * (1.0f - 0.12f * midPulse);
    float r = Lerp(targetHeadR, 0.056f * L, SmoothStep(0.06f, 0.80f, grow));
    float dH = SdSegment(rel, Vec2{ -arm, 0.0f }, Vec2{ arm, 0.0f }) - r;
    float dV = SdSegment(rel, Vec2{ 0.0f, -arm }, Vec2{ 0.0f, arm }) - r;
    float dOut = SMin(dH, dV, 0.045f * L * SmoothStep(0.10f, 0.90f, grow));
    return Lerp(dOut, Length(rel) - targetHeadR, SmoothStep(0.74f, 0.98f, morph));
}

float SdMoveAllShapeGrow(Vec2 rel, float L, float rHead, float morph) noexcept {
    float grow = 1.0f - Saturate(morph);
    float arm = std::pow(SmoothStep(0.05f, 0.92f, grow), 0.86f);
    float headW = SmoothStep(0.12f, 0.92f, grow);
    float gSharp = SmoothStep(0.06f, 0.80f, grow);
    float midPulse = std::sin(Saturate(morph) * kPi);
    float targetHeadR = rHead * (1.0f - 0.12f * midPulse);

    Vec2 q{ std::abs(rel.x), std::abs(rel.y) };
    if (q.y > q.x) std::swap(q.x, q.y);

    float dShaft = SdSegment(q, Vec2{ 0.0f, 0.0f }, Vec2{ 0.42f * L * arm, 0.0f }) - Lerp(targetHeadR, 0.052f * L, gSharp);
    float tipR = Lerp(targetHeadR, 0.042f * L, gSharp);
    float tipX = Lerp(0.0f, 0.56f * L - 0.042f * L, arm);
    float backX = Lerp(0.0f, 0.35f * L, arm);
    float wingH = 0.145f * L * headW;
    float dOut = dShaft;
    if (wingH > 0.15f && (tipX - backX) > 0.15f) {
        float dHead = SdTriangle(q, Vec2{ tipX, 0.0f }, Vec2{ backX, wingH }, Vec2{ backX, -wingH }) - tipR;
        dOut = SMin(dShaft, dHead, 0.030f * L * headW);
    }
    return Lerp(dOut, Length(rel) - targetHeadR, SmoothStep(0.72f, 0.98f, morph));
}

float SdWaitShapeGrow(Vec2 rel, float L, float rHead, float morph, float timeSec) noexcept {
    float grow = 1.0f - Saturate(morph);
    float midPulse = std::sin(Saturate(morph) * kPi);
    float targetHeadR = rHead * (1.0f - 0.12f * midPulse);
    float gExpand = SmoothStep(0.06f, 0.92f, grow);
    float spinA = timeSec * 5.0f;
    float halfSpan = 1.35f + 0.55f * std::sin(timeSec * 2.5f);
    float rad = Lerp(std::max(targetHeadR * 0.42f, L * 0.08f), 0.36f * L, gExpand);
    float thick = Lerp(targetHeadR * 0.56f, 0.068f * L, SmoothStep(0.08f, 0.85f, grow));
    float dArc = SdArcRing(rel, spinA, halfSpan, rad, thick);
    float dDot = Length(rel) - Lerp(targetHeadR * 0.65f, 0.075f * L, SmoothStep(0.08f, 0.90f, grow));
    return Lerp(std::min(dArc, dDot), Length(rel) - targetHeadR, SmoothStep(0.68f, 0.98f, morph));
}

float SdNoShape(Vec2 rel, float L, float rHead, float morph, bool growMode) noexcept {
    float dist = Length(rel);
    float midPulse = std::sin(Saturate(morph) * kPi);
    float targetHeadR = rHead * (1.0f - 0.12f * midPulse);
    float dBall = dist - targetHeadR;

    if (growMode && morph > 0.001f) {
        float grow = 1.0f - Saturate(morph);
        float gRing = SmoothStep(0.05f, 0.92f, grow);
        float gSlash = SmoothStep(0.14f, 0.94f, grow);
        float rad = Lerp(std::max(targetHeadR * 0.42f, L * 0.08f), 0.37f * L, gRing);
        float thick = Lerp(targetHeadR * 0.56f, 0.076f * L, SmoothStep(0.08f, 0.85f, grow));
        float dRing = std::abs(dist - rad) - thick;
        float sl = 0.255f * L * gSlash;
        float dSlash = SdSegment(rel, Vec2{ -sl, -sl }, Vec2{ sl, sl }) - Lerp(targetHeadR * 0.50f, 0.068f * L, SmoothStep(0.08f, 0.85f, grow));
        float dOut = SMin(dRing, dSlash, 0.028f * L * gSlash);
        return Lerp(dOut, dBall, SmoothStep(0.68f, 0.98f, morph));
    }

    float dRingRest = std::abs(dist - 0.37f * L) - 0.076f * L;
    float dSlashRest = SdSegment(rel, Vec2{ -0.255f * L, -0.255f * L }, Vec2{ 0.255f * L, 0.255f * L }) - 0.068f * L;
    float dRest = SMin(dRingRest, dSlashRest, 0.028f * L);
    if (morph <= 0.001f) return dRest;
    return Lerp(dRest, dBall, SmoothStep(0.04f, 0.86f, morph));
}

float SdUpArrowShape(Vec2 rel, float L, float rHead, float morph, bool growMode) noexcept {
    float baseTipR = 0.062f * L;
    float midPulse = std::sin(Saturate(morph) * kPi);
    float targetHeadR = rHead * (1.0f - 0.12f * midPulse);

    if (growMode && morph > 0.001f) {
        float grow = 1.0f - Saturate(morph);
        float gTip = SmoothStep(0.04f, 0.72f, grow);
        float gLen = std::pow(SmoothStep(0.02f, 0.88f, grow), 0.82f);
        float gWing = std::pow(SmoothStep(0.06f, 0.90f, grow), 0.92f);
        float gSharp = SmoothStep(0.04f, 0.68f, grow);

        float rCorner = Lerp(targetHeadR, baseTipR, gSharp);
        float tipY = Lerp(0.0f, baseTipR, gTip);
        float baseY = Lerp(0.0f, 0.48f * L, gLen);
        float halfW = Lerp(0.0f, 0.27f * L, gWing);

        Vec2 A{ 0.0f, tipY };
        float dSeg = SdSegment(rel, A, Vec2{ 0.0f, baseY }) - rCorner;
        float dTri = dSeg;
        if (halfW > 0.15f && (baseY - tipY) > 0.15f) {
            float triRaw = SdTriangle(rel, A, Vec2{ halfW, baseY }, Vec2{ -halfW, baseY }) - rCorner;
            dTri = Lerp(dSeg, triRaw, SmoothStep(0.15f, 1.0f, halfW));
        }
        float stemVis = SmoothStep(0.36f, 0.94f, grow);
        if (stemVis > 0.01f) {
            float stemEnd = Lerp(baseY, 0.94f * L, stemVis);
            float dStem = SdSegment(rel, Vec2{ 0.0f, baseY * 0.82f }, Vec2{ 0.0f, stemEnd }) - (0.078f * L * stemVis);
            dTri = SMin(dTri, dStem, 0.04f * L * stemVis);
        }
        return dTri;
    }

    float dHead = SdTriangle(rel, Vec2{ 0.0f, baseTipR }, Vec2{ 0.27f * L, 0.48f * L }, Vec2{ -0.27f * L, 0.48f * L }) - baseTipR;
    float dStem = SdSegment(rel, Vec2{ 0.0f, 0.40f * L }, Vec2{ 0.0f, 0.94f * L }) - 0.078f * L;
    float dRest = SMin(dHead, dStem, 0.04f * L);
    if (morph <= 0.001f) return dRest;
    return Lerp(dRest, Length(rel) - targetHeadR, SmoothStep(0.04f, 0.86f, morph));
}

float EvalArrowBadgeSDF(int shapeId, Vec2 rel, float L, float morph, int cursorStyle, float timeSec) noexcept {
    if (shapeId == kShapeAppStarting) {
        float spinVis = 1.0f - SmoothStep(0.10f, 0.65f, morph);
        if (spinVis <= 0.01f) return 1e6f;
        Vec2 spinCenter = (cursorStyle >= 2) ? Vec2{ 0.62f * L, 0.52f * L } : Vec2{ 0.84f * L, 0.58f * L };
        float spinA = timeSec * 5.4f;
        float halfSpan = 1.35f + 0.45f * std::sin(timeSec * 2.6f);
        return SdArcRing(rel - spinCenter, spinA, halfSpan, 0.21f * L * spinVis, 0.048f * L * spinVis);
    }

    float badgeVis = SmoothStep(0.28f, 0.92f, 1.0f - Saturate(morph));
    if (badgeVis <= 0.02f) return 1e6f;

    Vec2 badgeCenter = (cursorStyle >= 2) ? Vec2{ 0.66f * L, 0.54f * L } : Vec2{ 0.92f * L, 0.62f * L };
    Vec2 q = (rel - badgeCenter) / badgeVis;

    if (shapeId == kShapeHelp) {
        float dHook = SdArcRing(q - Vec2{ 0.0f, -0.105f * L }, 1.95f, 1.25f, 0.125f * L, 0.045f * L);
        float dNeck = SdSegment(q, Vec2{ 0.088f * L, -0.015f * L }, Vec2{ 0.0f, 0.085f * L }) - 0.045f * L;
        float dStem = SdSegment(q, Vec2{ 0.0f, 0.075f * L }, Vec2{ 0.0f, 0.125f * L }) - 0.045f * L;
        float dDot  = Length(q - Vec2{ 0.0f, 0.245f * L }) - 0.052f * L;
        return std::min(SMin(SMin(dHook, dNeck, 0.022f * L), dStem, 0.022f * L), dDot) * badgeVis;
    }
    if (shapeId == kShapePin) {
        float dTop = Length(q - Vec2{ 0.0f, -0.075f * L }) - 0.165f * L;
        float dTip = SdTriangle(q, Vec2{ 0.0f, 0.245f * L }, Vec2{ -0.132f * L, -0.015f * L }, Vec2{ 0.132f * L, -0.015f * L }) - 0.022f * L;
        float dPin = SMin(dTop, dTip, 0.036f * L);
        float dHole = Length(q - Vec2{ 0.0f, -0.075f * L }) - 0.064f * L;
        return SMax(dPin, -dHole, 0.014f * L) * badgeVis;
    }
    if (shapeId == kShapeCopy) {
        float dH = SdSegment(q, Vec2{ -0.145f * L, 0.0f }, Vec2{ 0.145f * L, 0.0f }) - 0.048f * L;
        float dV = SdSegment(q, Vec2{ 0.0f, -0.145f * L }, Vec2{ 0.0f, 0.145f * L }) - 0.048f * L;
        return SMin(dH, dV, 0.024f * L) * badgeVis;
    }
    if (shapeId == kShapeAlias) {
        float dArc = SdArcRing(q - Vec2{ 0.04f * L, 0.10f * L }, 0.78f, 1.80f, 0.155f * L, 0.042f * L);
        float dHead = SdTriangle(q, Vec2{ 0.18f * L, -0.14f * L }, Vec2{ 0.01f * L, -0.15f * L }, Vec2{ 0.13f * L, 0.02f * L }) - 0.024f * L;
        return SMin(dArc, dHead, 0.022f * L) * badgeVis;
    }
    float dHead = Length(q - Vec2{ 0.0f, -0.12f * L }) - 0.105f * L;
    float dShoulders = SdRoundedBox(q - Vec2{ 0.0f, 0.13f * L }, Vec2{ 0.195f * L, 0.105f * L }, 0.095f * L);
    return std::min(dHead, dShoulders) * badgeVis;
}

float SdPanCenterShape(Vec2 rel, float L, float rHead, float morph, int shapeId, bool growMode) noexcept {
    float grow = (growMode && morph > 0.001f) ? (1.0f - Saturate(morph)) : 1.0f;
    float spread = (growMode && morph > 0.001f) ? std::pow(SmoothStep(0.05f, 0.90f, grow), 0.86f) : 1.0f;
    float midPulse = std::sin(Saturate(morph) * kPi);
    float targetHeadR = rHead * (1.0f - 0.12f * midPulse);

    float dOut = Length(rel) - Lerp(targetHeadR * 0.72f, 0.115f * L, SmoothStep(0.06f, 0.85f, grow));

    float chevScale = SmoothStep(0.14f, 0.92f, grow);
    float tipR = 0.036f * L * chevScale;
    float innerD = 0.255f * L * spread;
    float tipD   = 0.485f * L * spread;
    float wingW  = 0.155f * L * chevScale;

    if (chevScale > 0.02f) {
        Vec2 q{ std::abs(rel.x), std::abs(rel.y) };
        if (shapeId == kShapePanAll || shapeId == kShapePanV) {
            float dV = SdTriangle(q, Vec2{ 0.0f, tipD }, Vec2{ wingW, innerD }, Vec2{ -wingW, innerD }) - tipR;
            dOut = std::min(dOut, dV);
        }
        if (shapeId == kShapePanAll || shapeId == kShapePanH) {
            float dH = SdTriangle(q, Vec2{ tipD, 0.0f }, Vec2{ innerD, wingW }, Vec2{ innerD, -wingW }) - tipR;
            dOut = std::min(dOut, dH);
        }
    }

    if (morph <= 0.001f) return dOut;
    float dBall = Length(rel) - targetHeadR;
    return Lerp(dOut, dBall, growMode ? SmoothStep(0.70f, 0.98f, morph) : SmoothStep(0.04f, 0.86f, morph));
}

float SdPanDirShape(Vec2 rel, float L, float dirAngle, float rHead, float morph, bool growMode) noexcept {
    float grow = (growMode && morph > 0.001f) ? (1.0f - Saturate(morph)) : 1.0f;
    float spread = (growMode && morph > 0.001f) ? std::pow(SmoothStep(0.05f, 0.90f, grow), 0.86f) : 1.0f;
    float midPulse = std::sin(Saturate(morph) * kPi);
    float targetHeadR = rHead * (1.0f - 0.12f * midPulse);

    float ca = std::cos(-dirAngle);
    float sa = std::sin(-dirAngle);
    Vec2 p{ rel.x * ca - rel.y * sa, rel.x * sa + rel.y * ca };

    float dOut = Length(p - Vec2{ -0.14f * L * spread, 0.0f }) - Lerp(targetHeadR * 0.72f, 0.108f * L, SmoothStep(0.06f, 0.85f, grow));

    float chevScale = SmoothStep(0.14f, 0.92f, grow);
    if (chevScale > 0.02f) {
        float tipR = 0.042f * L * chevScale;
        float tipX = 0.42f * L * spread;
        float backX = 0.10f * L * spread;
        float wingW = 0.22f * L * chevScale;
        float dArrow = SdTriangle(p, Vec2{ tipX, 0.0f }, Vec2{ backX, wingW }, Vec2{ backX, -wingW }) - tipR;
        dOut = std::min(dOut, dArrow);
    }

    if (morph <= 0.001f) return dOut;
    float dBall = Length(rel) - targetHeadR;
    return Lerp(dOut, dBall, growMode ? SmoothStep(0.70f, 0.98f, morph) : SmoothStep(0.04f, 0.86f, morph));
}

float SdZoomShape(Vec2 rel, float L, float rHead, float morph, bool isZoomIn, bool growMode) noexcept {
    float grow = (growMode && morph > 0.001f) ? (1.0f - Saturate(morph)) : 1.0f;
    float spread = (growMode && morph > 0.001f) ? SmoothStep(0.05f, 0.92f, grow) : 1.0f;
    float midPulse = std::sin(Saturate(morph) * kPi);
    float targetHeadR = rHead * (1.0f - 0.12f * midPulse);

    float lensR = Lerp(std::max(targetHeadR * 0.44f, L * 0.08f), 0.31f * L, spread);
    float ringT = Lerp(targetHeadR * 0.52f, 0.064f * L, SmoothStep(0.08f, 0.85f, grow));
    float dLens = std::abs(Length(rel) - lensR) - ringT;

    float symW = 0.145f * L * SmoothStep(0.18f, 0.92f, grow);
    float dSym = SdSegment(rel, Vec2{ -symW, 0.0f }, Vec2{ symW, 0.0f }) - 0.046f * L;
    if (isZoomIn) {
        float dV = SdSegment(rel, Vec2{ 0.0f, -symW }, Vec2{ 0.0f, symW }) - 0.046f * L;
        dSym = SMin(dSym, dV, 0.020f * L);
    }

    float handleVis = SmoothStep(0.32f, 0.95f, grow);
    float dOut = std::min(dLens, dSym);
    if (handleVis > 0.02f) {
        Vec2 h0{ 0.225f * L, 0.225f * L };
        Vec2 h1 = Lerp(h0, Vec2{ 0.50f * L, 0.50f * L }, handleVis);
        float dHandle = SdSegment(rel, h0, h1) - (0.068f * L * handleVis);
        dOut = SMin(dOut, dHandle, 0.025f * L * handleVis);
    }

    if (morph <= 0.001f) return dOut;
    float dBall = Length(rel) - targetHeadR;
    return Lerp(dOut, dBall, growMode ? SmoothStep(0.70f, 0.98f, morph) : SmoothStep(0.04f, 0.86f, morph));
}

float SdCellShape(Vec2 rel, float L, float rHead, float morph, bool growMode) noexcept {
    float grow = (growMode && morph > 0.001f) ? (1.0f - Saturate(morph)) : 1.0f;
    float arm = 0.39f * L * ((growMode && morph > 0.001f) ? std::pow(SmoothStep(0.05f, 0.92f, grow), 0.86f) : 1.0f);
    float midPulse = std::sin(Saturate(morph) * kPi);
    float targetHeadR = rHead * (1.0f - 0.12f * midPulse);
    float thick = Lerp(targetHeadR * 0.72f, 0.125f * L, SmoothStep(0.08f, 0.85f, grow));
    float dH = SdRoundedBox(rel, Vec2{ arm, thick }, 0.055f * L);
    float dV = SdRoundedBox(rel, Vec2{ thick, arm }, 0.055f * L);
    float dOut = SMin(dH, dV, 0.028f * L);
    if (morph <= 0.001f) return dOut;
    return Lerp(dOut, Length(rel) - targetHeadR, growMode ? SmoothStep(0.72f, 0.98f, morph) : SmoothStep(0.04f, 0.86f, morph));
}

float SdSplitResizeShape(Vec2 rel, float L, float rHead, float morph, bool isRow, bool growMode) noexcept {
    Vec2 p = isRow ? Vec2{ rel.y, -rel.x } : rel;
    float grow = (growMode && morph > 0.001f) ? (1.0f - Saturate(morph)) : 1.0f;
    float spread = (growMode && morph > 0.001f) ? std::pow(SmoothStep(0.05f, 0.92f, grow), 0.86f) : 1.0f;
    float midPulse = std::sin(Saturate(morph) * kPi);
    float targetHeadR = rHead * (1.0f - 0.12f * midPulse);

    float barH = 0.42f * L * spread;
    float dBar = SdSegment(p, Vec2{ 0.0f, -barH }, Vec2{ 0.0f, barH }) - Lerp(targetHeadR * 0.52f, 0.058f * L, SmoothStep(0.08f, 0.85f, grow));
    Vec2 q{ std::abs(p.x), p.y };
    float dOut = dBar;
    float headScale = SmoothStep(0.14f, 0.92f, grow);
    if (headScale > 0.02f) {
        float dShaft = SdSegment(q, Vec2{ 0.11f * L * spread, 0.0f }, Vec2{ 0.36f * L * spread, 0.0f }) - (0.048f * L * headScale);
        float tipR = 0.040f * L * headScale;
        float dTri = SdTriangle(q,
            Vec2{ 0.50f * L * spread - tipR, 0.0f },
            Vec2{ 0.25f * L * spread,  0.18f * L * headScale },
            Vec2{ 0.25f * L * spread, -0.18f * L * headScale }) - tipR;
        dOut = std::min(dBar, SMin(dShaft, dTri, 0.026f * L * headScale));
    }
    if (morph <= 0.001f) return dOut;
    return Lerp(dOut, Length(rel) - targetHeadR, growMode ? SmoothStep(0.72f, 0.98f, morph) : SmoothStep(0.04f, 0.86f, morph));
}

float EvalHandLikeRest(int shapeId, Vec2 p, float L, float grip) noexcept {
    if (shapeId == kShapeHand) return SdHandShape(p, L);
    return SdGrabShape(p, L, grip);
}

float EvalSingleShape(
    int shapeId, Vec2 rel, float L, float rHead, float ca, float sa,
    float morph, float curveSpin, int cursorStyle, float timeSec, float grip, bool growMode,
    const PrecompDart& dart) noexcept {
    (void)curveSpin;

    if (IsArrowLikeShape(shapeId)) {
        float dArrow = SdArrowShape(rel, L, rHead, ca, sa, morph, cursorStyle, growMode, dart);
        if (shapeId == kShapeArrow) return dArrow;
        return std::min(dArrow, EvalArrowBadgeSDF(shapeId, rel, L, morph, cursorStyle, timeSec));
    }
    if (shapeId == kShapeIBeam) return SdIBeamShape(rel, L, rHead, morph);
    if (shapeId == kShapeNo) return SdNoShape(rel, L, rHead, morph, growMode);
    if (shapeId == kShapeUpArrow) return SdUpArrowShape(rel, L, rHead, morph, growMode);
    if (IsPanCenterShape(shapeId)) return SdPanCenterShape(rel, L, rHead, morph, shapeId, growMode);
    if (IsPanDirShape(shapeId)) return SdPanDirShape(rel, L, PanDirAngle(shapeId), rHead, morph, growMode);
    if (shapeId == kShapeZoomIn || shapeId == kShapeZoomOut) {
        return SdZoomShape(rel, L, rHead, morph, shapeId == kShapeZoomIn, growMode);
    }
    if (shapeId == kShapeCell) return SdCellShape(rel, L, rHead, morph, growMode);
    if (shapeId == kShapeColResize || shapeId == kShapeRowResize) {
        return SdSplitResizeShape(rel, L, rHead, morph, shapeId == kShapeRowResize, growMode);
    }
    if (shapeId == kShapeVertText) return SdIBeamShape(Vec2{ rel.y, -rel.x }, L, rHead, morph);

    if (growMode && morph > 0.001f) {
        if (IsResizeShape(shapeId)) return SdResizeAxisShapeGrow(rel, L, ResizeAxisAngle(shapeId), rHead, morph);
        if (shapeId == kShapeCross) return SdCrossShapeGrow(rel, L, rHead, morph);
        if (shapeId == kShapeMoveAll) return SdMoveAllShapeGrow(rel, L, rHead, morph);
        if (shapeId == kShapeWait) return SdWaitShapeGrow(rel, L, rHead, morph, timeSec);

        float grow = 1.0f - Saturate(morph);
        float s = Lerp(0.26f, 1.0f, std::pow(SmoothStep(0.04f, 0.92f, grow), 0.90f));
        float dGrown = EvalHandLikeRest(shapeId, rel / s, L, grip) * s;
        float midPulse = std::sin(Saturate(morph) * kPi);
        float targetHeadR = rHead * (1.0f - 0.14f * midPulse);
        float dBall = Length(rel) - targetHeadR;
        return Lerp(dGrown, dBall, SmoothStep(0.52f, 0.95f, morph));
    }

    float dRest = 1e6f;
    switch (shapeId) {
    case kShapeHand:        dRest = SdHandShape(rel, L); break;
    case kShapeResizeH:
    case kShapeResizeV:
    case kShapeResizeNWSE:
    case kShapeResizeNESW:  dRest = SdResizeAxisShape(rel, L, ResizeAxisAngle(shapeId)); break;
    case kShapeCross:       dRest = SdCrossShape(rel, L); break;
    case kShapeMoveAll:     dRest = SdMoveAllShape(rel, L); break;
    case kShapeGrab:
    case kShapeGrabbing:    dRest = SdGrabShape(rel, L, grip); break;
    default:                dRest = SdWaitShape(rel, L, timeSec); break;
    }

    if (morph <= 0.001f) return dRest;
    float midPulse = std::sin(Saturate(morph) * kPi);
    float targetHeadR = rHead * (1.0f - 0.14f * midPulse);
    float dBall = Length(rel) - targetHeadR;
    return Lerp(dRest, dBall, SmoothStep(0.04f, 0.86f, morph));
}

inline Vec2 ShapeVisualCenter(int shapeId, float L, float arrowCenterOff) noexcept {
    if (IsArrowLikeShape(shapeId)) return Vec2{ 0.18f * L, 0.36f * L } * arrowCenterOff;
    if (shapeId == kShapeHand)     return Vec2{ 0.14f * L, 0.44f * L };
    if (shapeId == kShapeUpArrow)  return Vec2{ 0.0f, 0.44f * L };
    return Vec2{ 0.0f, 0.0f };
}

float EvalUnifiedCursorSDF(
    Vec2 rel, float L, float rHead, float ca, float sa, float morph,
    int prevShape, int currShape, float shapeBlend, float curveSpin,
    int cursorStyle, float timeSec, bool growMode, const PrecompDart& dart) noexcept {

    if (prevShape != currShape && shapeBlend > 0.001f && shapeBlend < 0.999f &&
        IsResizeShape(prevShape) && IsResizeShape(currShape)) {
        float ang = LerpSymmetricAxis(ResizeAxisAngle(prevShape), ResizeAxisAngle(currShape), shapeBlend);
        if (growMode && morph > 0.001f) {
            return SdResizeAxisShapeGrow(rel, L, ang, rHead, morph);
        }
        float dRot = SdResizeAxisShape(rel, L, ang);
        if (morph <= 0.001f) return dRot;
        float midPulse = std::sin(Saturate(morph) * kPi);
        float targetHeadR = rHead * (1.0f - 0.14f * midPulse);
        return Lerp(dRot, Length(rel) - targetHeadR, SmoothStep(0.04f, 0.86f, morph));
    }

    if (prevShape != currShape && shapeBlend > 0.001f && shapeBlend < 0.999f &&
        IsPanDirShape(prevShape) && IsPanDirShape(currShape)) {
        float ang = LerpAngleShortest(PanDirAngle(prevShape), PanDirAngle(currShape), shapeBlend);
        return SdPanDirShape(rel, L, ang, rHead, morph, growMode);
    }

    float grip = (prevShape == kShapeGrabbing || currShape == kShapeGrabbing) ? 1.0f : 0.0f;
    if ((prevShape == kShapeGrab && currShape == kShapeGrabbing) ||
        (prevShape == kShapeGrabbing && currShape == kShapeGrab)) {
        grip = Lerp(static_cast<float>(prevShape - kShapeGrab), static_cast<float>(currShape - kShapeGrab), shapeBlend);
        prevShape = currShape;
    }

    const bool doBlend = (prevShape != currShape) && (shapeBlend > 0.001f) && (shapeBlend < 0.999f);
    if (!doBlend) {
        const int singleId = (shapeBlend <= 0.001f) ? prevShape : currShape;
        return EvalSingleShape(singleId, rel, L, rHead, ca, sa, morph, curveSpin, cursorStyle, timeSec, grip, growMode, dart);
    }

    float arrowCenterOff = (cursorStyle >= 2) ? 0.0f : 1.0f;
    Vec2 cPrev = ShapeVisualCenter(prevShape, L, arrowCenterOff);
    Vec2 cCurr = ShapeVisualCenter(currShape, L, arrowCenterOff);
    float shapePresence = 1.0f - SmoothStep(0.10f, 0.86f, morph);
    Vec2 centerShift = (cCurr - cPrev) * shapePresence;

    float d0 = EvalSingleShape(prevShape, rel - centerShift * shapeBlend, L, rHead, ca, sa, morph, curveSpin, cursorStyle, timeSec, grip, growMode, dart);
    float d1 = EvalSingleShape(currShape, rel + centerShift * (1.0f - shapeBlend), L, rHead, ca, sa, morph, curveSpin, cursorStyle, timeSec, grip, growMode, dart);
    float bridgeBoost = 0.032f * L * std::sin(shapeBlend * kPi) * shapePresence;
    return Lerp(d0, d1, shapeBlend) - bridgeBoost;
}

inline float BladeCoverage(float distancePx, float radius, float alpha, float dpi, float slashZ) noexcept {
    float width = std::max(0.42f * dpi, radius * Lerp(0.32f, 0.97f, slashZ));
    if (distancePx >= width + 0.35f) return 0.0f;
    float profile = 1.0f - SmoothStep(0.0f, width + 0.35f, distancePx);
    return profile * std::sqrt(Saturate(alpha));
}

inline float ShapeSlenderWeight(int s, int cursorStyle) noexcept {
    if (s == kShapeIBeam || s == kShapeVertText || s == kShapeCross ||
        s == kShapeWait || s == kShapeNo ||
        s == kShapeZoomIn || s == kShapeZoomOut ||
        (IsArrowLikeShape(s) && cursorStyle == 2)) {
        return 1.0f;
    }
    if (IsResizeShape(s) || IsPanShape(s) || s == kShapeMoveAll || s == kShapeUpArrow ||
        s == kShapeColResize || s == kShapeRowResize || s == kShapeCell ||
        s == kShapeAppStarting || s == kShapeHelp || s == kShapePin ||
        s == kShapePerson || s == kShapeCopy || s == kShapeAlias) {
        return 0.50f;
    }
    return 0.0f;
}

inline void StorePremulBGRA(uint8_t* dst, float r, float g, float b, float a) noexcept {
    uint8_t a8 = static_cast<uint8_t>(Saturate(a) * 255.0f + 0.5f);
    if (a8 == 0) {
        dst[0] = dst[1] = dst[2] = dst[3] = 0;
        return;
    }
    uint8_t b8 = static_cast<uint8_t>(Saturate(b) * 255.0f + 0.5f);
    uint8_t g8 = static_cast<uint8_t>(Saturate(g) * 255.0f + 0.5f);
    uint8_t r8 = static_cast<uint8_t>(Saturate(r) * 255.0f + 0.5f);
    dst[0] = b8 < a8 ? b8 : a8;
    dst[1] = g8 < a8 ? g8 : a8;
    dst[2] = r8 < a8 ? r8 : a8;
    dst[3] = a8;
}

inline void BlendOverPremulBGRA(uint8_t* dst, float sr, float sg, float sb, float sa) noexcept {
    if (sa <= 0.0005f) return;
    const float invA = 1.0f - sa;
    const float db = static_cast<float>(dst[0]) * (1.0f / 255.0f);
    const float dg = static_cast<float>(dst[1]) * (1.0f / 255.0f);
    const float dr = static_cast<float>(dst[2]) * (1.0f / 255.0f);
    const float da = static_cast<float>(dst[3]) * (1.0f / 255.0f);

    const float outA = Saturate(sa + da * invA);
    const float outR = std::clamp(sr + dr * invA, 0.0f, outA);
    const float outG = std::clamp(sg + dg * invA, 0.0f, outA);
    const float outB = std::clamp(sb + db * invA, 0.0f, outA);
    StorePremulBGRA(dst, outR, outG, outB, outA);
}

} // namespace

const ThemeColors& SdfRasterizer::ResolveThemeCached(const AppConfig& cfg) {
    if (!hasCachedTheme_ || !cachedThemeKey_.Matches(cfg)) {
        cachedThemeKey_.preset = cfg.preset;
        cachedThemeKey_.trailStyle = cfg.trailStyle;
        cachedThemeKey_.arrowOpacity = cfg.arrowOpacity;
        cachedThemeKey_.glowStrength = cfg.glowStrength;
        cachedThemeKey_.customColorHex = cfg.customColorHex;
        cachedThemeKey_.customAccentHex = cfg.customAccentHex;
        cachedThemeKey_.customTrailHex = cfg.customTrailHex;
        cachedTheme_ = cfg.ResolveTheme();
        hasCachedTheme_ = true;
    }
    return cachedTheme_;
}

void SdfRasterizer::RenderToBuffer(
    const RasterTarget& target,
    const MotionSnapshot& snap,
    const AppConfig& cfg,
    bool showArrow,
    GpuTiles* gpu) {

    lastGpuTiles_ = lastCpuTiles_ = 0;

    if (!target.bgra || target.width <= 0 || target.height <= 0 || target.strideBytes < target.width * 4) {
        return;
    }

    const int rx0 = (target.clipW > 0 && target.clipH > 0) ? std::clamp(target.clipX, 0, target.width) : 0;
    const int ry0 = (target.clipW > 0 && target.clipH > 0) ? std::clamp(target.clipY, 0, target.height) : 0;
    const int rx1 = (target.clipW > 0 && target.clipH > 0) ? std::clamp(target.clipX + target.clipW, rx0, target.width) : target.width;
    const int ry1 = (target.clipW > 0 && target.clipH > 0) ? std::clamp(target.clipY + target.clipH, ry0, target.height) : target.height;
    const int rw = rx1 - rx0;
    const int rh = ry1 - ry0;
    if (rw <= 0 || rh <= 0) return;

    if (target.clearBeforeDraw) {
        const size_t rowBytes = static_cast<size_t>(rw) * 4u;
        for (int y = ry0; y < ry1; ++y) {
            std::memset(target.bgra + static_cast<size_t>(y) * target.strideBytes + static_cast<size_t>(rx0) * 4u, 0, rowBytes);
        }
    }

    const float masterOpacity = Saturate(snap.masterOpacity);
    if (masterOpacity <= 0.002f) {
        return;
    }

    const ThemeColors& theme = ResolveThemeCached(cfg);
    const Vec3 arrowFillRGB{ theme.arrowFill.r, theme.arrowFill.g, theme.arrowFill.b };
    const float arrowFillA = theme.arrowFill.a;
    const Vec3 arrowRimRGB{ theme.arrowRim.r, theme.arrowRim.g, theme.arrowRim.b };
    const float arrowRimA = theme.arrowRim.a;
    const Vec3 arrowShadowRGB{ theme.arrowShadow.r, theme.arrowShadow.g, theme.arrowShadow.b };
    const float arrowShadowA = theme.arrowShadow.a;
    const Vec3 trailCoreRGB{ theme.trailCore.r, theme.trailCore.g, theme.trailCore.b };
    const Vec3 trailEdgeRGB{ theme.trailEdge.r, theme.trailEdge.g, theme.trailEdge.b };
    const float trailEdgeA = theme.trailEdge.a;

    const float originX = target.originX;
    const float originY = target.originY;
    const Vec2 head{ snap.headX - originX, snap.headY - originY };
    const float morph = Saturate(snap.morph);
    const float angle = snap.arrowAngle;
    const float ca = std::cos(angle);
    const float sa = std::sin(angle);
    const Vec2 fwd{ ca, sa };

    const float dpi = snap.dpiScale;
    const float cursorSize = cfg.arrowSize * dpi * snap.clickScale;

    float widthMult = 1.0f;
    if (cfg.trailStyle == TrailStyle::Minimal) widthMult = 0.62f;
    else if (cfg.trailStyle == TrailStyle::Neon) widthMult = 1.08f;
    else if (cfg.trailStyle == TrailStyle::Beads) widthMult = 0.92f;
    else if (cfg.trailStyle == TrailStyle::Fluid) widthMult = 1.12f;
    const float rHead = (cfg.trailWidth * 0.5f * widthMult) * dpi;

    const float range = std::max(1.0f, cfg.morphFullSpeed - cfg.morphStartSpeed);
    const float heatRaw = std::clamp((snap.speedDip - cfg.morphStartSpeed) / (2.0f * range), 0.0f, 1.0f);
    const float heat = cfg.speedColors ? (heatRaw * heatRaw * (3.0f - 2.0f * heatRaw)) : 0.0f;

    const float peakOpacity = std::clamp(cfg.trailOpacity * theme.trailAlphaScale, 0.04f, 0.98f);
    const float trailPeakOpacity = Lerp(peakOpacity, 1.0f, 0.82f * heat);
    const float glowBoost = theme.glowBoost;

    const int trailCount = static_cast<int>(std::min(snap.trail.size(), MotionEngine::kMaxShaderTrailPoints));
    const int prevShape = snap.prevShape;
    const int currShape = snap.currShape;
    const float shapeBlend = Saturate(snap.shapeBlend);
    const float curveSpin = snap.curveSpin;
    const int cursorStyle = static_cast<int>(cfg.cursorStyle);
    const int trailStyle = static_cast<int>(cfg.trailStyle);
    const float timeSec = snap.timeSec;
    const bool growMode = (cfg.morphAnimation == MorphAnimStyle::Grow);

    const float arrowCenterStyle = (cursorStyle >= 2) ? 0.0f : 1.0f;
    const float prevIsArrow = IsArrowLikeShape(prevShape) ? arrowCenterStyle : 0.0f;
    const float currIsArrow = IsArrowLikeShape(currShape) ? arrowCenterStyle : 0.0f;
    const float arrowFactor = Lerp(prevIsArrow, currIsArrow, shapeBlend);
    const float textFactor = Lerp(
        (prevShape == kShapeIBeam || prevShape == kShapeVertText) ? 1.0f : 0.0f,
        (currShape == kShapeIBeam || currShape == kShapeVertText) ? 1.0f : 0.0f,
        shapeBlend);

    const float maxCursorR = cursorSize * 1.55f + 10.0f * dpi;
    const float maxCursorRSq = maxCursorR * maxCursorR;
    const float cursorPresenceBase = 1.0f - SmoothStep(0.08f, 0.85f + 0.14f * textFactor, morph);
    const float rimPresenceBase    = 1.0f - SmoothStep(0.04f, 0.62f + 0.32f * textFactor, morph);
    const Vec2 shadowOff{ 0.0f, 1.35f * dpi };

    const float aaTrail = std::max(0.85f, 0.95f * dpi);
    const float glowScale = (trailStyle == 1) ? 2.15f : ((trailStyle == 4) ? 2.35f : ((trailStyle == 3) ? 0.85f : 1.35f));
    const float glowRadius = std::max(3.6f * dpi, rHead * glowScale);
    const float invGlowHalf = 1.0f / std::max(glowRadius * (trailStyle == 2 ? 0.52f : 0.48f), 1.0f);

    float slashX = 0.0f, slashY = 0.0f, slashZ = 0.0f;
    if (cfg.slashEffect && snap.slash > 0.0f && trailCount >= 2) {
        const float dx = snap.trail[0].x - snap.trail[1].x;
        const float dy = snap.trail[0].y - snap.trail[1].y;
        const float len = std::sqrt(dx * dx + dy * dy);
        if (len > 0.001f) {
            slashX = dx / len;
            slashY = dy / len;
            slashZ = snap.slash;
        }
    }

    float headInset = showArrow
        ? (1.0f - SmoothStep(0.24f, 0.86f, morph)) * (cursorSize * 0.40f) * arrowFactor
        : 0.0f;
    if (trailCount >= 2 && headInset > 0.01f) {
        float dx = snap.trail[0].x - snap.trail[trailCount - 1].x;
        float dy = snap.trail[0].y - snap.trail[trailCount - 1].y;
        float totalChord = std::sqrt(dx * dx + dy * dy);
        headInset = std::min(headInset, totalChord * 0.38f);
    }
    const float headRadScale = showArrow
        ? Lerp(0.58f, 1.0f, SmoothStep(0.10f, 0.65f, morph))
        : 1.0f;

    // 16x16 tile grid over [rx0..rx1, ry0..ry1]
    const int tilesX = (rw + 15) >> 4;
    const int tilesY = (rh + 15) >> 4;
    const size_t tileTotal = static_cast<size_t>(tilesX) * static_cast<size_t>(tilesY);
    tiles_.assign(tileTotal, TileCell{});

    auto markRectFlag = [&](float x0, float y0, float x1, float y1, uint8_t flag) {
        int tx0 = std::clamp((static_cast<int>(std::floor(x0)) - rx0) >> 4, 0, tilesX - 1);
        int ty0 = std::clamp((static_cast<int>(std::floor(y0)) - ry0) >> 4, 0, tilesY - 1);
        int tx1 = std::clamp((static_cast<int>(std::ceil(x1)) - rx0) >> 4, 0, tilesX - 1);
        int ty1 = std::clamp((static_cast<int>(std::ceil(y1)) - ry0) >> 4, 0, tilesY - 1);
        if (x1 < static_cast<float>(rx0) || x0 >= static_cast<float>(rx1) ||
            y1 < static_cast<float>(ry0) || y0 >= static_cast<float>(ry1)) {
            return;
        }
        for (int ty = ty0; ty <= ty1; ++ty) {
            TileCell* row = tiles_.data() + static_cast<size_t>(ty) * tilesX;
            for (int tx = tx0; tx <= tx1; ++tx) {
                row[tx].flags |= flag;
            }
        }
    };

    auto markRectSeg = [&](float x0, float y0, float x1, float y1, int idx) {
        if (x1 < static_cast<float>(rx0) || x0 >= static_cast<float>(rx1) ||
            y1 < static_cast<float>(ry0) || y0 >= static_cast<float>(ry1)) {
            return;
        }
        int tx0 = std::clamp((static_cast<int>(std::floor(x0)) - rx0) >> 4, 0, tilesX - 1);
        int ty0 = std::clamp((static_cast<int>(std::floor(y0)) - ry0) >> 4, 0, tilesY - 1);
        int tx1 = std::clamp((static_cast<int>(std::ceil(x1)) - rx0) >> 4, 0, tilesX - 1);
        int ty1 = std::clamp((static_cast<int>(std::ceil(y1)) - ry0) >> 4, 0, tilesY - 1);
        const uint64_t loBit = (idx < 64) ? (1ULL << idx) : 0ULL;
        const uint64_t hiBit = (idx >= 64) ? (1ULL << (idx - 64)) : 0ULL;
        for (int ty = ty0; ty <= ty1; ++ty) {
            TileCell* row = tiles_.data() + static_cast<size_t>(ty) * tilesX;
            for (int tx = tx0; tx <= tx1; ++tx) {
                row[tx].segLo |= loBit;
                row[tx].segHi |= hiBit;
                row[tx].flags |= kTileTrail;
            }
        }
    };

    // 1. Mark cursor AABB into tiles (using clickScale/shakeScale-inclusive cursorSize)
    if (showArrow) {
        markRectFlag(
            head.x - maxCursorR, head.y - maxCursorR,
            head.x + maxCursorR, head.y + maxCursorR,
            kTileCursor);
    }

    // 2. Mark SlashLight head ellipse halo into tiles REGARDLESS of showArrow (CustomHardware/TrailOnly parity!)
    if (slashZ > 0.0f) {
        const float slashScale = std::min(rHead, 7.0f * dpi);
        const float slashR = 2.80f * slashScale + 2.0f;
        markRectFlag(
            head.x - slashR, head.y - slashR,
            head.x + slashR, head.y + slashR,
            kTileSlashHead);
    }

    // 3. Mark click ripple into tiles
    const float clickPulse = snap.clickPulse;
    const bool hasClick = (clickPulse > 0.001f && clickPulse < 0.999f);
    const Vec2 clickPos{ snap.clickX - originX, snap.clickY - originY };
    float clickRingR = 0.0f;
    float clickBaseA = 0.0f;
    if (hasClick) {
        const float invP = 1.0f - clickPulse;
        const float ease = 1.0f - invP * invP * invP;
        clickRingR = Lerp(cursorSize * 0.22f, cursorSize * 1.15f, ease);
        clickBaseA = invP * invP * 0.34f;
        const float cPad = clickRingR + 1.65f * dpi + 2.0f;
        markRectFlag(clickPos.x - cPad, clickPos.y - cPad, clickPos.x + cPad, clickPos.y + cPad, kTileClick);
    }

    // 4. Precompute trail segments / beads and bin into 16x16 tiles
    const bool hasTrail = (trailCount >= 2);
    int itemCount = 0;
    const float fluidPad = (trailStyle == 4) ? (rHead * 0.45f) : 0.0f;
    float invSeg = 1.0f;

    if (hasTrail) {
        if (trailStyle == 2) {
            // Beads mode
            itemCount = trailCount;
            for (int i = 0; i < itemCount; ++i) {
                const auto& nd = snap.trail[static_cast<size_t>(i)];
                PreparedSeg& ps = segs_[i];
                ps.ax = nd.x - originX;
                ps.ay = nd.y - originY;
                ps.ar = nd.radius;
                ps.aa = nd.alpha;

                const float maxR = ps.ar * 1.05f + glowRadius + aaTrail;
                float x0 = ps.ax - maxR, y0 = ps.ay - maxR;
                float x1 = ps.ax + maxR, y1 = ps.ay + maxR;

                if (slashZ > 0.0f && i + 1 < itemCount) {
                    const auto& nextNd = snap.trail[static_cast<size_t>(i + 1)];
                    ps.bx = nextNd.x - originX;
                    ps.by = nextNd.y - originY;
                    ps.bax = ps.bx - ps.ax;
                    ps.bay = ps.by - ps.ay;
                    ps.invBaLenSq = 1.0f / std::max(ps.bax * ps.bax + ps.bay * ps.bay, 1e-6f);
                    const float bPad = std::max(0.42f * dpi, ps.ar * 0.65f * Lerp(0.32f, 0.97f, slashZ)) + 1.5f;
                    x0 = std::min(x0, std::min(ps.ax, ps.bx) - bPad);
                    y0 = std::min(y0, std::min(ps.ay, ps.by) - bPad);
                    x1 = std::max(x1, std::max(ps.ax, ps.bx) + bPad);
                    y1 = std::max(y1, std::max(ps.ay, ps.by) + bPad);
                }
                ps.minX = x0; ps.minY = y0; ps.maxX = x1; ps.maxY = y1;
                markRectSeg(x0, y0, x1, y1, i);
            }
        } else {
            // Ribbon styles: Comet(0), Neon(1), Minimal(3), Fluid(4)
            itemCount = std::min(trailCount - 1, 127);
            invSeg = 1.0f / std::max(static_cast<float>(itemCount), 1.0f);
            for (int i = 0; i < itemCount; ++i) {
                const auto& a = snap.trail[static_cast<size_t>(i)];
                const auto& b = snap.trail[static_cast<size_t>(i + 1)];
                PreparedSeg& ps = segs_[i];
                ps.ax = a.x - originX; ps.ay = a.y - originY; ps.ar = a.radius; ps.aa = a.alpha;
                ps.bx = b.x - originX; ps.by = b.y - originY; ps.br = b.radius; ps.ba = b.alpha;

                // Match shaders.h headInset adjustment on segment 0's local copy ONLY (never mutates trail[1]!)
                if (i == 0) {
                    if (growMode) {
                        ps.ar *= headRadScale;
                        if (headInset > 0.01f) {
                            float s0x = ps.bx - ps.ax;
                            float s0y = ps.by - ps.ay;
                            float s0Len = std::sqrt(s0x * s0x + s0y * s0y);
                            if (s0Len > 1e-4f) {
                                float tdx = s0x / s0Len;
                                float tdy = s0y / s0Len;
                                float bodyOverlap = Saturate(tdx * (-fwd.x) + tdy * (-fwd.y));
                                float effectiveInset = std::min(headInset * bodyOverlap, s0Len * 0.85f);
                                ps.ax += tdx * effectiveInset;
                                ps.ay += tdy * effectiveInset;
                            }
                        }
                    } else if (headInset > 0.01f) {
                        ps.ax -= fwd.x * headInset;
                        ps.ay -= fwd.y * headInset;
                        ps.ar *= headRadScale;
                        if (itemCount > 1) {
                            ps.bx -= fwd.x * (headInset * 0.35f);
                            ps.by -= fwd.y * (headInset * 0.35f);
                        }
                    }
                }

                ps.bax = ps.bx - ps.ax;
                ps.bay = ps.by - ps.ay;
                ps.invBaLenSq = 1.0f / std::max(ps.bax * ps.bax + ps.bay * ps.bay, 1e-5f);

                const float maxR = std::max(ps.ar, ps.br) + glowRadius + aaTrail + fluidPad;
                ps.minX = std::min(ps.ax, ps.bx) - maxR;
                ps.minY = std::min(ps.ay, ps.by) - maxR;
                ps.maxX = std::max(ps.ax, ps.bx) + maxR;
                ps.maxY = std::max(ps.ay, ps.by) + maxR;
                markRectSeg(ps.minX, ps.minY, ps.maxX, ps.maxY, i);
            }
        }
    }

    // Live overlays are cleared and fully owned. Do not overwrite unshaded
    // pixels in a composite target (e.g. a clipped verification sheet).
    constexpr size_t kHybridMinTiles = 48;
    size_t cpuPrefix = 0;
    std::span<const TileWork> submitted;
    if (gpu && cfg.gpuAcceleration && target.clearBeforeDraw && rw == target.width && rh == target.height &&
        (!cfg.cpuRendering || tileTotal >= kHybridMinTiles)) {
        work_.clear();
        for (int ty = 0; ty < tilesY; ++ty) {
            for (int tx = 0; tx < tilesX; ++tx) {
                const auto& cell = tiles_[size_t(ty) * tilesX + tx];
                if (!cell.flags) continue;
                // Limit shader loops to this cell's segment range. Keep global
                // indices so taper, fluid phase and head fusion stay continuous.
                int first = 0, end = 0;
                if (cell.flags & kTileTrail) {
                    first = cell.segLo ? std::countr_zero(cell.segLo) : 64 + std::countr_zero(cell.segHi);
                    end = cell.segHi ? 128 - std::countl_zero(cell.segHi) : 64 - std::countl_zero(cell.segLo);
                }
                work_.push_back({uint32_t(tx * 16), uint32_t(ty * 16), uint32_t(first), uint32_t(end)});
            }
        }
        if (!work_.empty() && work_.size() <= GpuTiles::kMaxTiles &&
            (!cfg.cpuRendering || work_.size() >= kHybridMinTiles)) {
            TileFrame frame{};
            frame.trailBounds = {0, 0, float(rw), float(rh)};
            frame.head = {head.x, head.y, morph, angle};
            frame.geometry = {cfg.arrowSize * dpi, rHead, dpi, showArrow ? 1.f : 0.f};
            frame.click = {snap.clickScale, clickPulse, clickPos.x, clickPos.y};
            frame.style = {peakOpacity, glowBoost, float(trailCount), masterOpacity};
            frame.shape = {float(prevShape), float(currShape), shapeBlend, curveSpin};
            frame.variant = {float(cursorStyle), float(trailStyle), timeSec, heat};
            frame.fill = theme.arrowFill;
            frame.rim = theme.arrowRim;
            frame.shadow = theme.arrowShadow;
            frame.core = theme.trailCore;
            frame.edge = theme.trailEdge;
            frame.slash = {slashX, slashY, slashZ, 0};
            frame.animation.x = growMode ? 0.f : 1.f;
            for (int i = 0; i < trailCount; ++i) {
                const auto& n = snap.trail[i];
                frame.nodes[i] = {n.x - originX, n.y - originY, n.radius, n.alpha};
            }
            cpuPrefix = cfg.cpuRendering ? 4u : 0u;
            auto batch = std::span<const TileWork>(work_).subspan(cpuPrefix);
            if (gpu->Submit(frame, batch)) submitted = batch;
        }
    }

    // Precompute per-frame rim & halo constants
    const float aaCursor = std::max(0.62f, 0.70f * dpi);
    const float slenderFactor = Lerp(ShapeSlenderWeight(prevShape, cursorStyle), ShapeSlenderWeight(currShape, cursorStyle), shapeBlend);
    const float highContrastBoost = SmoothStep(0.92f, 0.98f, arrowRimA);
    const float rimWidth = (Lerp(1.02f, 0.92f, slenderFactor) + 0.14f * highContrastBoost * (1.0f - 0.65f * slenderFactor)) * dpi;
    const float outerExtend = (0.52f * slenderFactor + 0.24f * highContrastBoost) * dpi;
    const float haloBoost = (trailStyle == 1 || trailStyle == 4) ? (0.60f + glowBoost * 0.95f) : (0.38f + glowBoost * 0.85f);
    const float haloAlphaScale = trailEdgeA * haloBoost + 0.32f * heat;
    const float shadowBlur = 3.1f * dpi;
    const float invShadowHalf = 1.0f / std::max(shadowBlur * 0.55f, 1.0f);
    const float auraR = 5.5f * dpi;
    const float invAuraHalf = 1.0f / std::max(auraR * 0.45f, 1.0f);
    const float sminJoinK = std::sin(morph * kPi) * rHead * 0.38f;
    const float invDpiSafe = 0.14f / std::max(dpi, 0.5f);
    const float invCursorGrad = 1.0f / std::max(cursorSize * 1.1f, 1.0f);
    const float slashScaleInv = 1.0f / std::max(std::min(rHead, 7.0f * dpi), 1e-4f);
    const Vec3 whiteHot = Lerp(trailCoreRGB, Vec3{ 1.0f, 1.0f, 1.0f }, 0.96f);
    const PrecompDart precompDart = PrecompDart::Build(cursorSize, rHead, ca, sa, morph, curveSpin, cursorStyle, growMode);
    const float shadowEvalCutoff = shadowBlur * 1.5f + 2.0f * dpi;

    // 5. Shade ONLY occupied 16x16 tiles (pixel-center sampling: x + 0.5f, y + 0.5f)
    for (int ty = 0; ty < tilesY && !lastGpuTiles_; ++ty) {
        const int py0 = ry0 + (ty << 4);
        const int py1 = std::min(py0 + 16, ry1);
        const TileCell* tileRow = tiles_.data() + static_cast<size_t>(ty) * tilesX;

        for (int tx = 0; tx < tilesX; ++tx) {
            const TileCell& cell = tileRow[tx];
            if (cell.flags == 0) continue;

            // Same ordering as work_. Keep shading while the GPU is busy,
            // then copy only the remaining cells. Never wait on a previous frame.
            if (!submitted.empty() && lastCpuTiles_ >= cpuPrefix && lastCpuTiles_ % 4 == 0) {
                const size_t done = lastCpuTiles_ - cpuPrefix;
                if (gpu->Collect(target, submitted, done, !cfg.cpuRendering && done == 0)) {
                    lastGpuTiles_ = submitted.size() - done;
                    break;
                }
            }
            ++lastCpuTiles_;

            const int px0 = rx0 + (tx << 4);
            const int px1 = std::min(px0 + 16, rx1);
            const bool tileCursor    = (cell.flags & kTileCursor) != 0;
            const bool tileTrail     = (cell.flags & kTileTrail) != 0;
            const bool tileClick     = (cell.flags & kTileClick) != 0;
            const bool tileSlashHead = (cell.flags & kTileSlashHead) != 0;

            for (int y = py0; y < py1; ++y) {
                const float py = static_cast<float>(y) + 0.5f;
                uint8_t* dstRow = target.bgra + static_cast<size_t>(y) * target.strideBytes;

                for (int x = px0; x < px1; ++x) {
                    const float px = static_cast<float>(x) + 0.5f;
                    const Vec2 pix{ px, py };
                    const Vec2 rel{ px - head.x, py - head.y };

                    float dCursor = 1e6f;
                    float dShadow = 1e6f;
                    const bool nearHead = tileCursor && (Dot(rel, rel) <= maxCursorRSq);
                    const float cursorPresence = nearHead ? cursorPresenceBase : 0.0f;
                    const float rimPresence    = nearHead ? rimPresenceBase    : 0.0f;

                    if (nearHead) {
                        dCursor = EvalUnifiedCursorSDF(
                            rel, cursorSize, rHead, ca, sa, morph,
                            prevShape, currShape, shapeBlend, curveSpin, cursorStyle, timeSec, growMode, precompDart);
                        // 1-Lipschitz SDF triangle inequality: |d(p - shadowOff) - d(p)| <= |shadowOff| = 1.35*dpi.
                        // Skip the second full SDF evaluation whenever pixel is guaranteed outside shadow blur!
                        if (cursorPresence > 0.005f && dCursor < shadowEvalCutoff) {
                            dShadow = EvalUnifiedCursorSDF(
                                rel - shadowOff, cursorSize, rHead, ca, sa, morph,
                                prevShape, currShape, shapeBlend, curveSpin, cursorStyle, timeSec, growMode, precompDart);
                        }
                    }

                    float trailCoreAlpha = 0.0f;
                    float crossTrail = 1.0f;
                    float trailGlowAlpha = 0.0f;
                    float dTrailNear = 1e6f;
                    float trailNearAlpha = 0.0f;
                    float fluidPhase = 0.0f;
                    float blade = 0.0f;

                    if (tileTrail) {
                        auto evalSegIdx = [&](int i) {
                            const PreparedSeg& ps = segs_[i];
                            if (px < ps.minX || px > ps.maxX || py < ps.minY || py > ps.maxY) return;

                            if (trailStyle == 2) {
                                // Beads mode
                                if (slashZ > 0.0f && i + 1 < itemCount) {
                                    const float pax = px - ps.ax;
                                    const float pay = py - ps.ay;
                                    const float h = Saturate((pax * ps.bax + pay * ps.bay) * ps.invBaLenSq);
                                    const float sx = pax - ps.bax * h;
                                    const float sy = pay - ps.bay * h;
                                    const float spine = std::sqrt(sx * sx + sy * sy);
                                    blade = std::max(blade, BladeCoverage(spine, ps.ar * 0.65f, ps.aa, dpi, slashZ));
                                }
                                const float beadR = ps.ar * 1.05f;
                                const float dx = px - ps.ax;
                                const float dy = py - ps.ay;
                                const float maxR = beadR + glowRadius + aaTrail;
                                if (std::abs(dx) > maxR || std::abs(dy) > maxR) return;

                                const float dist = std::sqrt(dx * dx + dy * dy);
                                const float dBead = dist - beadR;
                                crossTrail = std::min(crossTrail, dist / std::max(beadR, 0.5f));
                                const float cov = 1.0f - SmoothStep(-aaTrail * 0.5f, aaTrail * 1.1f, dBead);
                                trailCoreAlpha = std::max(trailCoreAlpha, cov * ps.aa);

                                if (dBead < glowRadius) {
                                    const float gExp = (dBead <= 0.0f) ? 1.0f : std::exp(-dBead * invGlowHalf);
                                    const float gCov = gExp * (1.0f - SmoothStep(0.0f, glowRadius, dBead));
                                    trailGlowAlpha = std::max(trailGlowAlpha, gCov * ps.aa);
                                }
                                if (i < 3 && dBead < dTrailNear) {
                                    dTrailNear = dBead;
                                    trailNearAlpha = ps.aa;
                                }
                            } else {
                                // Ribbon styles
                                const float pax = px - ps.ax;
                                const float pay = py - ps.ay;
                                const float h = Saturate((pax * ps.bax + pay * ps.bay) * ps.invBaLenSq);
                                float rSeg = Lerp(ps.ar, ps.br, h);
                                const float aSeg = Lerp(ps.aa, ps.ba, h);
                                const float perpx = pax - ps.bax * h;
                                const float perpy = pay - ps.bay * h;
                                const float dRaw = std::sqrt(perpx * perpx + perpy * perpy);

                                if (slashZ > 0.0f) {
                                    blade = std::max(blade, BladeCoverage(dRaw, rSeg, aSeg, dpi, slashZ));
                                }
                                if (trailStyle == 4) {
                                    const float sArc = (static_cast<float>(i) + h) * invSeg;
                                    const float wave = std::sin(sArc * 16.0f - timeSec * 7.5f + dRaw * invDpiSafe);
                                    rSeg *= (1.0f + 0.24f * wave * (1.0f - sArc * 0.35f));
                                    const float candidateCov = (1.0f - SmoothStep(-aaTrail * 0.55f, aaTrail * 0.95f, dRaw - rSeg)) * aSeg;
                                    if (candidateCov >= trailCoreAlpha) {
                                        fluidPhase = sArc * 5.2f - timeSec * 2.8f + wave * 0.65f;
                                    }
                                }

                                const float dSeg = dRaw - rSeg;
                                crossTrail = std::min(crossTrail, dRaw / std::max(rSeg, 0.5f));
                                const float cov = 1.0f - SmoothStep(-aaTrail * 0.55f, aaTrail * 0.95f, dSeg);
                                trailCoreAlpha = std::max(trailCoreAlpha, cov * aSeg);

                                if (dSeg < glowRadius) {
                                    const float gExp = (dSeg <= 0.0f) ? 1.0f : std::exp(-dSeg * invGlowHalf);
                                    const float gCov = gExp * (1.0f - SmoothStep(0.0f, glowRadius, dSeg));
                                    trailGlowAlpha = std::max(trailGlowAlpha, gCov * aSeg);
                                }
                                if (i < 5 && dSeg < dTrailNear) {
                                    dTrailNear = dSeg;
                                    trailNearAlpha = aSeg;
                                }
                            }
                        };

                        uint64_t lo = cell.segLo;
                        while (lo) {
                            const int idx = std::countr_zero(lo);
                            lo &= (lo - 1u);
                            evalSegIdx(idx);
                        }
                        uint64_t hi = cell.segHi;
                        while (hi) {
                            const int idx = 64 + std::countr_zero(hi);
                            hi &= (hi - 1u);
                            evalSegIdx(idx);
                        }
                    }

                    // Unified single-pass composition
                    float dFused = dCursor;
                    if (nearHead && trailStyle != 2 && trailNearAlpha > 0.0f) {
                        const float joined = SMin(dCursor, dTrailNear, sminJoinK);
                        const float joinWeight = SmoothStep(0.0f, 0.65f, trailNearAlpha) * (1.0f - textFactor) * cursorPresence;
                        dFused = Lerp(dCursor, joined, joinWeight);
                    }

                    const float cursorCov = nearHead
                        ? (1.0f - SmoothStep(-aaCursor * 0.45f, aaCursor * 0.85f, dFused))
                        : 0.0f;
                    const float cursorBodyA = cursorCov * Lerp(trailPeakOpacity, arrowFillA, cursorPresence);
                    const float trailBodyA = trailCoreAlpha * trailPeakOpacity;
                    const float bodyA = Saturate(std::max(trailBodyA, cursorBodyA));

                    Vec3 outRGB{ 0.0f, 0.0f, 0.0f };
                    float outA = 0.0f;

                    Vec3 dynamicTrailCore = trailCoreRGB;
                    Vec3 dynamicTrailEdge = trailEdgeRGB;
                    if (trailStyle == 4 && (trailGlowAlpha > 0.0005f || trailCoreAlpha > 0.0005f)) {
                        Vec3 irid{
                            0.56f + 0.44f * std::cos(fluidPhase),
                            0.56f + 0.44f * std::cos(fluidPhase + 2.094f),
                            0.56f + 0.44f * std::cos(fluidPhase + 4.188f)
                        };
                        dynamicTrailCore = Lerp(trailCoreRGB, irid, 0.78f);
                        dynamicTrailEdge = Lerp(trailEdgeRGB, Saturate(irid * 1.15f), 0.85f);
                    }

                    if (heat > 0.0f && (trailGlowAlpha > 0.0005f || trailCoreAlpha > 0.0005f)) {
                        const float profile = 1.0f - SmoothStep(0.15f * heat, 0.32f + 0.68f * heat, crossTrail);
                        const Vec3 shoulders = Lerp(dynamicTrailCore, dynamicTrailEdge, 0.32f * heat);
                        dynamicTrailCore = Lerp(shoulders, whiteHot, heat * profile);
                        dynamicTrailEdge = Lerp(dynamicTrailEdge, arrowShadowRGB, heat * 0.52f);
                    }

                    // Layer A: Trail outer halo
                    const float trailHaloA = Saturate(trailGlowAlpha * haloAlphaScale);
                    if (trailHaloA > 0.0005f) {
                        outRGB = dynamicTrailEdge * trailHaloA;
                        outA = trailHaloA;
                    }

                    // Layer B: Soft drop shadow + micro-aura under resting cursor
                    if (nearHead && cursorPresence > 0.005f) {
                        if (dShadow < shadowBlur * 1.5f) {
                            const float shPos = dShadow + 0.35f * dpi;
                            const float shExp = (shPos <= 0.0f) ? 1.0f : std::exp(-shPos * invShadowHalf);
                            const float shadowCov = shExp * (1.0f - SmoothStep(-0.5f * dpi, shadowBlur * 1.5f, dShadow));
                            const float sA = shadowCov * arrowShadowA * cursorPresence;
                            if (sA > 0.0005f) {
                                const float invS = 1.0f - sA;
                                outRGB = arrowShadowRGB * sA + outRGB * invS;
                                outA = sA + outA * invS;
                            }
                        }

                        const float auraFade = cursorPresence * (0.22f + glowBoost * 0.85f);
                        if (auraFade > 0.01f && dFused < auraR) {
                            const float aExp = (dFused <= 0.0f) ? 1.0f : std::exp(-dFused * invAuraHalf);
                            const float auraCov = aExp * (1.0f - SmoothStep(0.0f, auraR, dFused));
                            const float aA = auraCov * trailEdgeA * auraFade * 0.42f;
                            if (aA > 0.0005f) {
                                const float invAu = 1.0f - aA;
                                outRGB = trailEdgeRGB * aA + outRGB * invAu;
                                outA = aA + outA * invAu;
                            }
                        }
                    }

                    // Layer C: Unified body
                    if (bodyA > 0.0005f) {
                        const float gradT = Saturate((rel.y + cursorSize * 0.35f) * invCursorGrad);
                        const Vec3 restGradRGB = Saturate(Lerp(arrowFillRGB * 1.04f, arrowFillRGB * 0.91f, gradT));
                        const float colorMix = Saturate(cursorCov * cursorPresence);
                        const Vec3 bodyRGB = Lerp(dynamicTrailCore, restGradRGB, colorMix);
                        const float invB = 1.0f - bodyA;
                        outRGB = bodyRGB * bodyA + outRGB * invB;
                        outA = bodyA + outA * invB;
                    }

                    // SlashLight
                    if (slashZ > 0.0f && (blade > 0.0f || tileSlashHead)) {
                        float highlight = 0.0f;
                        float glow = 0.0f;
                        if (tileSlashHead) {
                            const float along = rel.x * slashX + rel.y * slashY;
                            const float across = rel.x * (-slashY) + rel.y * slashX;
                            const float qx = (along / (along < 0.0f ? 1.85f : 0.84f)) * slashScaleInv;
                            const float qy = (across / 0.63f) * slashScaleInv;
                            const float d2 = qx * qx + qy * qy;
                            if (d2 < 2.2f) {
                                highlight = 1.0f - SmoothStep(0.0f, 1.0f, d2);
                                glow = 1.0f - SmoothStep(0.0f, 2.2f, d2);
                            }
                        }
                        const float core = std::max(blade, highlight);
                        const float la = (0.86f * core + 0.14f * glow) * slashZ;
                        if (la > 0.0005f) {
                            const Vec3 lrgb = Lerp(trailCoreRGB, Vec3{ 1.0f, 1.0f, 1.0f }, 0.30f + 0.65f * core);
                            const float invL = 1.0f - la;
                            outRGB = lrgb * la + outRGB * invL;
                            outA = la + outA * invL;
                        }
                    }

                    // Layer D: Contrast rim
                    if (nearHead && rimPresence > 0.005f) {
                        if (dCursor > -rimWidth - aaCursor && dCursor < aaCursor * 0.72f + outerExtend) {
                            const float rimMask = SmoothStep(-rimWidth - aaCursor, -rimWidth * 0.25f, dCursor) *
                                                  (1.0f - SmoothStep(-aaCursor * 0.25f, aaCursor * 0.72f + outerExtend, dCursor));
                            const float rimA = rimMask * arrowRimA * rimPresence;
                            if (rimA > 0.0005f) {
                                const float invR = 1.0f - rimA;
                                outRGB = arrowRimRGB * rimA + outRGB * invR;
                                outA = rimA + outA * invR;
                            }
                        }
                    }

                    // Layer E: Tactile click ripple
                    if (tileClick) {
                        const float ringDist = std::abs(Length(pix - clickPos) - clickRingR) - (0.75f * dpi);
                        if (ringDist < 0.9f * dpi) {
                            const float ringCov = 1.0f - SmoothStep(-0.6f * dpi, 0.9f * dpi, ringDist);
                            const float ringA = ringCov * clickBaseA;
                            if (ringA > 0.0005f) {
                                const float invC = 1.0f - ringA;
                                outRGB = trailCoreRGB * ringA + outRGB * invC;
                                outA = ringA + outA * invC;
                            }
                        }
                    }

                    if (outA > 0.0005f) {
                        const float finalA = Saturate(outA * masterOpacity);
                        const float finalR = std::clamp(outRGB.x * masterOpacity, 0.0f, finalA);
                        const float finalG = std::clamp(outRGB.y * masterOpacity, 0.0f, finalA);
                        const float finalB = std::clamp(outRGB.z * masterOpacity, 0.0f, finalA);
                        StorePremulBGRA(dstRow + static_cast<size_t>(x) * 4u, finalR, finalG, finalB, finalA);
                    }
                }
            }
        }
    }

    // 6. Independent Sparks pass (each spark shades only its tiny oriented bounding box with src-over premul)
    if (!snap.sparks.empty()) {
        const Vec3 sparkTint = Lerp(trailEdgeRGB, trailCoreRGB, 0.48f);
        const size_t sparkCount = std::min(snap.sparks.size(), MotionEngine::kMaxSparks);
        for (size_t i = 0; i < sparkCount; ++i) {
            const auto& sp = snap.sparks[i];
            if (sp.alpha <= 0.001f) continue;

            const float sx = sp.x - originX;
            const float sy = sp.y - originY;
            const float halfLen = std::max(std::sqrt(sp.dx * sp.dx + sp.dy * sp.dy), 0.001f);
            const float ax = sp.dx / halfLen;
            const float ay = sp.dy / halfLen;
            const float pxAxis = -ay;
            const float pyAxis = ax;

            const float rad = sp.radius;
            const float extX = halfLen + 3.0f * rad + 1.0f;
            const float extY = 3.0f * rad + 1.0f;
            const float hw = std::abs(ax) * extX + std::abs(pxAxis) * extY + 1.0f;
            const float hh = std::abs(ay) * extX + std::abs(pyAxis) * extY + 1.0f;

            const int x0 = std::max(rx0, static_cast<int>(std::floor(sx - hw)));
            const int y0 = std::max(ry0, static_cast<int>(std::floor(sy - hh)));
            const int x1 = std::min(rx1, static_cast<int>(std::ceil(sx + hw)));
            const int y1 = std::min(ry1, static_cast<int>(std::ceil(sy + hh)));
            if (x0 >= x1 || y0 >= y1) continue;

            const float invAxisX = 1.0f / (halfLen + rad);
            const float invAxisY = 1.0f / (rad + 0.45f);
            const float invHaloX = 1.0f / (halfLen + 2.7f * rad);
            const float invHaloY = 1.0f / (2.7f * rad + 0.45f);
            const float spBright = sp.alpha * masterOpacity;

            for (int y = y0; y < y1; ++y) {
                const float dy = (static_cast<float>(y) + 0.5f) - sy;
                uint8_t* dstRow = target.bgra + static_cast<size_t>(y) * target.strideBytes;
                for (int x = x0; x < x1; ++x) {
                    const float dx = (static_cast<float>(x) + 0.5f) - sx;
                    float qx = dx * ax + dy * ay;
                    const float qy = dx * pxAxis + dy * pyAxis;
                    qx += 0.18f * halfLen;
                    qx *= (qx < 0.0f ? 1.08f : 0.94f);

                    const float hx = qx * invHaloX;
                    const float hy = qy * invHaloY;
                    const float h2 = hx * hx + hy * hy;
                    if (h2 >= 1.0f) continue;

                    const float cx = qx * invAxisX;
                    const float cy = qy * invAxisY;
                    const float c2 = cx * cx + cy * cy;
                    const float core = (c2 < 1.0f) ? (1.0f - SmoothStep(0.0f, 1.0f, c2)) : 0.0f;
                    const float halo = 1.0f - SmoothStep(0.0f, 1.0f, h2);
                    const float alpha = (0.74f * core + 0.26f * halo) * spBright;
                    if (alpha <= 0.0005f) continue;

                    const Vec3 rgb = Lerp(sparkTint, Vec3{ 1.0f, 1.0f, 1.0f }, 0.28f + 0.65f * core);
                    BlendOverPremulBGRA(dstRow + static_cast<size_t>(x) * 4u, rgb.x * alpha, rgb.y * alpha, rgb.z * alpha, alpha);
                }
            }
        }
    }
}

} // namespace fc
