#pragma once

#include <string>

namespace fc {

// Split into string literals to stay below MSVC's 16 KB single-literal limit.
inline constexpr const char* kFluidCursorHLSL_Part1 = R"HLSL(
cbuffer FrameCB : register(b0)
{
    float4 viewportOriginSize; // xy = monitor origin (virtual px), zw = monitor size (px)
    float4 quadCorners01;      // xy = OBB/AABB corner 0 (local px), zw = corner 1 (local px)
    float4 quadCorners23;      // xy = OBB/AABB corner 2 (local px), zw = corner 3 (local px)
    float4 trailBounds;        // xy = trail min local px, zw = trail max local px
    float4 headState;          // xy = head local px, z = velocity morph [0..1], w = arrowAngle (rad)
    float4 geomParams;         // x = cursorSizePx, y = trailHeadRadiusPx, z = dpiScale, w = showCursor (0 or 1)
    float4 clickState;         // x = clickScale, y = clickPulse [0..1], zw = clickPos local px
    float4 styleParams;        // x = trailPeakOpacity, y = glowBoost, z = trailCount, w = masterOpacity [0..1]
    float4 shapeState;         // x = prevShape, y = currShape, z = shapeBlend [0..1], w = curveSpin [-1..1]
    float4 variantParams;      // x = cursorStyle (0..3), y = trailStyle (0..4), z = timeSec, w = speed heat [0..1]

    float4 arrowFillColor;     // rgba
    float4 arrowRimColor;      // rgba
    float4 arrowShadowColor;   // rgba
    float4 trailCoreColor;     // rgba
    float4 trailEdgeColor;     // rgba
    float4 slashParams;        // xy = unit tangent, z = blade intensity
    float4 morphAnimParams;    // x = morphAnimation (0=Grow, 1=Spin), yzw = reserved

    float4 trailNodes[128];    // xy = local px, z = radius px, w = normalized alpha [0..1]
#ifndef FC_COMPUTE
    float4 sparkSegments[32];  // xy = center, zw = half-length vector
    float4 sparkStyles[32];    // x = radius, y = fading brightness
#endif
};

static const float PI = 3.14159265359;

static const int SHAPE_ARROW       = 0;
static const int SHAPE_HAND        = 1;
static const int SHAPE_IBEAM       = 2;
static const int SHAPE_RESIZE_H    = 3;
static const int SHAPE_RESIZE_V    = 4;
static const int SHAPE_RESIZE_NWSE = 5;
static const int SHAPE_RESIZE_NESW = 6;
static const int SHAPE_CROSS       = 7;
static const int SHAPE_MOVEALL     = 8;
static const int SHAPE_APPSTARTING = 9;
static const int SHAPE_WAIT        = 10;
static const int SHAPE_NO          = 11;
static const int SHAPE_HELP        = 12;
static const int SHAPE_UPARROW     = 13;
static const int SHAPE_PIN         = 14;
static const int SHAPE_PERSON      = 15;
static const int SHAPE_GRAB        = 16;
static const int SHAPE_GRABBING    = 17;
static const int SHAPE_PAN_ALL     = 18;
static const int SHAPE_PAN_V       = 19;
static const int SHAPE_PAN_H       = 20;
static const int SHAPE_PAN_N       = 21;
static const int SHAPE_PAN_NE      = 22;
static const int SHAPE_PAN_E       = 23;
static const int SHAPE_PAN_SE      = 24;
static const int SHAPE_PAN_S       = 25;
static const int SHAPE_PAN_SW      = 26;
static const int SHAPE_PAN_W       = 27;
static const int SHAPE_PAN_NW      = 28;
static const int SHAPE_ZOOM_IN     = 29;
static const int SHAPE_ZOOM_OUT    = 30;
static const int SHAPE_CELL        = 31;
static const int SHAPE_COL_RESIZE  = 32;
static const int SHAPE_ROW_RESIZE  = 33;
static const int SHAPE_VERT_TEXT   = 34;
static const int SHAPE_COPY        = 35;
static const int SHAPE_ALIAS       = 36;

struct VSOut
{
    float4 posH  : SV_POSITION;
    float2 pixPx : TEXCOORD0;
    nointerpolation float3 spark : TEXCOORD1; // half-length, radius, brightness
};

#ifndef FC_COMPUTE
VSOut VSMain(uint vid : SV_VertexID, uint instance : SV_InstanceID)
{
    VSOut o;
    float2 pix;
    if (instance == 0u)
    {
        if (vid == 0u)      pix = quadCorners01.xy;
        else if (vid == 1u) pix = quadCorners01.zw;
        else if (vid == 2u) pix = quadCorners23.xy;
        else                pix = quadCorners23.zw;
        o.pixPx = pix;
        o.spark = 0.0;
    }
    else
    {
        float4 seg = sparkSegments[instance - 1u];
        float2 style = sparkStyles[instance - 1u].xy;
        float halfLen = max(length(seg.zw), 0.001);
        float2 axis = seg.zw / halfLen;
        float2 corner = float2((vid & 1u) ? 1 : -1, (vid & 2u) ? 1 : -1);
        float2 offset = corner * (float2(halfLen, 0) + 3.0 * style.x + 1.0);
        pix = seg.xy + axis * offset.x + float2(-axis.y, axis.x) * offset.y;
        o.pixPx = offset;
        o.spark = float3(halfLen, style);
    }

    float2 ndc;
    ndc.x = (pix.x / viewportOriginSize.z) * 2.0 - 1.0;
    ndc.y = 1.0 - (pix.y / viewportOriginSize.w) * 2.0;

    o.posH = float4(ndc, 0.0, 1.0);
    return o;
}
#endif

float smin(float a, float b, float k)
{
    if (k <= 1e-4) return min(a, b);
    float h = max(k - abs(a - b), 0.0) / k;
    return min(a, b) - h * h * k * 0.25;
}

float smax(float a, float b, float k)
{
    return -smin(-a, -b, k);
}

float sdSegment(float2 p, float2 a, float2 b)
{
    float2 pa = p - a;
    float2 ba = b - a;
    float h = saturate(dot(pa, ba) / max(dot(ba, ba), 1e-6));
    return length(pa - ba * h);
}

float sdRoundedBox(float2 p, float2 b, float r)
{
    float2 q = abs(p) - b + r;
    return min(max(q.x, q.y), 0.0) + length(max(q, 0.0)) - r;
}

// Exact analytical 2D SDF for a rounded circular arc centered at origin
// spinAngle = orientation of arc center, halfAperture = half angular span in radians
float sdArcRing(float2 p, float spinAngle, float halfAperture, float radius, float thick)
{
    float ca = cos(-spinAngle);
    float sa = sin(-spinAngle);
    float2 q = float2(p.x * ca - p.y * sa, p.x * sa + p.y * ca);
    q.y = abs(q.y);
    float2 sc = float2(cos(halfAperture), sin(halfAperture));
    float d = (sc.y * q.x > sc.x * q.y)
        ? length(q - sc * radius)
        : abs(length(q) - radius);
    return d - thick;
}

float sdTriangle(float2 p, float2 p0, float2 p1, float2 p2)
{
    float2 e0 = p1 - p0;
    float2 e1 = p2 - p1;
    float2 e2 = p0 - p2;

    float2 v0 = p - p0;
    float2 v1 = p - p1;
    float2 v2 = p - p2;

    float2 pq0 = v0 - e0 * saturate(dot(v0, e0) / max(dot(e0, e0), 1e-6));
    float2 pq1 = v1 - e1 * saturate(dot(v1, e1) / max(dot(e1, e1), 1e-6));
    float2 pq2 = v2 - e2 * saturate(dot(v2, e2) / max(dot(e2, e2), 1e-6));

    float crossArea = e0.x * e2.y - e0.y * e2.x;
    float s = (crossArea >= 0.0) ? 1.0 : -1.0;
    float2 d = min(
        min(float2(dot(pq0, pq0), s * (v0.x * e0.y - v0.y * e0.x)),
            float2(dot(pq1, pq1), s * (v1.x * e1.y - v1.y * e1.x))),
        float2(dot(pq2, pq2), s * (v2.x * e2.y - v2.y * e2.x)));

    float inside = (d.y > 0.0) ? -1.0 : 1.0;
    return sqrt(max(d.x, 0.0)) * inside;
}
)HLSL";

inline constexpr const char* kGrabHLSL = R"HLSL(
// 11/12: keep the hotspot in the palm. Curl each finger toward its
// knuckle instead of cross-fading two silhouettes with different lengths.
float sdGrabShape(float2 rel, float L, float grip)
{
    float2 p = rel / max(L, 1.0);
    float palm = sdRoundedBox(p - float2(0.025, 0.110), float2(0.330, 0.260), 0.205);
    float index = sdSegment(p, float2(-0.222, 0.012),
                            lerp(float2(-0.337, -0.448), float2(-0.234, -0.224), grip)) - 0.084;
    float middle = sdSegment(p, float2(-0.057, -0.030),
                             lerp(float2(-0.105, -0.556), float2(-0.063, -0.267), grip)) - 0.086;
    float ring = sdSegment(p, float2(0.106, -0.025),
                           lerp(float2(0.132, -0.485), float2(0.106, -0.236), grip)) - 0.081;
    float little = sdSegment(p, float2(0.252, 0.051),
                             lerp(float2(0.360, -0.321), float2(0.260, -0.187), grip)) - 0.074;
    float fingers = min(min(index, middle), min(ring, little));
    float hand = smin(palm, fingers, 0.058);
    // Fold the thumb behind the fingers before the knuckles close.
    // Both ends finish inside the palm, with no exposed thumb seam.
    float tuck = smoothstep(0.08, 0.93, grip);
    float2 thumbTip = lerp(float2(-0.523, -0.123), float2(-0.102, 0.032), tuck);
    float2 thumbBase = float2(-0.175, 0.219);
    float thumb = sdSegment(p, thumbBase, thumbTip) - 0.095;
    hand = smin(hand, thumb, 0.078);

    float curl = smoothstep(0.30, 1.0, grip);
    float groove1 = length(float2(p.x + 0.149, max(0.0, p.y + 0.142)));
    float groove2 = length(float2(p.x - 0.023, max(0.0, p.y + 0.161)));
    float groove3 = length(float2(p.x - 0.183, max(0.0, p.y + 0.109)));
    hand = max(hand, 0.008 - min(groove1, min(groove2, groove3)) - 0.125 * (1.0 - curl));
    return hand * L;
}
)HLSL";

inline constexpr const char* kFluidCursorHLSL_Part2 = R"HLSL(
// -------------------------------------------------------------------------
// Individual analytical 2D SDF shapes (all in screen-relative coords rel = pix - head)
// -------------------------------------------------------------------------

// 0a: OpenAI Skydive inspired rounded stemless dart (shared geometry path for fast HLSL compile)
float sdSkydiveDart(float2 rel, float L, float rHead, float angle, float morph, float curveSpin, bool growMode)
{
    float ca = cos(angle);
    float sa = sin(angle);
    float2 fwd = float2(ca, sa);
    float2 side = float2(-sa, ca);
    float2 pLocal = float2(dot(rel, fwd), dot(rel, side));

    float baseTipR = L * 0.100;
    float baseW    = L * 0.435;
    float midPulse = sin(saturate(morph) * PI);
    float targetHeadR = rHead * (1.0 - 0.12 * midPulse);

    float rCorner, ax, backX, halfW, asym, notchVis;
    if (growMode)
    {
        float grow = 1.0 - saturate(morph);
        float gTip    = smoothstep(0.04, 0.72, grow);
        float gLen    = pow(smoothstep(0.02, 0.88, grow), 0.82);
        float gWing   = pow(smoothstep(0.06, 0.90, grow), 0.92);
        float gCorner = smoothstep(0.04, 0.68, grow);

        rCorner  = lerp(targetHeadR, baseTipR, gCorner);
        ax       = lerp(0.0, -baseTipR, gTip);
        backX    = lerp(0.0, -(L - baseTipR), gLen);
        halfW    = lerp(0.0, max(baseW - baseTipR, 0.5), gWing);
        asym     = 0.0;
        notchVis = smoothstep(0.32, 0.92, grow);
    }
    else
    {
        float mWing   = smoothstep(0.06, 0.80, morph);
        float mLen    = smoothstep(0.08, 0.88, morph);
        float mCorner = smoothstep(0.18, 0.88, morph);
        float mMerge  = smoothstep(0.32, 0.96, morph);

        rCorner  = lerp(baseTipR, targetHeadR, mCorner);
        float pivotX = lerp(-L * 0.40, 0.0, mMerge);
        ax       = lerp(-baseTipR, pivotX, mLen);
        backX    = lerp(-(L - baseTipR), pivotX, mLen);
        halfW    = lerp(max(baseW - baseTipR, 0.5), 0.0, pow(mWing, 0.85));
        asym     = clamp(curveSpin, -1.0, 1.0) * midPulse * 0.18;
        notchVis = 1.0 - smoothstep(0.05, 0.52, morph);
    }

    float2 A = float2(ax, 0.0);
    float dSeg = sdSegment(pLocal, A, float2(backX, 0.0)) - rCorner;
    float dTri = dSeg;
    if (halfW > 0.15 && abs(ax - backX) > 0.15)
    {
        float2 B = float2(backX + asym * L * 0.08, max(halfW * (1.0 + asym), 0.0));
        float2 C = float2(backX - asym * L * 0.08, -max(halfW * (1.0 - asym), 0.0));
        float triRaw = sdTriangle(pLocal, A, B, C) - rCorner;
        dTri = lerp(dSeg, triRaw, smoothstep(0.15, 1.0, halfW));
    }

    if (notchVis > 0.001)
    {
        float notchPush = (1.0 - notchVis) * L * 0.72;
        float2 notchCenter = float2(-(L * 1.18 + notchPush), 0.0);
        float dNotch = length(pLocal - notchCenter) - L * 0.39;
        dTri = smax(dTri, -dNotch, L * 0.09);
    }
    return dTri;
}

// 0b: Classic modern pointed arrow with refined short stem (shared geometry path)
float sdClassicArrow(float2 rel, float L, float rHead, float angle, float morph, float curveSpin, bool growMode)
{
    float ca = cos(angle);
    float sa = sin(angle);
    float2 fwd = float2(ca, sa);
    float2 side = float2(-sa, ca);
    float2 pLocal = float2(dot(rel, fwd), dot(rel, side));

    float baseTipR = L * 0.055;
    float headLen  = L * 0.82;
    float baseW    = L * 0.385;
    float midPulse = sin(saturate(morph) * PI);
    float targetHeadR = rHead * (1.0 - 0.12 * midPulse);

    float rCorner, ax, backX, halfW, asym, stemVis;
    if (growMode)
    {
        float grow = 1.0 - saturate(morph);
        float gTip    = smoothstep(0.04, 0.72, grow);
        float gLen    = pow(smoothstep(0.02, 0.88, grow), 0.82);
        float gWing   = pow(smoothstep(0.06, 0.90, grow), 0.92);
        float gCorner = smoothstep(0.04, 0.68, grow);

        rCorner = lerp(targetHeadR, baseTipR, gCorner);
        ax      = lerp(0.0, -baseTipR, gTip);
        backX   = lerp(0.0, -(headLen - baseTipR), gLen);
        halfW   = lerp(0.0, max(baseW - baseTipR, 0.5), gWing);
        asym    = 0.0;
        stemVis = smoothstep(0.36, 0.94, grow);
    }
    else
    {
        float mWing   = smoothstep(0.06, 0.78, morph);
        float mLen    = smoothstep(0.08, 0.88, morph);
        float mCorner = smoothstep(0.18, 0.88, morph);
        float mMerge  = smoothstep(0.32, 0.96, morph);

        rCorner = lerp(baseTipR, targetHeadR, mCorner);
        float pivotX = lerp(-L * 0.38, 0.0, mMerge);
        ax      = lerp(-baseTipR, pivotX, mLen);
        backX   = lerp(-(headLen - baseTipR), pivotX, mLen);
        halfW   = lerp(max(baseW - baseTipR, 0.5), 0.0, pow(mWing, 0.85));
        asym    = clamp(curveSpin, -1.0, 1.0) * midPulse * 0.15;
        stemVis = 1.0 - smoothstep(0.04, 0.54, morph);
    }

    float2 A = float2(ax, 0.0);
    float dSeg = sdSegment(pLocal, A, float2(backX, 0.0)) - rCorner;
    float dTri = dSeg;
    if (halfW > 0.15 && abs(ax - backX) > 0.15)
    {
        float2 B = float2(backX, max(halfW * (1.0 + asym), 0.0));
        float2 C = float2(backX, -max(halfW * (1.0 - asym), 0.0));
        float triRaw = sdTriangle(pLocal, A, B, C) - rCorner;
        dTri = lerp(dSeg, triRaw, smoothstep(0.15, 1.0, halfW));
    }

    if (stemVis > 0.01)
    {
        float stemEnd = lerp(backX, -(L * 1.12), stemVis);
        float stemR = L * 0.088 * stemVis;
        float dStem = sdSegment(pLocal, float2(backX * 0.78, 0.0), float2(stemEnd, 0.0)) - stemR;
        dTri = smin(dTri, dStem, 0.045 * L * stemVis);
    }
    return dTri;
}

// 0c: osu! inspired luminous precision ring + center dot
float sdOsuCursor(float2 rel, float L, float rHead, float morph, bool growMode)
{
    float dist = length(rel);
    float ringR = L * 0.40;
    float ringT = L * 0.078;
    float dRing = abs(dist - ringR) - ringT;
    float dDot  = dist - (L * 0.105);
    float dRest = min(dRing, dDot);

    if (morph <= 0.001) return dRest;
    float midPulse = sin(saturate(morph) * PI);
    float targetHeadR = rHead * (1.0 - 0.12 * midPulse);
    float dBall = dist - targetHeadR;

    if (growMode)
    {
        float grow = 1.0 - saturate(morph);
        float gExpand = smoothstep(0.06, 0.92, grow);
        float curR = lerp(max(targetHeadR * 0.45, L * 0.08), ringR, gExpand);
        float curT = lerp(targetHeadR * 0.55, ringT, smoothstep(0.08, 0.92, grow));
        float curDotR = lerp(targetHeadR * 0.72, L * 0.105, smoothstep(0.08, 0.90, grow));
        float dGrown = min(abs(dist - curR) - curT, dist - curDotR);
        return lerp(dGrown, dBall, smoothstep(0.68, 0.98, morph));
    }
    return lerp(dRest, dBall, smoothstep(0.06, 0.82, morph));
}

// 0d: Minimalist floating orb
float sdDotCursor(float2 rel, float L, float rHead, float angle, float morph, bool growMode)
{
    float restR = L * 0.26;
    float midPulse = sin(saturate(morph) * PI);
    float rCur = lerp(restR, rHead * (1.0 - 0.10 * midPulse), smoothstep(0.05, 0.85, morph));
    if (growMode)
    {
        return length(rel) - rCur;
    }

    float ca = cos(angle);
    float sa = sin(angle);
    float2 fwd = float2(ca, sa);
    float2 side = float2(-sa, ca);
    float2 pLocal = float2(dot(rel, fwd), dot(rel, side));

    float stretch = midPulse * L * 0.24;
    return sdSegment(pLocal, float2(0.0, 0.0), float2(-stretch, 0.0)) - rCur;
}

float sdArrowShape(float2 rel, float L, float rHead, float angle, float morph, float curveSpin, int cursorStyle, bool growMode)
{
    [branch]
    switch (cursorStyle)
    {
    case 1:  return sdClassicArrow(rel, L, rHead, angle, morph, curveSpin, growMode);
    case 2:  return sdOsuCursor(rel, L, rHead, morph, growMode);
    case 3:  return sdDotCursor(rel, L, rHead, angle, morph, growMode);
    default: return sdSkydiveDart(rel, L, rHead, angle, morph, curveSpin, growMode);
    }
}

// 1: Modern rounded pointing hand
float sdHandShape(float2 rel, float L)
{
    float ca = 0.99452;
    float sa = -0.10453;
    float2 p = float2(rel.x * ca - rel.y * sa, rel.x * sa + rel.y * ca);

    float dIndex  = sdSegment(p, float2(0.0, 0.105 * L), float2(0.0, 0.58 * L)) - 0.100 * L;
    float dMiddle = sdSegment(p, float2(0.195 * L, 0.35 * L), float2(0.195 * L, 0.62 * L)) - 0.095 * L;
    float dRing   = sdSegment(p, float2(0.380 * L, 0.40 * L), float2(0.380 * L, 0.65 * L)) - 0.090 * L;
    float dPinky  = sdSegment(p, float2(0.545 * L, 0.48 * L), float2(0.545 * L, 0.70 * L)) - 0.082 * L;

    float dFingers = min(min(dIndex, dMiddle), min(dRing, dPinky));
    float dPalm = sdRoundedBox(p - float2(0.245 * L, 0.74 * L), float2(0.355 * L, 0.215 * L), 0.165 * L);
    float dThumb = sdSegment(p, float2(-0.02 * L, 0.78 * L), float2(-0.23 * L, 0.54 * L)) - 0.095 * L;

    float dBody = smin(dFingers, dPalm, 0.055 * L);
    dBody = smin(dBody, dThumb, 0.065 * L);
    return dBody;
}

// 2: Retract the serifs, then shorten and thicken the stem at the text hotspot.
// At full speed all three capsules coincide with the trail head.
float sdIBeamShape(float2 rel, float L, float rHead, float morph)
{
    float close = smoothstep(0.0, 0.96, morph);
    float halfH = 0.48 * L * (1.0 - close);
    float serifW = 0.20 * L * (1.0 - smoothstep(0.0, 0.68, morph));
    float thick = lerp(0.056 * L, rHead, smoothstep(0.12, 0.96, morph));

    float dStem = sdSegment(rel, float2(0.0, -halfH), float2(0.0, halfH)) - thick;
    float dTop  = sdSegment(rel, float2(-serifW, -halfH), float2(serifW, -halfH)) - (thick * 0.92);
    float dBot  = sdSegment(rel, float2(-serifW,  halfH), float2(serifW,  halfH)) - (thick * 0.92);

    return smin(dStem, min(dTop, dBot), 0.075 * L * (1.0 - close));
}

// 3..6: Unified rounded double-headed resize arrow along arbitrary axisAngle
float sdResizeAxisShape(float2 rel, float L, float axisAngle)
{
    float ca = cos(-axisAngle);
    float sa = sin(-axisAngle);
    float2 p = float2(rel.x * ca - rel.y * sa, rel.x * sa + rel.y * ca);
    float2 q = float2(abs(p.x), p.y);

    float dShaft = sdSegment(q, float2(0.0, 0.0), float2(0.36 * L, 0.0)) - 0.058 * L;
    float tipR = 0.052 * L;
    float2 A = float2(0.50 * L - tipR, 0.0);
    float2 B = float2(0.24 * L,  0.195 * L);
    float2 C = float2(0.24 * L, -0.195 * L);
    float dHead = sdTriangle(q, A, B, C) - tipR;

    return smin(dShaft, dHead, 0.038 * L);
}

// 7: Precision rounded crosshair
float sdCrossShape(float2 rel, float L)
{
    float arm = 0.46 * L;
    float r = 0.056 * L;
    float dH = sdSegment(rel, float2(-arm, 0.0), float2(arm, 0.0)) - r;
    float dV = sdSegment(rel, float2(0.0, -arm), float2(0.0, arm)) - r;
    return smin(dH, dV, 0.045 * L);
}

// 8: Four-way rounded move arrows
float sdMoveAllShape(float2 rel, float L)
{
    float2 q = abs(rel);
    if (q.y > q.x) q = q.yx;

    float dShaft = sdSegment(q, float2(0.0, 0.0), float2(0.42 * L, 0.0)) - 0.052 * L;
    float tipR = 0.042 * L;
    float2 A = float2(0.56 * L - tipR, 0.0);
    float2 B = float2(0.35 * L,  0.145 * L);
    float2 C = float2(0.35 * L, -0.145 * L);
    float dHead = sdTriangle(q, A, B, C) - tipR;

    return smin(dShaft, dHead, 0.030 * L);
}

// 10: Wait (smooth rotating luminous liquid crescent ring centered at hotspot)
float sdWaitShape(float2 rel, float L, float timeSec)
{
    float spinA = timeSec * 5.0;
    float halfSpan = 1.35 + 0.55 * sin(timeSec * 2.5);
    float dArc1 = sdArcRing(rel, spinA, halfSpan, 0.36 * L, 0.068 * L);
    float dDot  = length(rel) - 0.075 * L;
    return min(dArc1, dDot);
}
)HLSL";

// Keep additional shapes & directional grow evaluators in a dedicated literal to stay well below MSVC's 16 KB limit.
inline constexpr const char* kExtraShapesHLSL = R"HLSL(
// Directional grow/retract evaluators for symmetric axis & ring shapes
float sdResizeAxisShapeGrow(float2 rel, float L, float axisAngle, float rHead, float morph)
{
    float grow = 1.0 - saturate(morph);
    float arm = pow(smoothstep(0.05, 0.92, grow), 0.86);
    float headW = smoothstep(0.12, 0.92, grow);
    float gSharp = smoothstep(0.06, 0.80, grow);
    float midPulse = sin(saturate(morph) * PI);
    float targetHeadR = rHead * (1.0 - 0.12 * midPulse);

    float ca = cos(-axisAngle);
    float sa = sin(-axisAngle);
    float2 p = float2(rel.x * ca - rel.y * sa, rel.x * sa + rel.y * ca);
    float2 q = float2(abs(p.x), p.y);

    float rShaft = lerp(targetHeadR, 0.058 * L, gSharp);
    float dShaft = sdSegment(q, float2(0.0, 0.0), float2(0.36 * L * arm, 0.0)) - rShaft;

    float tipR = lerp(targetHeadR, 0.052 * L, gSharp);
    float tipX = lerp(0.0, 0.50 * L - 0.052 * L, arm);
    float backX = lerp(0.0, 0.24 * L, arm);
    float wingH = 0.195 * L * headW;
    float dOut = dShaft;
    if (wingH > 0.15 && (tipX - backX) > 0.15)
    {
        float2 A = float2(tipX, 0.0);
        float2 B = float2(backX,  wingH);
        float2 C = float2(backX, -wingH);
        float dHead = sdTriangle(q, A, B, C) - tipR;
        dOut = smin(dShaft, dHead, 0.038 * L * headW);
    }
    return lerp(dOut, length(rel) - targetHeadR, smoothstep(0.72, 0.98, morph));
}

float sdCrossShapeGrow(float2 rel, float L, float rHead, float morph)
{
    float grow = 1.0 - saturate(morph);
    float arm = 0.46 * L * pow(smoothstep(0.05, 0.92, grow), 0.86);
    float midPulse = sin(saturate(morph) * PI);
    float targetHeadR = rHead * (1.0 - 0.12 * midPulse);
    float r = lerp(targetHeadR, 0.056 * L, smoothstep(0.06, 0.80, grow));
    float dH = sdSegment(rel, float2(-arm, 0.0), float2(arm, 0.0)) - r;
    float dV = sdSegment(rel, float2(0.0, -arm), float2(0.0, arm)) - r;
    float dOut = smin(dH, dV, 0.045 * L * smoothstep(0.10, 0.90, grow));
    return lerp(dOut, length(rel) - targetHeadR, smoothstep(0.74, 0.98, morph));
}

float sdMoveAllShapeGrow(float2 rel, float L, float rHead, float morph)
{
    float grow = 1.0 - saturate(morph);
    float arm = pow(smoothstep(0.05, 0.92, grow), 0.86);
    float headW = smoothstep(0.12, 0.92, grow);
    float gSharp = smoothstep(0.06, 0.80, grow);
    float midPulse = sin(saturate(morph) * PI);
    float targetHeadR = rHead * (1.0 - 0.12 * midPulse);

    float2 q = abs(rel);
    if (q.y > q.x) q = q.yx;

    float dShaft = sdSegment(q, float2(0.0, 0.0), float2(0.42 * L * arm, 0.0)) - lerp(targetHeadR, 0.052 * L, gSharp);
    float tipR = lerp(targetHeadR, 0.042 * L, gSharp);
    float tipX = lerp(0.0, 0.56 * L - 0.042 * L, arm);
    float backX = lerp(0.0, 0.35 * L, arm);
    float wingH = 0.145 * L * headW;
    float dOut = dShaft;
    if (wingH > 0.15 && (tipX - backX) > 0.15)
    {
        float dHead = sdTriangle(q, float2(tipX, 0.0), float2(backX, wingH), float2(backX, -wingH)) - tipR;
        dOut = smin(dShaft, dHead, 0.030 * L * headW);
    }
    return lerp(dOut, length(rel) - targetHeadR, smoothstep(0.72, 0.98, morph));
}

float sdWaitShapeGrow(float2 rel, float L, float rHead, float morph, float timeSec)
{
    float grow = 1.0 - saturate(morph);
    float midPulse = sin(saturate(morph) * PI);
    float targetHeadR = rHead * (1.0 - 0.12 * midPulse);
    float gExpand = smoothstep(0.06, 0.92, grow);
    float spinA = timeSec * 5.0;
    float halfSpan = 1.35 + 0.55 * sin(timeSec * 2.5);
    float rad = lerp(max(targetHeadR * 0.42, L * 0.08), 0.36 * L, gExpand);
    float thick = lerp(targetHeadR * 0.56, 0.068 * L, smoothstep(0.08, 0.85, grow));
    float dArc = sdArcRing(rel, spinA, halfSpan, rad, thick);
    float dDot = length(rel) - lerp(targetHeadR * 0.65, 0.075 * L, smoothstep(0.08, 0.90, grow));
    return lerp(min(dArc, dDot), length(rel) - targetHeadR, smoothstep(0.68, 0.98, morph));
}

// 11: No (unavailable / forbidden circle with diagonal slash, centered at hotspot)
float sdNoShape(float2 rel, float L, float rHead, float morph, bool growMode)
{
    float dist = length(rel);
    float midPulse = sin(saturate(morph) * PI);
    float targetHeadR = rHead * (1.0 - 0.12 * midPulse);
    float dBall = dist - targetHeadR;

    if (growMode && morph > 0.001)
    {
        float grow = 1.0 - saturate(morph);
        float gRing = smoothstep(0.05, 0.92, grow);
        float gSlash = smoothstep(0.14, 0.94, grow);
        float rad = lerp(max(targetHeadR * 0.42, L * 0.08), 0.37 * L, gRing);
        float thick = lerp(targetHeadR * 0.56, 0.076 * L, smoothstep(0.08, 0.85, grow));
        float dRing = abs(dist - rad) - thick;
        float sl = 0.255 * L * gSlash;
        float dSlash = sdSegment(rel, float2(-sl, -sl), float2(sl, sl)) - lerp(targetHeadR * 0.50, 0.068 * L, smoothstep(0.08, 0.85, grow));
        float dOut = smin(dRing, dSlash, 0.028 * L * gSlash);
        return lerp(dOut, dBall, smoothstep(0.68, 0.98, morph));
    }

    float dRingRest = abs(dist - 0.37 * L) - 0.076 * L;
    float dSlashRest = sdSegment(rel, float2(-0.255 * L, -0.255 * L), float2(0.255 * L, 0.255 * L)) - 0.068 * L;
    float dRest = smin(dRingRest, dSlashRest, 0.028 * L);
    if (morph <= 0.001) return dRest;
    return lerp(dRest, dBall, smoothstep(0.04, 0.86, morph));
}

// 13: UpArrow (vertical upward-pointing arrow, hotspot at top tip (0,0))
float sdUpArrowShape(float2 rel, float L, float rHead, float morph, bool growMode)
{
    float baseTipR = 0.062 * L;
    float midPulse = sin(saturate(morph) * PI);
    float targetHeadR = rHead * (1.0 - 0.12 * midPulse);

    if (growMode && morph > 0.001)
    {
        float grow = 1.0 - saturate(morph);
        float gTip = smoothstep(0.04, 0.72, grow);
        float gLen = pow(smoothstep(0.02, 0.88, grow), 0.82);
        float gWing = pow(smoothstep(0.06, 0.90, grow), 0.92);
        float gSharp = smoothstep(0.04, 0.68, grow);

        float rCorner = lerp(targetHeadR, baseTipR, gSharp);
        float tipY = lerp(0.0, baseTipR, gTip);
        float baseY = lerp(0.0, 0.48 * L, gLen);
        float halfW = lerp(0.0, 0.27 * L, gWing);

        float2 A = float2(0.0, tipY);
        float dSeg = sdSegment(rel, A, float2(0.0, baseY)) - rCorner;
        float dTri = dSeg;
        if (halfW > 0.15 && (baseY - tipY) > 0.15)
        {
            float triRaw = sdTriangle(rel, A, float2(halfW, baseY), float2(-halfW, baseY)) - rCorner;
            dTri = lerp(dSeg, triRaw, smoothstep(0.15, 1.0, halfW));
        }
        float stemVis = smoothstep(0.36, 0.94, grow);
        if (stemVis > 0.01)
        {
            float stemEnd = lerp(baseY, 0.94 * L, stemVis);
            float dStem = sdSegment(rel, float2(0.0, baseY * 0.82), float2(0.0, stemEnd)) - (0.078 * L * stemVis);
            dTri = smin(dTri, dStem, 0.04 * L * stemVis);
        }
        return dTri;
    }

    float2 A = float2(0.0, baseTipR);
    float2 B = float2(0.27 * L, 0.48 * L);
    float2 C = float2(-0.27 * L, 0.48 * L);
    float dHead = sdTriangle(rel, A, B, C) - baseTipR;
    float dStem = sdSegment(rel, float2(0.0, 0.40 * L), float2(0.0, 0.94 * L)) - 0.078 * L;
    float dRest = smin(dHead, dStem, 0.04 * L);
    if (morph <= 0.001) return dRest;
    return lerp(dRest, length(rel) - targetHeadR, smoothstep(0.04, 0.86, morph));
}

// Unified lower-right badge SDF for composite arrow cursors (AppStarting / Help / Pin / Person).
// Keeps sdArrowShape instantiated only ONCE in EvalSingleShape for fast FXC shader compilation!
float EvalArrowBadgeSDF(int shapeId, float2 rel, float L, float morph, int cursorStyle, float timeSec)
{
    if (shapeId == SHAPE_APPSTARTING)
    {
        float spinVis = 1.0 - smoothstep(0.10, 0.65, morph);
        if (spinVis <= 0.01) return 1e6;
        float2 spinCenter = (cursorStyle >= 2) ? float2(0.62 * L, 0.52 * L) : float2(0.84 * L, 0.58 * L);
        float spinA = timeSec * 5.4;
        float halfSpan = 1.35 + 0.45 * sin(timeSec * 2.6);
        return sdArcRing(rel - spinCenter, spinA, halfSpan, 0.21 * L * spinVis, 0.048 * L * spinVis);
    }

    float badgeVis = smoothstep(0.28, 0.92, 1.0 - saturate(morph));
    if (badgeVis <= 0.02) return 1e6;

    float2 badgeCenter = (cursorStyle >= 2) ? float2(0.66 * L, 0.54 * L) : float2(0.92 * L, 0.62 * L);
    float2 q = (rel - badgeCenter) / badgeVis;

    [branch]
    if (shapeId == SHAPE_HELP)
    {
        // Classic upright '?' in Y-down coords (sdArcRing keeps the complement of +/-halfAperture around spinAngle):
        // Leave opening at lower-left (+1.95 rad, halfAperture=1.25) so the drawn arc sweeps left -> top -> right-down!
        float dHook = sdArcRing(q - float2(0.0, -0.105 * L), 1.95, 1.25, 0.125 * L, 0.045 * L);
        float dNeck = sdSegment(q, float2(0.088 * L, -0.015 * L), float2(0.0, 0.085 * L)) - 0.045 * L;
        float dStem = sdSegment(q, float2(0.0, 0.075 * L), float2(0.0, 0.125 * L)) - 0.045 * L;
        float dDot  = length(q - float2(0.0, 0.245 * L)) - 0.052 * L;
        return min(smin(smin(dHook, dNeck, 0.022 * L), dStem, 0.022 * L), dDot) * badgeVis;
    }
    [branch]
    if (shapeId == SHAPE_PIN)
    {
        float dTop = length(q - float2(0.0, -0.075 * L)) - 0.165 * L;
        float dTip = sdTriangle(q, float2(0.0, 0.245 * L), float2(-0.132 * L, -0.015 * L), float2(0.132 * L, -0.015 * L)) - 0.022 * L;
        float dPin = smin(dTop, dTip, 0.036 * L);
        float dHole = length(q - float2(0.0, -0.075 * L)) - 0.064 * L;
        return smax(dPin, -dHole, 0.014 * L) * badgeVis;
    }
    [branch]
    if (shapeId == SHAPE_COPY)
    {
        // Crisp rounded '+' copy badge
        float dH = sdSegment(q, float2(-0.145 * L, 0.0), float2(0.145 * L, 0.0)) - 0.048 * L;
        float dV = sdSegment(q, float2(0.0, -0.145 * L), float2(0.0, 0.145 * L)) - 0.048 * L;
        return smin(dH, dV, 0.024 * L) * badgeVis;
    }
    [branch]
    if (shapeId == SHAPE_ALIAS)
    {
        // Modern curved shortcut arrow pointing upper-right
        float dArc = sdArcRing(q - float2(0.04 * L, 0.10 * L), 0.78, 1.80, 0.155 * L, 0.042 * L);
        float dHead = sdTriangle(q, float2(0.18 * L, -0.14 * L), float2(0.01 * L, -0.15 * L), float2(0.13 * L, 0.02 * L)) - 0.024 * L;
        return smin(dArc, dHead, 0.022 * L) * badgeVis;
    }
    // SHAPE_PERSON
    float dHead = length(q - float2(0.0, -0.12 * L)) - 0.105 * L;
    float dShoulders = sdRoundedBox(q - float2(0.0, 0.13 * L), float2(0.195 * L, 0.105 * L), 0.095 * L);
    return min(dHead, dShoulders) * badgeVis;
}
)HLSL";

inline constexpr const char* kExtraShapesHLSL_PanEdge = R"HLSL(
bool IsResizeShape(int s)
{
    return (s >= SHAPE_RESIZE_H && s <= SHAPE_RESIZE_NESW);
}

bool IsPanCenterShape(int s)
{
    return (s >= SHAPE_PAN_ALL && s <= SHAPE_PAN_H);
}

bool IsPanDirShape(int s)
{
    return (s >= SHAPE_PAN_N && s <= SHAPE_PAN_NW);
}

bool IsPanShape(int s)
{
    return (s >= SHAPE_PAN_ALL && s <= SHAPE_PAN_NW);
}

float PanDirAngle(int s)
{
    // N=-90deg, NE=-45deg, E=0deg, SE=+45deg, S=+90deg, SW=+135deg, W=180deg, NW=-135deg
    return (-0.5 * PI) + (float)(s - SHAPE_PAN_N) * (0.25 * PI);
}

float LerpAngleShortest(float a, float b, float t)
{
    float d = b - a;
    if (d >  PI) d -= 2.0 * PI;
    if (d < -PI) d += 2.0 * PI;
    return a + d * t;
}

// Sleek modern middle-click autoscroll center indicator (dot + floating rounded directional chevrons)
float sdPanCenterShape(float2 rel, float L, float rHead, float morph, int shapeId, bool growMode)
{
    float grow = (growMode && morph > 0.001) ? (1.0 - saturate(morph)) : 1.0;
    float spread = (growMode && morph > 0.001) ? pow(smoothstep(0.05, 0.90, grow), 0.86) : 1.0;
    float midPulse = sin(saturate(morph) * PI);
    float targetHeadR = rHead * (1.0 - 0.12 * midPulse);

    float dDot = length(rel) - lerp(targetHeadR * 0.72, 0.115 * L, smoothstep(0.06, 0.85, grow));
    float dOut = dDot;

    float chevScale = smoothstep(0.14, 0.92, grow);
    float tipR = 0.036 * L * chevScale;
    float innerD = 0.255 * L * spread;
    float tipD   = 0.485 * L * spread;
    float wingW  = 0.155 * L * chevScale;

    if (chevScale > 0.02)
    {
        if (shapeId == SHAPE_PAN_ALL || shapeId == SHAPE_PAN_V)
        {
            float2 qv = float2(abs(rel.x), abs(rel.y));
            float dV = sdTriangle(qv, float2(0.0, tipD), float2(wingW, innerD), float2(-wingW, innerD)) - tipR;
            dOut = min(dOut, dV);
        }
        if (shapeId == SHAPE_PAN_ALL || shapeId == SHAPE_PAN_H)
        {
            float2 qh = float2(abs(rel.x), abs(rel.y));
            float dH = sdTriangle(qh, float2(tipD, 0.0), float2(innerD, wingW), float2(innerD, -wingW)) - tipR;
            dOut = min(dOut, dH);
        }
    }

    if (morph <= 0.001) return dOut;
    float dBall = length(rel) - targetHeadR;
    return lerp(dOut, dBall, growMode ? smoothstep(0.70, 0.98, morph) : smoothstep(0.04, 0.86, morph));
}

// Sleek modern middle-click autoscroll directional indicator (dot + floating rounded directional arrow)
float sdPanDirShape(float2 rel, float L, float dirAngle, float rHead, float morph, bool growMode)
{
    float grow = (growMode && morph > 0.001) ? (1.0 - saturate(morph)) : 1.0;
    float spread = (growMode && morph > 0.001) ? pow(smoothstep(0.05, 0.90, grow), 0.86) : 1.0;
    float midPulse = sin(saturate(morph) * PI);
    float targetHeadR = rHead * (1.0 - 0.12 * midPulse);

    float ca = cos(-dirAngle);
    float sa = sin(-dirAngle);
    float2 p = float2(rel.x * ca - rel.y * sa, rel.x * sa + rel.y * ca);

    float dDot = length(p - float2(-0.14 * L * spread, 0.0)) - lerp(targetHeadR * 0.72, 0.108 * L, smoothstep(0.06, 0.85, grow));
    float dOut = dDot;

    float chevScale = smoothstep(0.14, 0.92, grow);
    if (chevScale > 0.02)
    {
        float tipR = 0.042 * L * chevScale;
        float tipX = 0.42 * L * spread;
        float backX = 0.10 * L * spread;
        float wingW = 0.22 * L * chevScale;
        float dArrow = sdTriangle(p, float2(tipX, 0.0), float2(backX, wingW), float2(backX, -wingW)) - tipR;
        dOut = min(dOut, dArrow);
    }

    if (morph <= 0.001) return dOut;
    float dBall = length(rel) - targetHeadR;
    return lerp(dOut, dBall, growMode ? smoothstep(0.70, 0.98, morph) : smoothstep(0.04, 0.86, morph));
}

// 29/30: Modern magnifying glass '+' (ZoomIn) / '-' (ZoomOut) centered at lens hotspot (0,0)
float sdZoomShape(float2 rel, float L, float rHead, float morph, bool isZoomIn, bool growMode)
{
    float grow = (growMode && morph > 0.001) ? (1.0 - saturate(morph)) : 1.0;
    float spread = (growMode && morph > 0.001) ? smoothstep(0.05, 0.92, grow) : 1.0;
    float midPulse = sin(saturate(morph) * PI);
    float targetHeadR = rHead * (1.0 - 0.12 * midPulse);

    float lensR = lerp(max(targetHeadR * 0.44, L * 0.08), 0.31 * L, spread);
    float ringT = lerp(targetHeadR * 0.52, 0.064 * L, smoothstep(0.08, 0.85, grow));
    float dLens = abs(length(rel) - lensR) - ringT;

    float symW = 0.145 * L * smoothstep(0.18, 0.92, grow);
    float dSym = sdSegment(rel, float2(-symW, 0.0), float2(symW, 0.0)) - 0.046 * L;
    if (isZoomIn)
    {
        float dV = sdSegment(rel, float2(0.0, -symW), float2(0.0, symW)) - 0.046 * L;
        dSym = smin(dSym, dV, 0.020 * L);
    }

    float handleVis = smoothstep(0.32, 0.95, grow);
    float dOut = min(dLens, dSym);
    if (handleVis > 0.02)
    {
        float2 h0 = float2(0.225 * L, 0.225 * L);
        float2 h1 = lerp(h0, float2(0.50 * L, 0.50 * L), handleVis);
        float dHandle = sdSegment(rel, h0, h1) - (0.068 * L * handleVis);
        dOut = smin(dOut, dHandle, 0.025 * L * handleVis);
    }

    if (morph <= 0.001) return dOut;
    float dBall = length(rel) - targetHeadR;
    return lerp(dOut, dBall, growMode ? smoothstep(0.70, 0.98, morph) : smoothstep(0.04, 0.86, morph));
}

// 31: Modern thick rounded spreadsheet selector plus ('cell')
float sdCellShape(float2 rel, float L, float rHead, float morph, bool growMode)
{
    float grow = (growMode && morph > 0.001) ? (1.0 - saturate(morph)) : 1.0;
    float arm = 0.39 * L * ((growMode && morph > 0.001) ? pow(smoothstep(0.05, 0.92, grow), 0.86) : 1.0);
    float midPulse = sin(saturate(morph) * PI);
    float targetHeadR = rHead * (1.0 - 0.12 * midPulse);
    float thick = lerp(targetHeadR * 0.72, 0.125 * L, smoothstep(0.08, 0.85, grow));
    float dH = sdRoundedBox(rel, float2(arm, thick), 0.055 * L);
    float dV = sdRoundedBox(rel, float2(thick, arm), 0.055 * L);
    float dOut = smin(dH, dV, 0.028 * L);
    if (morph <= 0.001) return dOut;
    return lerp(dOut, length(rel) - targetHeadR, growMode ? smoothstep(0.72, 0.98, morph) : smoothstep(0.04, 0.86, morph));
}

// 32/33: Column (isRow=false, <-|->) & Row (isRow=true, ^--v) splitter resize cursor
float sdSplitResizeShape(float2 rel, float L, float rHead, float morph, bool isRow, bool growMode)
{
    float2 p = isRow ? float2(rel.y, -rel.x) : rel;
    float grow = (growMode && morph > 0.001) ? (1.0 - saturate(morph)) : 1.0;
    float spread = (growMode && morph > 0.001) ? pow(smoothstep(0.05, 0.92, grow), 0.86) : 1.0;
    float midPulse = sin(saturate(morph) * PI);
    float targetHeadR = rHead * (1.0 - 0.12 * midPulse);

    float barH = 0.42 * L * spread;
    float dBar = sdSegment(p, float2(0.0, -barH), float2(0.0, barH)) - lerp(targetHeadR * 0.52, 0.058 * L, smoothstep(0.08, 0.85, grow));
    float2 q = float2(abs(p.x), p.y);
    float dOut = dBar;
    float headScale = smoothstep(0.14, 0.92, grow);
    if (headScale > 0.02)
    {
        float dShaft = sdSegment(q, float2(0.11 * L * spread, 0.0), float2(0.36 * L * spread, 0.0)) - (0.048 * L * headScale);
        float tipR = 0.040 * L * headScale;
        float dTri = sdTriangle(q, float2(0.50 * L * spread - tipR, 0.0),
                                float2(0.25 * L * spread, 0.18 * L * headScale),
                                float2(0.25 * L * spread, -0.18 * L * headScale)) - tipR;
        dOut = min(dBar, smin(dShaft, dTri, 0.026 * L * headScale));
    }
    if (morph <= 0.001) return dOut;
    return lerp(dOut, length(rel) - targetHeadR, growMode ? smoothstep(0.72, 0.98, morph) : smoothstep(0.04, 0.86, morph));
}
)HLSL";

inline constexpr const char* kExtraShapesHLSL_PartB = R"HLSL(
bool IsArrowLikeShape(int s)
{
    return (s == SHAPE_ARROW || s == SHAPE_APPSTARTING || s == SHAPE_HELP ||
            s == SHAPE_PIN || s == SHAPE_PERSON || s == SHAPE_COPY || s == SHAPE_ALIAS);
}

float ResizeAxisAngle(int s)
{
    if (s == SHAPE_RESIZE_H) return 0.0;
    if (s == SHAPE_RESIZE_V) return PI * 0.5;
    if (s == SHAPE_RESIZE_NWSE) return PI * 0.25;
    return -PI * 0.25;
}

float LerpSymmetricAxis(float a, float b, float t)
{
    float d = b - a;
    if (d >  PI * 0.5) d -= PI;
    if (d < -PI * 0.5) d += PI;
    return a + d * t;
}

float EvalHandLikeRest(int shapeId, float2 p, float L, float grip)
{
    if (shapeId == SHAPE_HAND) return sdHandShape(p, L);
    return sdGrabShape(p, L, grip);
}

float EvalSingleShape(int shapeId, float2 rel, float L, float rHead, float arrowAngle, float morph, float curveSpin, int cursorStyle, float timeSec, float grip, bool growMode)
{
    [branch]
    if (IsArrowLikeShape(shapeId))
    {
        float dArrow = sdArrowShape(rel, L, rHead, arrowAngle, morph, curveSpin, cursorStyle, growMode);
        if (shapeId == SHAPE_ARROW) return dArrow;
        return min(dArrow, EvalArrowBadgeSDF(shapeId, rel, L, morph, cursorStyle, timeSec));
    }
    [branch]
    if (shapeId == SHAPE_IBEAM)
    {
        return sdIBeamShape(rel, L, rHead, morph);
    }
    [branch]
    if (shapeId == SHAPE_NO)
    {
        return sdNoShape(rel, L, rHead, morph, growMode);
    }
    [branch]
    if (shapeId == SHAPE_UPARROW)
    {
        return sdUpArrowShape(rel, L, rHead, morph, growMode);
    }
    [branch]
    if (IsPanCenterShape(shapeId))
    {
        return sdPanCenterShape(rel, L, rHead, morph, shapeId, growMode);
    }
    [branch]
    if (IsPanDirShape(shapeId))
    {
        return sdPanDirShape(rel, L, PanDirAngle(shapeId), rHead, morph, growMode);
    }
    [branch]
    if (shapeId == SHAPE_ZOOM_IN || shapeId == SHAPE_ZOOM_OUT)
    {
        return sdZoomShape(rel, L, rHead, morph, shapeId == SHAPE_ZOOM_IN, growMode);
    }
    [branch]
    if (shapeId == SHAPE_CELL)
    {
        return sdCellShape(rel, L, rHead, morph, growMode);
    }
    [branch]
    if (shapeId == SHAPE_COL_RESIZE || shapeId == SHAPE_ROW_RESIZE)
    {
        return sdSplitResizeShape(rel, L, rHead, morph, shapeId == SHAPE_ROW_RESIZE, growMode);
    }
    [branch]
    if (shapeId == SHAPE_VERT_TEXT)
    {
        return sdIBeamShape(float2(rel.y, -rel.x), L, rHead, morph);
    }

    if (growMode && morph > 0.001)
    {
        [branch]
        if (IsResizeShape(shapeId))
        {
            return sdResizeAxisShapeGrow(rel, L, ResizeAxisAngle(shapeId), rHead, morph);
        }
        [branch]
        if (shapeId == SHAPE_CROSS)
        {
            return sdCrossShapeGrow(rel, L, rHead, morph);
        }
        [branch]
        if (shapeId == SHAPE_MOVEALL)
        {
            return sdMoveAllShapeGrow(rel, L, rHead, morph);
        }
        [branch]
        if (shapeId == SHAPE_WAIT)
        {
            return sdWaitShapeGrow(rel, L, rHead, morph, timeSec);
        }
        // Hand / Grab / Grabbing: grow & retract anchored at each shape's exact hotspot (fingertip / palm)
        float grow = 1.0 - saturate(morph);
        float s = lerp(0.26, 1.0, pow(smoothstep(0.04, 0.92, grow), 0.90));
        float dGrown = EvalHandLikeRest(shapeId, rel / s, L, grip) * s;
        float midPulse = sin(saturate(morph) * PI);
        float targetHeadR = rHead * (1.0 - 0.14 * midPulse);
        float dBall = length(rel) - targetHeadR;
        return lerp(dGrown, dBall, smoothstep(0.52, 0.95, morph));
    }

    float dRest = 1e6;
    [branch]
    switch (shapeId)
    {
    case SHAPE_HAND:        dRest = sdHandShape(rel, L); break;
    case SHAPE_RESIZE_H:
    case SHAPE_RESIZE_V:
    case SHAPE_RESIZE_NWSE:
    case SHAPE_RESIZE_NESW: dRest = sdResizeAxisShape(rel, L, ResizeAxisAngle(shapeId)); break;
    case SHAPE_CROSS:       dRest = sdCrossShape(rel, L); break;
    case SHAPE_MOVEALL:     dRest = sdMoveAllShape(rel, L); break;
    case SHAPE_GRAB:
    case SHAPE_GRABBING:    dRest = sdGrabShape(rel, L, grip); break;
    default:                dRest = sdWaitShape(rel, L, timeSec); break;
    }

    [branch]
    if (morph <= 0.001) return dRest;

    float midPulse = sin(saturate(morph) * PI);
    float targetHeadR = rHead * (1.0 - 0.14 * midPulse);
    float dBall = length(rel) - targetHeadR;
    float mMelt = smoothstep(0.04, 0.86, morph);
    return lerp(dRest, dBall, mMelt);
}

float2 ShapeVisualCenter(int shapeId, float L, float arrowCenterOff)
{
    if (IsArrowLikeShape(shapeId)) return float2(0.18 * L, 0.36 * L) * arrowCenterOff;
    if (shapeId == SHAPE_HAND)     return float2(0.14 * L, 0.44 * L);
    if (shapeId == SHAPE_UPARROW)  return float2(0.0, 0.44 * L);
    return float2(0.0, 0.0);
}

float EvalUnifiedCursorSDF(
    float2 rel,
    float L,
    float rHead,
    float arrowAngle,
    float morph,
    int prevShape,
    int currShape,
    float shapeBlend,
    float curveSpin,
    int cursorStyle,
    float timeSec,
    bool growMode)
{
    [branch]
    if (prevShape != currShape && shapeBlend > 0.001 && shapeBlend < 0.999 &&
        IsResizeShape(prevShape) && IsResizeShape(currShape))
    {
        float ang = LerpSymmetricAxis(ResizeAxisAngle(prevShape), ResizeAxisAngle(currShape), shapeBlend);
        if (growMode && morph > 0.001)
        {
            return sdResizeAxisShapeGrow(rel, L, ang, rHead, morph);
        }
        float dRot = sdResizeAxisShape(rel, L, ang);
        if (morph <= 0.001) return dRot;
        float midPulse = sin(saturate(morph) * PI);
        float targetHeadR = rHead * (1.0 - 0.14 * midPulse);
        return lerp(dRot, length(rel) - targetHeadR, smoothstep(0.04, 0.86, morph));
    }

    [branch]
    if (prevShape != currShape && shapeBlend > 0.001 && shapeBlend < 0.999 &&
        IsPanDirShape(prevShape) && IsPanDirShape(currShape))
    {
        float ang = LerpAngleShortest(PanDirAngle(prevShape), PanDirAngle(currShape), shapeBlend);
        return sdPanDirShape(rel, L, ang, rHead, morph, growMode);
    }

    float grip = (prevShape == SHAPE_GRABBING || currShape == SHAPE_GRABBING) ? 1.0 : 0.0;
    if ((prevShape == SHAPE_GRAB && currShape == SHAPE_GRABBING) ||
        (prevShape == SHAPE_GRABBING && currShape == SHAPE_GRAB))
    {
        grip = lerp((float)(prevShape - SHAPE_GRAB), (float)(currShape - SHAPE_GRAB), shapeBlend);
        prevShape = currShape; // Single parametric hand for both directions.
    }
    bool doBlend = (prevShape != currShape) && (shapeBlend > 0.001) && (shapeBlend < 0.999);
    int singleId = (shapeBlend <= 0.001) ? prevShape : currShape;

    float arrowCenterOff = (cursorStyle >= 2) ? 0.0 : 1.0;
    float2 cPrev = ShapeVisualCenter(prevShape, L, arrowCenterOff);
    float2 cCurr = ShapeVisualCenter(currShape, L, arrowCenterOff);
    float shapePresence = 1.0 - smoothstep(0.10, 0.86, morph);
    float2 centerShift = (cCurr - cPrev) * shapePresence;

    int passCount = doBlend ? 2 : 1;
    float d0 = 1e6, d1 = 1e6;
    [loop]
    for (int k = 0; k < passCount; ++k)
    {
        int sid = doBlend ? ((k == 0) ? prevShape : currShape) : singleId;
        float2 pEval = rel;
        if (doBlend)
        {
            pEval = (k == 0) ? (rel - centerShift * shapeBlend) : (rel + centerShift * (1.0 - shapeBlend));
        }
        float d = EvalSingleShape(sid, pEval, L, rHead, arrowAngle, morph, curveSpin, cursorStyle, timeSec, grip, growMode);
        if (k == 0) d0 = d;
        else d1 = d;
    }

    if (!doBlend) return d0;
    float bridgeBoost = 0.032 * L * sin(shapeBlend * PI) * shapePresence;
    return lerp(d0, d1, shapeBlend) - bridgeBoost;
}
)HLSL";

inline constexpr const char* kSlashHLSL = R"HLSL(
float BladeCoverage(float distancePx, float radius, float alpha, float dpi)
{
    // Soft center and feathered shoulders follow the local trail width. Keep a
    // subpixel floor only at the thin end of the taper.
    float width = max(0.42 * dpi, radius * lerp(0.32, 0.97, slashParams.z));
    float profile = 1.0 - smoothstep(0.0, width + 0.35, distancePx);
    return profile * sqrt(saturate(alpha));
}

// Round the leading edge inside the cursor. Only the trailing half stretches
// along the tangent, merging back into the curved spline's highlight.
float4 SlashLight(float2 rel, float blade, float radius, float dpi)
{
    float2 axis = slashParams.xy;
    float along = dot(rel, axis);
    float across = dot(rel, float2(-axis.y, axis.x));
    float scale = min(radius, 7.0 * dpi);
    float2 q = float2(along / (along < 0.0 ? 1.85 : 0.84), across / 0.63) / scale;
    float d2 = dot(q, q);
    float highlight = 1.0 - smoothstep(0.0, 1.0, d2);
    float glow = 1.0 - smoothstep(0.0, 2.2, d2);
    float core = max(blade, highlight);
    float a = (0.86 * core + 0.14 * glow) * slashParams.z;
    float3 rgb = lerp(trailCoreColor.rgb, float3(1,1,1), 0.30 + 0.65 * core);
    return float4(rgb * a, a);
}
)HLSL";

inline constexpr const char* kFluidCursorHLSL_Part3 = R"HLSL(
float4 ShadeCursor(VSOut inp, int firstSegment, int endSegment)
{
    float masterOpacity = saturate(styleParams.w);
    if (masterOpacity <= 0.002)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }

    // Instance zero draws the cursor and trail. Each spark shades only its own
    // small quad, with no particle loop in the full ribbon's pixel shader.
    [branch]
    if (inp.spark.x > 0.0)
    {
        float2 q = inp.pixPx;
        float radius = inp.spark.y;
        // Soft asymmetric dashes with a rounded highlight and a feathered wake.
        float2 axes = float2(inp.spark.x + radius, radius + 0.45);
        q.x += 0.18 * inp.spark.x;
        q.x *= q.x < 0.0 ? 1.08 : 0.94;
        float2 uv = q / axes;
        float core = 1.0 - smoothstep(0.0, 1.0, dot(uv, uv));
        float2 haloUV = q / (axes + 1.7 * radius);
        float halo = 1.0 - smoothstep(0.0, 1.0, dot(haloUV, haloUV));
        float alpha = (0.74 * core + 0.26 * halo) * inp.spark.z * masterOpacity;
        float3 tint = lerp(trailEdgeColor.rgb, trailCoreColor.rgb, 0.48);
        float3 rgb = lerp(tint, float3(1,1,1), 0.28 + 0.65 * core);
        return float4(rgb * alpha, alpha);
    }

    float2 pix = inp.pixPx;
    float2 head = headState.xy;
    float morph = saturate(headState.z);
    float angle = headState.w;

    float cursorSize = geomParams.x * clickState.x;
    float rHead = geomParams.y;
    float dpi = geomParams.z;
    float showCursor = geomParams.w;

    float heat = variantParams.w;
    float trailPeakOpacity = lerp(styleParams.x, 1.0, 0.82 * heat);
    float glowBoost = styleParams.y;
    int trailCount = (int)styleParams.z;

    int prevShape = (int)round(shapeState.x);
    int currShape = (int)round(shapeState.y);
    float shapeBlend = saturate(shapeState.z);
    float curveSpin = shapeState.w;

    int cursorStyle = (int)round(variantParams.x);
    int trailStyle  = (int)round(variantParams.y);
    float timeSec   = variantParams.z;
    bool growMode   = (morphAnimParams.x < 0.5);

    float ca = cos(angle);
    float sa = sin(angle);
    float2 fwd = float2(ca, sa);

    float arrowCenterStyle = (cursorStyle >= 2) ? 0.0 : 1.0;
    float prevIsArrow = IsArrowLikeShape(prevShape) ? arrowCenterStyle : 0.0;
    float currIsArrow = IsArrowLikeShape(currShape) ? arrowCenterStyle : 0.0;
    float arrowFactor = lerp(prevIsArrow, currIsArrow, shapeBlend);
    float textFactor = lerp(
        (prevShape == SHAPE_IBEAM || prevShape == SHAPE_VERT_TEXT) ? 1.0 : 0.0,
        (currShape == SHAPE_IBEAM || currShape == SHAPE_VERT_TEXT) ? 1.0 : 0.0,
        shapeBlend);

    // ---------------------------------------------------------
    // 1. Evaluate unified cursor SDF + offset shadow SDF in a single [loop]
    // ---------------------------------------------------------
    float dCursor = 1e6;
    float dShadow = 1e6;
    float2 rel = pix - head;
    float maxCursorR = cursorSize * 1.55 + 10.0 * dpi;
    bool nearHead = (showCursor > 0.5) && (dot(rel, rel) <= maxCursorR * maxCursorR);
    float cursorPresence = nearHead ? (1.0 - smoothstep(0.08, 0.85 + 0.14 * textFactor, morph)) : 0.0;
    float rimPresence    = nearHead ? (1.0 - smoothstep(0.04, 0.62 + 0.32 * textFactor, morph)) : 0.0;

    [branch]
    if (nearHead)
    {
        float2 shadowOff = float2(0.0, 1.35 * dpi);
        int evalPasses = (cursorPresence > 0.005) ? 2 : 1;
        [loop]
        for (int p = 0; p < evalPasses; ++p)
        {
            float2 pRel = (p == 0) ? rel : (rel - shadowOff);
            float d = EvalUnifiedCursorSDF(
                pRel, cursorSize, rHead, angle, morph,
                prevShape, currShape, shapeBlend, curveSpin, cursorStyle, timeSec, growMode);
            if (p == 0) {
                dCursor = d;
                if (d >= 6.65 * dpi) break;
            } else dShadow = d;
        }
    }

    // ---------------------------------------------------------
    // 2. Evaluate tapered comet / neon / osu beads / fluid vortex trail field
    // ---------------------------------------------------------
    float trailCoreAlpha = 0.0;
    // Zero on the centerline, one at the edge, independent of DPI and taper.
    float crossTrail = 1.0;
    float trailGlowAlpha = 0.0;
    float dTrailNear = 1e6;
    float trailNearAlpha = 0.0;
    float fluidPhase = 0.0;
    float blade = 0.0;

    float aaTrail = max(0.85, 0.95 * dpi);
    float glowScale = (trailStyle == 1) ? 2.15 : ((trailStyle == 4) ? 2.35 : ((trailStyle == 3) ? 0.85 : 1.35));
    float glowRadius = max(3.6 * dpi, rHead * glowScale);

    float headInset = (showCursor > 0.5)
        ? (1.0 - smoothstep(0.24, 0.86, morph)) * (cursorSize * 0.40) * arrowFactor
        : 0.0;
    if (trailCount >= 2 && headInset > 0.01)
    {
        float totalChord = length(trailNodes[0].xy - trailNodes[min(trailCount - 1, 127)].xy);
        headInset = min(headInset, totalChord * 0.38);
    }
    float headRadScale = (showCursor > 0.5)
        ? lerp(0.58, 1.0, smoothstep(0.10, 0.65, morph))
        : 1.0;

    bool inTrailBox = (trailCount >= 2) &&
                      (pix.x >= trailBounds.x && pix.x <= trailBounds.z &&
                       pix.y >= trailBounds.y && pix.y <= trailBounds.w);

    [branch]
    if (inTrailBox)
    {
        [branch]
        if (trailStyle == 2)
        {
            // Style 2: osu! cursor-trail glowing orb beads along spline
            int nBeads = min(trailCount, 128);
            [loop]
            for (int i = firstSegment; i < min(nBeads, endSegment); ++i)
            {
                float4 nd = trailNodes[i];
                if (slashParams.z > 0.0 && i + 1 < nBeads)
                {
                    float spine = sdSegment(pix, nd.xy, trailNodes[i + 1].xy);
                    blade = max(blade, BladeCoverage(spine, nd.z * 0.65, nd.w, dpi));
                }
                float beadR = nd.z * 1.05;
                float2 dp = pix - nd.xy;
                float maxR = beadR + glowRadius + aaTrail;
                if (abs(dp.x) > maxR || abs(dp.y) > maxR) continue;

                float dBead = length(dp) - beadR;
                crossTrail = min(crossTrail, (dBead + beadR) / max(beadR, 0.5));
                float cov = 1.0 - smoothstep(-aaTrail * 0.5, aaTrail * 1.1, dBead);
                trailCoreAlpha = max(trailCoreAlpha, cov * nd.w);

                float gCov = exp(-max(dBead, 0.0) / max(glowRadius * 0.52, 1.0)) *
                             (1.0 - smoothstep(0.0, glowRadius, dBead));
                trailGlowAlpha = max(trailGlowAlpha, gCov * nd.w);

                if (i < 3 && dBead < dTrailNear)
                {
                    dTrailNear = dBead;
                    trailNearAlpha = nd.w;
                }
            }
        }
        else
        {
            // Styles 0 (Comet), 1 (Neon), 3 (Minimal), 4 (Fluid Iridescent Vortex)
            int segCount = min(trailCount - 1, 127);
            float invSeg = 1.0 / max((float)segCount, 1.0);
            [loop]
            for (int i = firstSegment; i < min(segCount, endSegment); ++i)
            {
                float4 nA = trailNodes[i];
                float4 nB = trailNodes[i + 1];

                if (i == 0)
                {
                    if (growMode)
                    {
                        nA.z *= headRadScale;
                        if (headInset > 0.01)
                        {
                            float2 seg0 = nB.xy - nA.xy;
                            float seg0Len = length(seg0);
                            if (seg0Len > 1e-4)
                            {
                                float2 trailDir = seg0 / seg0Len;
                                float bodyOverlap = saturate(dot(trailDir, -fwd));
                                float effectiveInset = min(headInset * bodyOverlap, seg0Len * 0.85);
                                nA.xy += trailDir * effectiveInset;
                            }
                        }
                    }
                    else if (headInset > 0.01)
                    {
                        nA.xy -= fwd * headInset;
                        nA.z *= headRadScale;
                        if (segCount > 1)
                        {
                            nB.xy -= fwd * (headInset * 0.35);
                        }
                    }
                }

                float fluidPad = (trailStyle == 4) ? (rHead * 0.45) : 0.0;
                float maxR = max(nA.z, nB.z) + glowRadius + aaTrail + fluidPad;
                float2 segMin = min(nA.xy, nB.xy) - maxR;
                float2 segMax = max(nA.xy, nB.xy) + maxR;

                if (pix.x < segMin.x || pix.x > segMax.x || pix.y < segMin.y || pix.y > segMax.y)
                    continue;

                float2 ba = nB.xy - nA.xy;
                float2 pa = pix - nA.xy;
                float baLenSq = max(dot(ba, ba), 1e-5);
                float h = saturate(dot(pa, ba) / baLenSq);

                float rSeg = lerp(nA.z, nB.z, h);
                float aSeg = lerp(nA.w, nB.w, h);
                float2 perpVec = pa - ba * h;
                float dRaw = length(perpVec);
                if (slashParams.z > 0.0)
                    blade = max(blade, BladeCoverage(dRaw, rSeg, aSeg, dpi));

                if (trailStyle == 4)
                {
                    // Analytical fluid curl-ripple along ribbon + iridescent phase
                    float sArc = ((float)i + h) * invSeg;
                    float wave = sin(sArc * 16.0 - timeSec * 7.5 + dRaw * 0.14 / max(dpi, 0.5));
                    rSeg *= (1.0 + 0.24 * wave * (1.0 - sArc * 0.35));
                    float candidateCov = (1.0 - smoothstep(-aaTrail * 0.55, aaTrail * 0.95, dRaw - rSeg)) * aSeg;
                    if (candidateCov >= trailCoreAlpha)
                    {
                        fluidPhase = sArc * 5.2 - timeSec * 2.8 + wave * 0.65;
                    }
                }

                float dSeg = dRaw - rSeg;
                crossTrail = min(crossTrail, dRaw / max(rSeg, 0.5));
                float cov = 1.0 - smoothstep(-aaTrail * 0.55, aaTrail * 0.95, dSeg);
                trailCoreAlpha = max(trailCoreAlpha, cov * aSeg);

                float gCov = exp(-max(dSeg, 0.0) / max(glowRadius * 0.48, 1.0)) *
                             (1.0 - smoothstep(0.0, glowRadius, dSeg));
                trailGlowAlpha = max(trailGlowAlpha, gCov * aSeg);

                if (i < 5 && dSeg < dTrailNear)
                {
                    dTrailNear = dSeg;
                    trailNearAlpha = aSeg;
                }
            }
        }
    }

    // ---------------------------------------------------------
    // 3. Unified Single-Pass Composition (Zero Seams / Zero Double-Alpha!)
    // ---------------------------------------------------------
)HLSL";

inline constexpr const char* kFluidCursorHLSL_Part4 = R"HLSL(
    // A barely visible trail must not instantly replace a thin stem with a full-width disk.
    float dFused = dCursor;
    if (nearHead && trailStyle != 2 && trailNearAlpha > 0.0)
    {
        float joined = smin(dCursor, dTrailNear, sin(morph * PI) * rHead * 0.38);
        float joinWeight = smoothstep(0.0, 0.65, trailNearAlpha) * (1.0 - textFactor) * cursorPresence;
        dFused = lerp(dCursor, joined, joinWeight);
    }

    float aaCursor = max(0.62, 0.70 * dpi);
    float cursorCov = nearHead
        ? (1.0 - smoothstep(-aaCursor * 0.45, aaCursor * 0.85, dFused))
        : 0.0;

    // A short shutter can exhaust its samples before the cursor blooms back.
    // Keep the head through that interval. max() below avoids double opacity.
    float cursorBodyA = cursorCov * lerp(trailPeakOpacity, arrowFillColor.a, cursorPresence);
    float trailBodyA = trailCoreAlpha * trailPeakOpacity;

    float bodyA = saturate(max(trailBodyA, cursorBodyA));

    float3 dynamicTrailCore = trailCoreColor.rgb;
    float3 dynamicTrailEdge = trailEdgeColor.rgb;
    bool hasTrailColor = trailGlowAlpha > 0.0005 || trailCoreAlpha > 0.0005;
    if (trailStyle == 4 && hasTrailColor)
    {
        float3 irid = 0.56 + 0.44 * cos(fluidPhase + float3(0.0, 2.094, 4.188));
        dynamicTrailCore = lerp(trailCoreColor.rgb, irid, 0.78);
        dynamicTrailEdge = lerp(trailEdgeColor.rgb, saturate(irid * 1.15), 0.85);
    }

    // Expand the white center across the local ribbon as speed rises. Preserve
    // the theme on the shoulders instead of washing out the full silhouette.
    float profile = 1.0 - smoothstep(0.15 * heat, 0.32 + 0.68 * heat, crossTrail);
    float3 shoulders = lerp(dynamicTrailCore, dynamicTrailEdge, 0.32 * heat);
    float3 whiteHot = lerp(trailCoreColor.rgb, float3(1, 1, 1), 0.96);
    if (hasTrailColor)
    {
        dynamicTrailCore = lerp(shoulders, whiteHot, heat * profile);
        dynamicTrailEdge = lerp(dynamicTrailEdge, arrowShadowColor.rgb, heat * 0.52);
    }

    float gradT = saturate((rel.y + cursorSize * 0.35) / max(cursorSize * 1.1, 1.0));
    float3 restGradRGB = saturate(lerp(arrowFillColor.rgb * 1.04, arrowFillColor.rgb * 0.91, gradT));
    float colorMix = saturate(cursorCov * cursorPresence);
    float3 bodyRGB = lerp(dynamicTrailCore, restGradRGB, colorMix);

    float3 outRGB = float3(0.0, 0.0, 0.0);
    float outA = 0.0;

    // Layer A: Subtle trail outer contrast edge / luminous neon or fluid halo
    float haloBoost = (trailStyle == 1 || trailStyle == 4) ? (0.60 + glowBoost * 0.95) : (0.38 + glowBoost * 0.85);
    float trailHaloA = saturate(trailGlowAlpha * (trailEdgeColor.a * haloBoost + 0.32 * heat));
    if (trailHaloA > 0.0005)
    {
        outRGB = dynamicTrailEdge * trailHaloA;
        outA = trailHaloA;
    }

    // Layer B: Soft offset drop shadow + Skydive micro-aura under resting cursor shape
    [branch]
    if (nearHead && cursorPresence > 0.005)
    {
        float shadowBlur = 3.1 * dpi;
        float shadowCov = exp(-max(dShadow + 0.35 * dpi, 0.0) / max(shadowBlur * 0.55, 1.0)) *
                          (1.0 - smoothstep(-0.5 * dpi, shadowBlur * 1.5, dShadow));
        float sA = shadowCov * arrowShadowColor.a * cursorPresence;
        if (sA > 0.0005)
        {
            float3 sPremul = arrowShadowColor.rgb * sA;
            outRGB = sPremul + outRGB * (1.0 - sA);
            outA = sA + outA * (1.0 - sA);
        }

        float auraFade = cursorPresence * (0.22 + glowBoost * 0.85);
        if (auraFade > 0.01 && dFused < 8.0 * dpi)
        {
            float auraR = 5.5 * dpi;
            float auraCov = exp(-max(dFused, 0.0) / max(auraR * 0.45, 1.0)) *
                            (1.0 - smoothstep(0.0, auraR, dFused));
            float aA = auraCov * trailEdgeColor.a * auraFade * 0.42;
            if (aA > 0.0005)
            {
                float3 aPremul = trailEdgeColor.rgb * aA;
                outRGB = aPremul + outRGB * (1.0 - aA);
                outA = aA + outA * (1.0 - aA);
            }
        }
    }

    // Layer C: Unified seamless body
    if (bodyA > 0.0005)
    {
        float3 bPremul = bodyRGB * bodyA;
        outRGB = bPremul + outRGB * (1.0 - bodyA);
        outA = bodyA + outA * (1.0 - bodyA);
    }

    [branch]
    if (slashParams.z > 0.0)
    {
        float4 light = SlashLight(rel, blade, rHead, dpi);
        outRGB = light.rgb + outRGB * (1.0 - light.a);
        outA = light.a + outA * (1.0 - light.a);
    }

    // Layer D: Refined contrast rim around resting cursor shape
    // Boost rim width on slender shapes & badges across all 6 themes (Mist/Skydive/Obsidian/Pure/Invert/Custom)
    // so thin stems, rings and badges stay crisp against both light and dark backgrounds.
    if (nearHead && rimPresence > 0.005)
    {
        float prevSlender = (prevShape == SHAPE_IBEAM || prevShape == SHAPE_VERT_TEXT || prevShape == SHAPE_CROSS ||
                             prevShape == SHAPE_WAIT || prevShape == SHAPE_NO ||
                             prevShape == SHAPE_ZOOM_IN || prevShape == SHAPE_ZOOM_OUT ||
                             (IsArrowLikeShape(prevShape) && cursorStyle == 2))
            ? 1.0
            : ((IsResizeShape(prevShape) || IsPanShape(prevShape) || prevShape == SHAPE_MOVEALL || prevShape == SHAPE_UPARROW ||
                prevShape == SHAPE_COL_RESIZE || prevShape == SHAPE_ROW_RESIZE || prevShape == SHAPE_CELL ||
                prevShape == SHAPE_APPSTARTING || prevShape == SHAPE_HELP || prevShape == SHAPE_PIN ||
                prevShape == SHAPE_PERSON || prevShape == SHAPE_COPY || prevShape == SHAPE_ALIAS) ? 0.50 : 0.0);
        float currSlender = (currShape == SHAPE_IBEAM || currShape == SHAPE_VERT_TEXT || currShape == SHAPE_CROSS ||
                             currShape == SHAPE_WAIT || currShape == SHAPE_NO ||
                             currShape == SHAPE_ZOOM_IN || currShape == SHAPE_ZOOM_OUT ||
                             (IsArrowLikeShape(currShape) && cursorStyle == 2))
            ? 1.0
            : ((IsResizeShape(currShape) || IsPanShape(currShape) || currShape == SHAPE_MOVEALL || currShape == SHAPE_UPARROW ||
                currShape == SHAPE_COL_RESIZE || currShape == SHAPE_ROW_RESIZE || currShape == SHAPE_CELL ||
                currShape == SHAPE_APPSTARTING || currShape == SHAPE_HELP || currShape == SHAPE_PIN ||
                currShape == SHAPE_PERSON || currShape == SHAPE_COPY || currShape == SHAPE_ALIAS) ? 0.50 : 0.0);
        float slenderFactor = lerp(prevSlender, currSlender, shapeBlend);
        float highContrastBoost = smoothstep(0.92, 0.98, arrowRimColor.a);
        // Keep interior rim narrow on thin rings/stems so dark fills (Obsidian/Invert) stay crisp on white backgrounds,
        // while extending the rim outward for dark-background readability.
        float rimWidth = (lerp(1.02, 0.92, slenderFactor) + 0.14 * highContrastBoost * (1.0 - 0.65 * slenderFactor)) * dpi;
        float outerExtend = (0.52 * slenderFactor + 0.24 * highContrastBoost) * dpi;
        float rimMask = smoothstep(-rimWidth - aaCursor, -rimWidth * 0.25, dCursor) *
                        (1.0 - smoothstep(-aaCursor * 0.25, aaCursor * 0.72 + outerExtend, dCursor));
        float rimA = rimMask * arrowRimColor.a * rimPresence;
        if (rimA > 0.0005)
        {
            float3 rPremul = arrowRimColor.rgb * rimA;
            outRGB = rPremul + outRGB * (1.0 - rimA);
            outA = rimA + outA * (1.0 - rimA);
        }
    }

    // Layer E: Subtle tactile click ripple
    float pulse = clickState.y;
    if (pulse > 0.001 && pulse < 0.999)
    {
        float ease = 1.0 - pow(1.0 - pulse, 3.0);
        float ringR = lerp(cursorSize * 0.22, cursorSize * 1.15, ease);
        float ringDist = abs(length(pix - clickState.zw) - ringR) - (0.75 * dpi);
        float ringCov = 1.0 - smoothstep(-0.6 * dpi, 0.9 * dpi, ringDist);
        float ringA = ringCov * (1.0 - pulse) * (1.0 - pulse) * 0.34;
        if (ringA > 0.0005)
        {
            float3 cPremul = trailCoreColor.rgb * ringA;
            outRGB = cPremul + outRGB * (1.0 - ringA);
            outA = ringA + outA * (1.0 - ringA);
        }
    }

    outRGB *= masterOpacity;
    outA = saturate(outA * masterOpacity);
    outRGB = min(max(outRGB, 0.0), outA);
    return float4(outRGB, outA);
}

float4 PSMain(VSOut inp) : SV_TARGET
{
    return ShadeCursor(inp, 0, 128);
}
)HLSL";

// Four groups per occupied cell. Pack cells back-to-back so even a long diagonal
// sweep only needs a readback of the shaded pixels, not the desktop rectangle.
inline constexpr const char* kTileComputeHLSL = R"HLSL(
StructuredBuffer<uint4> work : register(t0); // x,y in target; [first,end) segment indices
RWStructuredBuffer<uint> pixels : register(u0);

[numthreads(16, 4, 1)]
void CSMain(uint3 group : SV_GroupID, uint3 local : SV_GroupThreadID, uint index : SV_GroupIndex)
{
    uint4 tile = work[group.x];
    VSOut input = (VSOut)0;
    input.pixPx = float2(tile.xy + uint2(local.x, local.y + group.y * 4)) + 0.5;
    float4 color = ShadeCursor(input, int(tile.z), int(tile.w));
    uint4 p = (uint4)(saturate(color.bgra) * 255.0 + 0.5);
    pixels[group.x * 256 + group.y * 64 + index] = p.x | (p.y << 8) | (p.z << 16) | (p.w << 24);
}
)HLSL";

inline std::string GetFluidCursorHLSL() {
    std::string src(kFluidCursorHLSL_Part1);
    src += kGrabHLSL;
    src += kFluidCursorHLSL_Part2;
    src += kExtraShapesHLSL;
    src += kExtraShapesHLSL_PanEdge;
    src += kExtraShapesHLSL_PartB;
    src += kSlashHLSL;
    src += kFluidCursorHLSL_Part3;
    src += kFluidCursorHLSL_Part4;
    return src;
}

} // namespace fc
