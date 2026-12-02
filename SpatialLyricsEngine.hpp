#pragma once
// SpatialLyricsEngine.hpp - Real-time 3D spatial lyrics renderer for ShaderOverlay.
// Pipeline (zero game injection, zero neural networks):
//   1. Direct2D 1.1 / DirectWrite offscreen karaoke surface (word-level sweep + lift)
//   2. HLSL Compute Shaders (cs_5_0) at downsampled analysis resolution (<=320x180):
//        - CS_Downsample:       box-filtered perceptual luma + chroma saturation
//        - CS_OpticalFlow:      5x5 Lucas-Kanade dense optical flow + Sobel + confidence
//        - CS_VisualOdometry:   parallel groupshared reduction -> camera yaw/pitch/roll/zoom
//        - CS_PseudoDepthHud:   motion parallax + Sobel/contrast + perspective prior + static HUD masking
//        - CS_BilateralDepth:   flow-reprojected joint bilateral edge-preserving depth filter
//   3. Spring-damper 3D camera inertia integrator (async ping-pong staging readback, zero GPU stall)
//   4. 3D perspective-projected subdivided curved lyric plane with depth & HUD occlusion compositing

#include "LinerLyricsBridge.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
  #include <d3d11.h>
  #include <dxgi1_2.h>
  #include <d3dcompiler.h>
  #include <d2d1_1.h>
  #include <dwrite.h>
  #include <wrl/client.h>

  #ifdef _MSC_VER
    #pragma comment(lib, "d2d1.lib")
    #pragma comment(lib, "dwrite.lib")
  #endif
#endif

namespace spatial {

struct SpatialParams {
    bool  enabled     = true;
    float depthPlane  = 0.52f;  // 0.10 (near camera) .. 0.95 (far background)
    float occlusion   = 0.78f;  // 0.00 (always on top) .. 1.00 (full foreground occlusion)
    float inertia     = 1.00f;  // 0.00 (locked to HUD) .. 2.00 (strong 3D camera inertia)
    float tiltDeg     = 6.0f;   // -30 .. +30 deg 3D pitch angle
    float scale       = 1.00f;  // 0.50 .. 1.80 spatial scale
    float anchorY     = 0.18f;  // -0.45 .. +0.45 vertical placement (+ = upper sky, - = lower)
    float opacity     = 0.92f;  // 0.15 .. 1.00
    bool  hudMask     = true;   // protect static game HUD from lyrics & odometry
    bool  debugView   = false;  // corner PIP: pseudo-depth + optical flow + HUD mask
};

struct VisualOdometrySample {
    float meanFlowX   = 0.0f;   // analysis px/frame
    float meanFlowY   = 0.0f;
    float divergence  = 0.0f;   // >0 zooming in / moving forward
    float curl        = 0.0f;   // rotational roll flow
    float motionMag   = 0.0f;   // mean flow speed (scene movement energy)
    float validRatio  = 0.0f;   // fraction of valid non-HUD textured pixels
};

// ---------------------------------------------------------------- 3D camera inertia + matrix math
struct Mat4 {
    float m[16] = {}; // row-major (v_out = v_in * M); transposed when uploaded to HLSL column_major cbuffer
};

inline Mat4 Mat4Identity() {
    Mat4 r{};
    r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.0f;
    return r;
}

inline Mat4 Mat4Mul(const Mat4& a, const Mat4& b) {
    Mat4 r{};
    for (int row = 0; row < 4; ++row) {
        for (int col = 0; col < 4; ++col) {
            float s = 0.0f;
            for (int k = 0; k < 4; ++k) s += a.m[row * 4 + k] * b.m[k * 4 + col];
            r.m[row * 4 + col] = s;
        }
    }
    return r;
}

inline Mat4 Mat4Transpose(const Mat4& a) {
    Mat4 r{};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            r.m[i * 4 + j] = a.m[j * 4 + i];
    return r;
}

inline Mat4 Mat4Translation(float x, float y, float z) {
    Mat4 r = Mat4Identity();
    r.m[12] = x; r.m[13] = y; r.m[14] = z;
    return r;
}

inline Mat4 Mat4RotX(float a) {
    Mat4 r = Mat4Identity();
    float c = std::cos(a), s = std::sin(a);
    r.m[5] = c;  r.m[6] = s;
    r.m[9] = -s; r.m[10] = c;
    return r;
}

inline Mat4 Mat4RotY(float a) {
    Mat4 r = Mat4Identity();
    float c = std::cos(a), s = std::sin(a);
    r.m[0] = c; r.m[2] = -s;
    r.m[8] = s; r.m[10] = c;
    return r;
}

inline Mat4 Mat4RotZ(float a) {
    Mat4 r = Mat4Identity();
    float c = std::cos(a), s = std::sin(a);
    r.m[0] = c;  r.m[1] = s;
    r.m[4] = -s; r.m[5] = c;
    return r;
}

// Left-handed Direct3D perspective projection (Z mapped to [0, 1])
inline Mat4 Mat4PerspectiveLH(float fovYRad, float aspect, float zn, float zf) {
    Mat4 r{};
    float ys = 1.0f / std::tan(fovYRad * 0.5f);
    float xs = ys / std::max(0.25f, aspect);
    r.m[0]  = xs;
    r.m[5]  = ys;
    r.m[10] = zf / (zf - zn);
    r.m[11] = 1.0f;
    r.m[14] = (-zn * zf) / (zf - zn);
    return r;
}

class CameraInertiaModel {
public:
    float yaw = 0.0f,    yawVel = 0.0f;
    float pitch = 0.0f,  pitchVel = 0.0f;
    float roll = 0.0f,   rollVel = 0.0f;
    float zShift = 0.0f, zVel = 0.0f;
    float swayX = 0.0f,  swayY = 0.0f;

    void Reset() {
        yaw = yawVel = pitch = pitchVel = roll = rollVel = zShift = zVel = swayX = swayY = 0.0f;
    }

    void Step(const VisualOdometrySample& vo, float dtSec, float inertiaGain) {
        dtSec = std::max(0.001f, std::min(0.05f, dtSec));
        float gain = std::max(0.0f, std::min(2.5f, inertiaGain));

        float conf = std::max(0.0f, std::min(1.0f, vo.validRatio * 3.0f));
        float impYaw   =  vo.meanFlowX * 0.095f * gain * conf;
        float impPitch = -vo.meanFlowY * 0.075f * gain * conf;
        float impRoll  = (vo.curl * 0.14f + vo.meanFlowX * 0.022f) * gain * conf;
        float impZ     = -vo.divergence * 0.24f * gain * conf;

        auto integrate = [dtSec](float& x, float& v, float impulse, float omega, float zeta, float lim) {
            v += impulse * 32.0f * dtSec;
            float acc = -omega * omega * x - 2.0f * zeta * omega * v;
            v += acc * dtSec;
            x += v * dtSec;
            if (x > lim)  { x = lim;  if (v > 0) v *= 0.2f; }
            if (x < -lim) { x = -lim; if (v < 0) v *= 0.2f; }
        };

        integrate(yaw,    yawVel,   impYaw,   7.2f, 0.86f, 0.34f);
        integrate(pitch,  pitchVel, impPitch, 7.6f, 0.88f, 0.24f);
        integrate(roll,   rollVel,  impRoll,  8.5f, 0.90f, 0.16f);
        integrate(zShift, zVel,     impZ,     6.0f, 0.90f, 0.45f);

        swayX = yaw * 0.55f;
        swayY = pitch * 0.42f;
    }

    Mat4 BuildMVP(const SpatialParams& p, float aspect, float& outWorldZ) const {
        float baseZ = 1.15f + std::max(0.10f, std::min(0.95f, p.depthPlane)) * 3.60f;
        float worldZ = std::max(0.95f, baseZ + zShift);
        outWorldZ = worldZ;

        float depthScale = (worldZ / 2.65f) * p.scale;
        float tiltRad = p.tiltDeg * 0.0174532925f;

        Mat4 rotPlane = Mat4Mul(Mat4RotX(tiltRad + pitch * 0.65f),
                        Mat4Mul(Mat4RotY(yaw * 1.15f), Mat4RotZ(roll * 0.85f)));

        float posX = swayX * worldZ * 0.38f;
        float posY = (p.anchorY * worldZ * 0.72f) + (swayY * worldZ * 0.30f);

        Mat4 scaleM = Mat4Identity();
        scaleM.m[0]  = 1.55f * depthScale;
        scaleM.m[5]  = 0.45f * depthScale;
        scaleM.m[10] = depthScale;

        Mat4 model = Mat4Mul(scaleM, Mat4Mul(rotPlane, Mat4Translation(posX, posY, worldZ)));
        Mat4 proj  = Mat4PerspectiveLH(60.0f * 0.0174532925f, aspect, 0.1f, 30.0f);
        return Mat4Mul(model, proj);
    }
};

#ifdef _WIN32
// ---------------------------------------------------------------- HLSL Compute Shaders (separate units, zero register overlap)
static const char* kCSDownsampleHLSL = R"(
cbuffer AnalysisCB : register(b0) {
    uint2  anSize;
    float2 invAnSize;
    float2 camFlow;
    float  camDiv;
    float  camCurl;
    float  camMotion;
    float  hudMaskOn;
    float  temporalAlpha;
    float  pad0;
};
Texture2D<float4>   srcColor : register(t0);
SamplerState        linSmp   : register(s0);
RWTexture2D<float2> lumaOut  : register(u0);

static const float3 LUMA_W = float3(0.2126, 0.7152, 0.0722);

[numthreads(16, 16, 1)]
void CS_Downsample(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= anSize.x || dtid.y >= anSize.y) return;
    float2 uv = (float2(dtid.xy) + 0.5) * invAnSize;
    float2 o  = invAnSize * 0.35;
    float3 c0 = srcColor.SampleLevel(linSmp, uv + float2(-o.x, -o.y), 0).rgb;
    float3 c1 = srcColor.SampleLevel(linSmp, uv + float2( o.x, -o.y), 0).rgb;
    float3 c2 = srcColor.SampleLevel(linSmp, uv + float2(-o.x,  o.y), 0).rgb;
    float3 c3 = srcColor.SampleLevel(linSmp, uv + float2( o.x,  o.y), 0).rgb;
    float3 c  = 0.25 * (c0 + c1 + c2 + c3);
    float luma = dot(c, LUMA_W);
    float sat  = max(c.r, max(c.g, c.b)) - min(c.r, min(c.g, c.b));
    lumaOut[dtid.xy] = float2(luma, sat);
}
)";

static const char* kCSOpticalFlowHLSL = R"(
cbuffer AnalysisCB : register(b0) {
    uint2  anSize;
    float2 invAnSize;
    float2 camFlow;
    float  camDiv;
    float  camCurl;
    float  camMotion;
    float  hudMaskOn;
    float  temporalAlpha;
    float  pad0;
};
Texture2D<float2>   lumaCurrIn : register(t0);
Texture2D<float2>   lumaPrevIn : register(t1);
Texture2D<float4>   flowPrevIn : register(t2);
RWTexture2D<float4> flowOut    : register(u0);

int2 ClampAn(int2 p) { return clamp(p, int2(0, 0), int2(anSize) - 1); }

[numthreads(16, 16, 1)]
void CS_OpticalFlow(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= anSize.x || dtid.y >= anSize.y) return;
    int2 p = int2(dtid.xy);

    float sxx = 0.0, syy = 0.0, sxy = 0.0, sxt = 0.0, syt = 0.0;
    float centerSobel = 0.0;
    float centerIt = 0.0;

    [unroll]
    for (int dy = -2; dy <= 2; ++dy) {
        [unroll]
        for (int dx = -2; dx <= 2; ++dx) {
            int2 q = ClampAn(p + int2(dx, dy));
            float w = exp(-0.18 * float(dx * dx + dy * dy));

            float tl = lumaCurrIn[ClampAn(q + int2(-1, -1))].x;
            float tc = lumaCurrIn[ClampAn(q + int2( 0, -1))].x;
            float tr = lumaCurrIn[ClampAn(q + int2( 1, -1))].x;
            float ml = lumaCurrIn[ClampAn(q + int2(-1,  0))].x;
            float mc = lumaCurrIn[q].x;
            float mr = lumaCurrIn[ClampAn(q + int2( 1,  0))].x;
            float bl = lumaCurrIn[ClampAn(q + int2(-1,  1))].x;
            float bc = lumaCurrIn[ClampAn(q + int2( 0,  1))].x;
            float br = lumaCurrIn[ClampAn(q + int2( 1,  1))].x;

            float ix = (-tl + tr - 2.0 * ml + 2.0 * mr - bl + br) * 0.25;
            float iy = (-tl - 2.0 * tc - tr + bl + 2.0 * bc + br) * 0.25;
            float it = mc - lumaPrevIn[q].x;

            if (dx == 0 && dy == 0) {
                centerSobel = sqrt(ix * ix + iy * iy);
                centerIt = abs(it);
            }

            sxx += w * ix * ix;
            syy += w * iy * iy;
            sxy += w * ix * iy;
            sxt += w * ix * it;
            syt += w * iy * it;
        }
    }

    float trc = sxx + syy;
    float disc = sqrt(max(0.0, (sxx - syy) * (sxx - syy) + 4.0 * sxy * sxy));
    float lambdaMin = 0.5 * (trc - disc);
    float conf = saturate((lambdaMin - 0.00045) * 45.0);

    float eps = 0.0025;
    float a = sxx + eps;
    float d = syy + eps;
    float det = a * d - sxy * sxy;
    float2 flow = float2(0.0, 0.0);
    if (det > 1e-6) {
        flow.x = (-d * sxt + sxy * syt) / det;
        flow.y = ( sxy * sxt - a * syt) / det;
    }
    float mag = length(flow);
    if (mag > 6.0) flow *= (6.0 / mag);
    flow *= conf;

    float4 prev = flowPrevIn[p];
    float blend = (centerIt > 0.16) ? 0.85 : 0.45;
    float2 smoothFlow = lerp(prev.xy, flow, blend);

    flowOut[dtid.xy] = float4(smoothFlow, conf, saturate(centerSobel * 2.4));
}
)";

static const char* kCSVisualOdometryHLSL = R"(
cbuffer AnalysisCB : register(b0) {
    uint2  anSize;
    float2 invAnSize;
    float2 camFlow;
    float  camDiv;
    float  camCurl;
    float  camMotion;
    float  hudMaskOn;
    float  temporalAlpha;
    float  pad0;
};
Texture2D<float4> flowCurrIn : register(t0);
Texture2D<float>  hudPrevIn  : register(t1);
RWBuffer<int>     voAccum    : register(u0);

groupshared int gsVO[6];

[numthreads(16, 16, 1)]
void CS_VisualOdometry(uint3 dtid : SV_DispatchThreadID, uint gidx : SV_GroupIndex) {
    if (gidx < 6) gsVO[gidx] = 0;
    GroupMemoryBarrierWithGroupSync();

    if (dtid.x < anSize.x && dtid.y < anSize.y) {
        float2 uv = (float2(dtid.xy) + 0.5) * invAnSize;
        if (uv.x > 0.08 && uv.x < 0.92 && uv.y > 0.08 && uv.y < 0.92) {
            float4 fl = flowCurrIn[dtid.xy];
            float hud = hudPrevIn[dtid.xy];
            if (fl.z > 0.22 && (hudMaskOn < 0.5 || hud < 0.45)) {
                float2 p = uv - 0.5;
                float r2 = dot(p, p) + 0.08;
                float div  = dot(fl.xy, p) / r2;
                float curl = (p.x * fl.y - p.y * fl.x) / r2;
                float spd  = length(fl.xy);
                InterlockedAdd(gsVO[0], (int)round(fl.x * 256.0));
                InterlockedAdd(gsVO[1], (int)round(fl.y * 256.0));
                InterlockedAdd(gsVO[2], 1);
                InterlockedAdd(gsVO[3], (int)round(div * 256.0));
                InterlockedAdd(gsVO[4], (int)round(curl * 256.0));
                InterlockedAdd(gsVO[5], (int)round(spd * 256.0));
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (gidx < 6 && gsVO[gidx] != 0) {
        InterlockedAdd(voAccum[gidx], gsVO[gidx]);
    }
}
)";

static const char* kCSPseudoDepthHLSL = R"(
cbuffer AnalysisCB : register(b0) {
    uint2  anSize;
    float2 invAnSize;
    float2 camFlow;
    float  camDiv;
    float  camCurl;
    float  camMotion;
    float  hudMaskOn;
    float  temporalAlpha;
    float  pad0;
};
Texture2D<float2>   lumaCurrIn : register(t0);
Texture2D<float2>   lumaPrevIn : register(t1);
Texture2D<float4>   flowCurrIn : register(t2);
Texture2D<float>    hudPrevIn  : register(t3);
RWTexture2D<float2> depthOut   : register(u0);
RWTexture2D<float>  hudOut     : register(u1);

int2 ClampAn(int2 p) { return clamp(p, int2(0, 0), int2(anSize) - 1); }

[numthreads(16, 16, 1)]
void CS_PseudoDepthHud(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= anSize.x || dtid.y >= anSize.y) return;
    int2 q = int2(dtid.xy);
    float2 uv = (float2(q) + 0.5) * invAnSize;

    float2 lsCurr  = lumaCurrIn[q];
    float2 lsPrev  = lumaPrevIn[q];
    float4 fl      = flowCurrIn[q];
    float  prevHud = hudPrevIn[q];

    float it    = abs(lsCurr.x - lsPrev.x);
    float sobel = fl.w;
    float conf  = fl.z;
    float2 flow = fl.xy;

    // 1. Static HUD detection (edges/corners/reticle that remain still while camera moves)
    float borderX = max(smoothstep(0.18, 0.04, uv.x), smoothstep(0.82, 0.96, uv.x));
    float borderY = max(smoothstep(0.16, 0.04, uv.y), smoothstep(0.82, 0.95, uv.y));
    float reticle = smoothstep(0.032, 0.008, length(uv - 0.5));
    float uiZone  = saturate(max(max(borderX, borderY), reticle));

    float hudPersist  = prevHud;
    float sceneMoving = smoothstep(0.18, 0.65, camMotion);
    float pixelStill  = smoothstep(0.022, 0.005, it) * smoothstep(0.28, 0.05, length(flow));
    float crispEdge   = smoothstep(0.10, 0.35, sobel);

    if (hudMaskOn > 0.5) {
        if (sceneMoving > 0.1 && pixelStill > 0.5 && (uiZone > 0.15 || crispEdge > 0.45)) {
            hudPersist = saturate(hudPersist + (0.045 + 0.065 * uiZone) * sceneMoving);
        } else if (it > 0.032 || length(flow) > 0.45) {
            hudPersist *= 0.72;
        } else {
            hudPersist *= 0.992;
        }
    } else {
        hudPersist = 0.0;
    }
    hudOut[q] = hudPersist;
    float hudMask = smoothstep(0.28, 0.72, hudPersist);

    // 2. Motion Parallax Depth (residual flow after removing global camera rotation/zoom)
    float2 p = uv - 0.5;
    float2 predBgFlow = camFlow + camDiv * p + camCurl * float2(-p.y, p.x);
    float parallax = length(flow - predBgFlow);
    float depthParallax = 1.0 - saturate(parallax * 0.48) * conf;

    // 3. Sobel + Local Contrast / Sky Haze Heuristic
    float lMean = 0.0, lSq = 0.0, eSum = 0.0;
    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            int2 qq = ClampAn(q + int2(dx, dy));
            float lv = lumaCurrIn[qq].x;
            lMean += lv;
            lSq   += lv * lv;
            eSum  += flowCurrIn[qq].w;
        }
    }
    lMean /= 9.0;
    float localStd = sqrt(max(0.0, lSq / 9.0 - lMean * lMean));
    float edgeDensity = eSum / 9.0;
    float skyLikelihood = smoothstep(0.55, 0.12, uv.y) * smoothstep(0.22, 0.03, edgeDensity) *
                          smoothstep(0.25, 0.62, lMean);
    float fgContrast = saturate(edgeDensity * 1.15 + localStd * 2.4 + lsCurr.y * 0.35);
    float depthHeuristic = saturate(0.72 - fgContrast * 0.56 + skyLikelihood * 0.35);

    // 4. Perspective Ground & Lower-Center Viewmodel Prior
    float perspPrior = lerp(0.84, 0.24, pow(uv.y, 1.25));
    float viewmodelBias = smoothstep(0.45, 0.92, uv.y) * smoothstep(0.38, 0.06, abs(uv.x - 0.5));
    perspPrior = saturate(perspPrior - viewmodelBias * 0.22);

    // 5. Adaptive Fusion
    float parallaxW = saturate(camMotion * 0.85) * conf * 0.55;
    float depth = lerp(lerp(perspPrior, depthHeuristic, 0.62), depthParallax, parallaxW);
    depth = lerp(depth, 0.02, hudMask);

    depthOut[q] = float2(saturate(depth), hudMask);
}
)";

static const char* kCSBilateralDepthHLSL = R"(
cbuffer AnalysisCB : register(b0) {
    uint2  anSize;
    float2 invAnSize;
    float2 camFlow;
    float  camDiv;
    float  camCurl;
    float  camMotion;
    float  hudMaskOn;
    float  temporalAlpha;
    float  pad0;
};
Texture2D<float2>   depthRawIn  : register(t0);
Texture2D<float2>   depthPrevIn : register(t1);
Texture2D<float2>   lumaGuide   : register(t2);
Texture2D<float4>   flowGuide   : register(t3);
SamplerState        linSmp      : register(s0);
RWTexture2D<float2> depthOut    : register(u0);

int2 ClampAn(int2 p) { return clamp(p, int2(0, 0), int2(anSize) - 1); }

[numthreads(16, 16, 1)]
void CS_BilateralDepth(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= anSize.x || dtid.y >= anSize.y) return;
    int2 q = int2(dtid.xy);
    float centerLuma = lumaGuide[q].x;
    float2 centerDH  = depthRawIn[q];

    float sumD = 0.0, sumH = 0.0, sumW = 0.0;
    [unroll]
    for (int dy = -2; dy <= 2; ++dy) {
        [unroll]
        for (int dx = -2; dx <= 2; ++dx) {
            int2 qq = ClampAn(q + int2(dx, dy));
            float dl = lumaGuide[qq].x - centerLuma;
            float wSpatial = exp(-0.22 * float(dx * dx + dy * dy));
            float wRange   = exp(-dl * dl * 48.0);
            float w = wSpatial * wRange;
            float2 dh = depthRawIn[qq];
            sumD += dh.x * w;
            sumH += dh.y * w;
            sumW += w;
        }
    }
    float2 filt = (sumW > 1e-5) ? float2(sumD / sumW, sumH / sumW) : centerDH;

    float2 fl = flowGuide[q].xy;
    float2 prevUv = (float2(q) + 0.5 - fl) * invAnSize;
    float2 prevDH = depthPrevIn.SampleLevel(linSmp, saturate(prevUv), 0);
    float  inBounds = (prevUv.x >= 0.0 && prevUv.x <= 1.0 && prevUv.y >= 0.0 && prevUv.y <= 1.0) ? 1.0 : 0.0;
    float  alpha = lerp(1.0, temporalAlpha, inBounds);
    if (abs(filt.x - prevDH.x) > 0.22) alpha = max(alpha, 0.55);

    float2 finalDH = lerp(prevDH, filt, alpha);
    depthOut[q] = float2(saturate(finalDH.x), saturate(finalDH.y));
}
)";

static const char* kSpatialCompositeHLSL = R"(
cbuffer CompositeCB : register(b0) {
    float4x4 mvp;
    float2   invViewport;
    float    lyricDepth;
    float    occlusionStrength;
    float    opacity;
    float    hudMaskOn;
    float    curvature;
    float    pad;
};

Texture2D<float4> lyricsTex : register(t0);
Texture2D<float2> depthTex  : register(t1);
Texture2D<float4> sceneTex  : register(t2);
Texture2D<float4> flowTex   : register(t3);
SamplerState      linSmp    : register(s0);

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

static const uint GRID_X = 16;
static const uint GRID_Y = 4;

VSOut VS_SpatialLyrics(uint vid : SV_VertexID) {
    uint cell = vid / 6;
    uint corner = vid % 6;
    uint cx = cell % GRID_X;
    uint cy = cell / GRID_X;

    static const uint2 kOff[6] = {
        uint2(0, 0), uint2(1, 0), uint2(0, 1),
        uint2(1, 0), uint2(1, 1), uint2(0, 1)
    };
    uint2 gp = uint2(cx, cy) + kOff[corner];
    float2 uv = float2(gp) / float2(GRID_X, GRID_Y);

    float lx = uv.x * 2.0 - 1.0;
    float ly = 1.0 - uv.y * 2.0;
    float lz = -curvature * (lx * lx);

    VSOut o;
    o.pos = mul(float4(lx, ly, lz, 1.0), mvp);
    o.uv  = uv;
    return o;
}

float4 PS_SpatialLyrics(VSOut i) : SV_Target {
    float4 txt = lyricsTex.Sample(linSmp, i.uv);
    if (txt.a < 0.003) discard;

    float2 scrUv = saturate(i.pos.xy * invViewport);
    float2 dh = depthTex.SampleLevel(linSmp, scrUv, 0);
    float sceneDepth = dh.x;
    float hudMask    = dh.y;

    float depthDiff = lyricDepth - sceneDepth;
    float worldOcc  = smoothstep(-0.045, 0.115, depthDiff) * occlusionStrength;
    float hudOcc    = (hudMaskOn > 0.5) ? smoothstep(0.22, 0.62, hudMask) : 0.0;
    float vis       = saturate(1.0 - max(worldOcc * 0.90, hudOcc * 0.97));

    float3 bg = sceneTex.SampleLevel(linSmp, scrUv, 0).rgb;
    float bgLuma = dot(bg, float3(0.2126, 0.7152, 0.0722));
    float3 tint = lerp(float3(1.0, 1.0, 1.0), saturate(bg * 0.45 + 0.72), lyricDepth * 0.22);
    float edgeFade = smoothstep(0.0, 0.04, i.uv.x) * smoothstep(1.0, 0.96, i.uv.x) *
                     smoothstep(0.0, 0.08, i.uv.y) * smoothstep(1.0, 0.92, i.uv.y);

    float finalAlpha = vis * opacity * edgeFade;
    float boost = lerp(1.04, 0.96, bgLuma);
    return float4(txt.rgb * tint * boost * finalAlpha, txt.a * finalAlpha);
}

VSOut VS_DebugPip(uint vid : SV_VertexID) {
    static const float2 kUv[6] = {
        float2(0,0), float2(1,0), float2(0,1),
        float2(1,0), float2(1,1), float2(0,1)
    };
    float2 uv = kUv[vid % 6];
    float2 ndc = float2(lerp(0.42, 0.96, uv.x), lerp(-0.41, -0.95, uv.y));
    VSOut o;
    o.pos = float4(ndc, 0.0, 1.0);
    o.uv  = uv;
    return o;
}

float3 DepthHeatmap(float d) {
    float3 nearC = float3(1.00, 0.34, 0.16);
    float3 midC  = float3(0.12, 0.85, 0.78);
    float3 farC  = float3(0.11, 0.16, 0.42);
    return (d < 0.5) ? lerp(nearC, midC, d * 2.0) : lerp(midC, farC, (d - 0.5) * 2.0);
}

float4 PS_DebugPip(VSOut i) : SV_Target {
    if (i.uv.x < 0.008 || i.uv.x > 0.992 || i.uv.y < 0.012 || i.uv.y > 0.988)
        return float4(0.9, 0.9, 0.9, 0.85);

    float2 dh = depthTex.SampleLevel(linSmp, i.uv, 0);
    float4 fl = flowTex.SampleLevel(linSmp, i.uv, 0);

    float3 col = DepthHeatmap(dh.x);
    float slice = smoothstep(0.025, 0.0, abs(dh.x - lyricDepth));
    col = lerp(col, float3(1.0, 1.0, 1.0), slice * 0.85);
    col += float3(0.15, 0.35, 0.45) * saturate(length(fl.xy) * 0.25);
    col = lerp(col, float3(0.95, 0.18, 0.85), saturate(dh.y) * 0.85);
    return float4(col * 0.88, 0.88);
}
)";

// ---------------------------------------------------------------- D3D11 + D2D1 Spatial Engine
class SpatialLyricsEngine {
public:
    static constexpr UINT kTexW = 1440;
    static constexpr UINT kTexH = 420;

    bool Init(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
        if (!dev || !ctx) return false;
        dev_ = dev;
        ctx_ = ctx;

        if (!InitShaders()) return false;
        if (!InitStatesAndBuffers()) return false;
        if (!InitD2D()) return false;

        lastTick_ = std::chrono::steady_clock::now();
        ready_ = true;
        return true;
    }

    void Shutdown() {
        ready_ = false;
        d2dTarget_.Reset(); d2dCtx_.Reset(); d2dDev_.Reset(); d2dFactory_.Reset();
        dwFactory_.Reset(); fmtMain_.Reset(); fmtSub_.Reset(); fmtMeta_.Reset();
        lyricsSrv_.Reset(); lyricsTex_.Reset();
        for (int i = 0; i < 2; ++i) {
            lumaTex_[i].Reset(); lumaSrv_[i].Reset(); lumaUav_[i].Reset();
            flowTex_[i].Reset(); flowSrv_[i].Reset(); flowUav_[i].Reset();
            hudTex_[i].Reset();  hudSrv_[i].Reset();  hudUav_[i].Reset();
            depthSmoothTex_[i].Reset(); depthSmoothSrv_[i].Reset(); depthSmoothUav_[i].Reset();
            voStaging_[i].Reset();
        }
        depthRawTex_.Reset(); depthRawSrv_.Reset(); depthRawUav_.Reset();
        voBuf_.Reset(); voUav_.Reset();
        csDown_.Reset(); csFlow_.Reset(); csVO_.Reset(); csDepth_.Reset(); csBilat_.Reset();
        vsLyrics_.Reset(); psLyrics_.Reset(); vsDebug_.Reset(); psDebug_.Reset();
        cbAnalysis_.Reset(); cbComposite_.Reset();
        linSmp_.Reset(); blendPremul_.Reset(); rsNoCull_.Reset();
        dev_.Reset(); ctx_.Reset();
    }

    bool IsReady() const { return ready_; }
    VisualOdometrySample LastVO() const { return lastVO_; }

    void UpdateAndRender(ID3D11ShaderResourceView* gameSceneSrv,
                         ID3D11RenderTargetView* targetRtv,
                         int outW, int outH,
                         const liner::LyricsSnapshot& snap,
                         const SpatialParams& params) {
        if (!ready_ || !params.enabled || !gameSceneSrv || !targetRtv || outW < 64 || outH < 64)
            return;

        auto now = std::chrono::steady_clock::now();
        float dtSec = (float)std::chrono::duration<double>(now - lastTick_).count();
        lastTick_ = now;
        if (dtSec <= 0.0f || dtSec > 0.25f) dtSec = 0.016f;

        UINT anW = 320;
        UINT anH = (UINT)std::max(90, std::min(180, (int)std::lround(320.0 * outH / std::max(1, outW))));
        EnsureAnalysisResources(anW, anH);

        RunComputePipeline(gameSceneSrv, params.hudMask);
        inertia_.Step(lastVO_, dtSec, params.inertia);

        bool hasContent = (!snap.activeLine.empty() || !snap.trackTitle.empty());
        if (hasContent) {
            UpdateLyricsTextureD2D(snap);
            CompositeSpatialLyrics(gameSceneSrv, targetRtv, outW, outH, params);
        }

        if (params.debugView) {
            CompositeDebugPip(targetRtv, outW, outH, params);
        }
    }

private:
    struct AnalysisCB {
        uint32_t anW, anH;
        float invAnW, invAnH;
        float camFlowX, camFlowY;
        float camDiv, camCurl;
        float camMotion, hudMaskOn, temporalAlpha, pad0;
    };

    struct CompositeCB {
        float mvp[16];
        float invW, invH;
        float lyricDepth, occlusionStrength;
        float opacity, hudMaskOn, curvature, pad;
    };

    bool ready_ = false;
    UINT anW_ = 0, anH_ = 0;
    int ping_ = 0;
    uint64_t frameIdx_ = 0;
    std::chrono::steady_clock::time_point lastTick_{};
    VisualOdometrySample lastVO_{};
    CameraInertiaModel inertia_{};

    std::wstring lastActiveLine_, lastPrevLine_, lastNextLine_, lastTrackTitle_;
    int64_t lastRenderPosMs_ = -1;
    std::chrono::steady_clock::time_point lastD2dPaint_{};

    Microsoft::WRL::ComPtr<ID3D11Device>        dev_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx_;

    Microsoft::WRL::ComPtr<ID3D11ComputeShader> csDown_, csFlow_, csVO_, csDepth_, csBilat_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader>  vsLyrics_, vsDebug_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader>   psLyrics_, psDebug_;
    Microsoft::WRL::ComPtr<ID3D11Buffer>        cbAnalysis_, cbComposite_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState>  linSmp_;
    Microsoft::WRL::ComPtr<ID3D11BlendState>    blendPremul_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> rsNoCull_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D>           lumaTex_[2], flowTex_[2], hudTex_[2], depthSmoothTex_[2], depthRawTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>  lumaSrv_[2], flowSrv_[2], hudSrv_[2], depthSmoothSrv_[2], depthRawSrv_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> lumaUav_[2], flowUav_[2], hudUav_[2], depthSmoothUav_[2], depthRawUav_;
    Microsoft::WRL::ComPtr<ID3D11Buffer>              voBuf_, voStaging_[2];
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> voUav_;

    Microsoft::WRL::ComPtr<ID3D11Texture2D>          lyricsTex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> lyricsSrv_;
    Microsoft::WRL::ComPtr<ID2D1Factory1>            d2dFactory_;
    Microsoft::WRL::ComPtr<ID2D1Device>              d2dDev_;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext>       d2dCtx_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1>             d2dTarget_;
    Microsoft::WRL::ComPtr<IDWriteFactory>           dwFactory_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat>        fmtMain_, fmtSub_, fmtMeta_;

    static bool Compile(const char* src, const char* entry, const char* target,
                        Microsoft::WRL::ComPtr<ID3DBlob>& blob) {
        Microsoft::WRL::ComPtr<ID3DBlob> err;
        HRESULT hr = D3DCompile(src, strlen(src), entry, nullptr, nullptr,
                                entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err);
        return SUCCEEDED(hr) && blob;
    }

    bool InitShaders() {
        Microsoft::WRL::ComPtr<ID3DBlob> b;
        if (!Compile(kCSDownsampleHLSL,     "CS_Downsample",     "cs_5_0", b) ||
            FAILED(dev_->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &csDown_))) return false;
        if (!Compile(kCSOpticalFlowHLSL,    "CS_OpticalFlow",    "cs_5_0", b) ||
            FAILED(dev_->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &csFlow_))) return false;
        if (!Compile(kCSVisualOdometryHLSL, "CS_VisualOdometry", "cs_5_0", b) ||
            FAILED(dev_->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &csVO_))) return false;
        if (!Compile(kCSPseudoDepthHLSL,    "CS_PseudoDepthHud", "cs_5_0", b) ||
            FAILED(dev_->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &csDepth_))) return false;
        if (!Compile(kCSBilateralDepthHLSL, "CS_BilateralDepth", "cs_5_0", b) ||
            FAILED(dev_->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &csBilat_))) return false;

        if (!Compile(kSpatialCompositeHLSL, "VS_SpatialLyrics",  "vs_5_0", b) ||
            FAILED(dev_->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &vsLyrics_))) return false;
        if (!Compile(kSpatialCompositeHLSL, "PS_SpatialLyrics",  "ps_5_0", b) ||
            FAILED(dev_->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &psLyrics_))) return false;
        if (!Compile(kSpatialCompositeHLSL, "VS_DebugPip",       "vs_5_0", b) ||
            FAILED(dev_->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &vsDebug_))) return false;
        if (!Compile(kSpatialCompositeHLSL, "PS_DebugPip",       "ps_5_0", b) ||
            FAILED(dev_->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &psDebug_))) return false;
        return true;
    }

    bool InitStatesAndBuffers() {
        D3D11_BUFFER_DESC cbd{};
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        cbd.ByteWidth = sizeof(AnalysisCB);
        if (FAILED(dev_->CreateBuffer(&cbd, nullptr, &cbAnalysis_))) return false;
        cbd.ByteWidth = sizeof(CompositeCB);
        if (FAILED(dev_->CreateBuffer(&cbd, nullptr, &cbComposite_))) return false;

        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(dev_->CreateSamplerState(&sd, &linSmp_))) return false;

        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable    = TRUE;
        bd.RenderTarget[0].SrcBlend       = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlend      = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp        = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha  = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOpAlpha   = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        if (FAILED(dev_->CreateBlendState(&bd, &blendPremul_))) return false;

        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        if (FAILED(dev_->CreateRasterizerState(&rd, &rsNoCull_))) return false;

        D3D11_BUFFER_DESC vbd{};
        vbd.ByteWidth = 16 * sizeof(int32_t);
        vbd.Usage     = D3D11_USAGE_DEFAULT;
        vbd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        if (FAILED(dev_->CreateBuffer(&vbd, nullptr, &voBuf_))) return false;

        D3D11_UNORDERED_ACCESS_VIEW_DESC uavd{};
        uavd.Format        = DXGI_FORMAT_R32_SINT;
        uavd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        uavd.Buffer.FirstElement = 0;
        uavd.Buffer.NumElements  = 16;
        if (FAILED(dev_->CreateUnorderedAccessView(voBuf_.Get(), &uavd, &voUav_))) return false;

        D3D11_BUFFER_DESC sbd{};
        sbd.ByteWidth      = 16 * sizeof(int32_t);
        sbd.Usage          = D3D11_USAGE_STAGING;
        sbd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        for (int i = 0; i < 2; ++i) {
            if (FAILED(dev_->CreateBuffer(&sbd, nullptr, &voStaging_[i]))) return false;
        }
        return true;
    }

    bool InitD2D() {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = kTexW; td.Height = kTexH;
        td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev_->CreateTexture2D(&td, nullptr, &lyricsTex_))) return false;
        if (FAILED(dev_->CreateShaderResourceView(lyricsTex_.Get(), nullptr, &lyricsSrv_))) return false;

        D2D1_FACTORY_OPTIONS opts{};
        opts.debugLevel = D2D1_DEBUG_LEVEL_NONE;
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1),
                                     &opts, reinterpret_cast<void**>(d2dFactory_.GetAddressOf()))))
            return false;

        Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDev;
        if (FAILED(dev_.As(&dxgiDev))) return false;
        if (FAILED(d2dFactory_->CreateDevice(dxgiDev.Get(), &d2dDev_))) return false;
        if (FAILED(d2dDev_->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &d2dCtx_))) return false;

        Microsoft::WRL::ComPtr<IDXGISurface> surf;
        if (FAILED(lyricsTex_.As(&surf))) return false;
        D2D1_BITMAP_PROPERTIES1 bp{};
        bp.pixelFormat.format    = DXGI_FORMAT_B8G8R8A8_UNORM;
        bp.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
        bp.dpiX = 96.0f; bp.dpiY = 96.0f;
        bp.bitmapOptions = D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW;
        if (FAILED(d2dCtx_->CreateBitmapFromDxgiSurface(surf.Get(), &bp, &d2dTarget_))) return false;
        d2dCtx_->SetTarget(d2dTarget_.Get());
        d2dCtx_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(dwFactory_.GetAddressOf()))))
            return false;

        auto makeFmt = [&](const wchar_t* fam, DWRITE_FONT_WEIGHT w, float sz,
                           Microsoft::WRL::ComPtr<IDWriteTextFormat>& out) -> bool {
            if (FAILED(dwFactory_->CreateTextFormat(fam, nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                                                    DWRITE_FONT_STRETCH_NORMAL, sz, L"en-us", &out)))
                return false;
            out->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            out->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
            return true;
        };

        if (!makeFmt(L"Segoe UI", DWRITE_FONT_WEIGHT_BOLD,      62.0f, fmtMain_)) return false;
        if (!makeFmt(L"Segoe UI", DWRITE_FONT_WEIGHT_SEMI_BOLD, 30.0f, fmtSub_))  return false;
        if (!makeFmt(L"Segoe UI", DWRITE_FONT_WEIGHT_MEDIUM,    22.0f, fmtMeta_)) return false;
        return true;
    }

    bool CreateRWTexture(UINT w, UINT h, DXGI_FORMAT fmt,
                         Microsoft::WRL::ComPtr<ID3D11Texture2D>& tex,
                         Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& srv,
                         Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView>& uav) {
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w; td.Height = h;
        td.MipLevels = 1; td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        tex.Reset(); srv.Reset(); uav.Reset();
        if (FAILED(dev_->CreateTexture2D(&td, nullptr, &tex))) return false;
        if (FAILED(dev_->CreateShaderResourceView(tex.Get(), nullptr, &srv))) return false;
        if (FAILED(dev_->CreateUnorderedAccessView(tex.Get(), nullptr, &uav))) return false;
        return true;
    }

    void EnsureAnalysisResources(UINT w, UINT h) {
        if (w == anW_ && h == anH_) return;
        anW_ = w; anH_ = h;
        for (int i = 0; i < 2; ++i) {
            CreateRWTexture(w, h, DXGI_FORMAT_R16G16_FLOAT,        lumaTex_[i], lumaSrv_[i], lumaUav_[i]);
            CreateRWTexture(w, h, DXGI_FORMAT_R16G16B16A16_FLOAT,  flowTex_[i], flowSrv_[i], flowUav_[i]);
            CreateRWTexture(w, h, DXGI_FORMAT_R16_FLOAT,           hudTex_[i],  hudSrv_[i],  hudUav_[i]);
            CreateRWTexture(w, h, DXGI_FORMAT_R16G16_FLOAT,        depthSmoothTex_[i], depthSmoothSrv_[i], depthSmoothUav_[i]);
            const float z[4] = { 0, 0, 0, 0 };
            ctx_->ClearUnorderedAccessViewFloat(lumaUav_[i].Get(), z);
            ctx_->ClearUnorderedAccessViewFloat(flowUav_[i].Get(), z);
            ctx_->ClearUnorderedAccessViewFloat(hudUav_[i].Get(), z);
            const float dInit[4] = { 0.7f, 0.0f, 0.0f, 0.0f };
            ctx_->ClearUnorderedAccessViewFloat(depthSmoothUav_[i].Get(), dInit);
        }
        CreateRWTexture(w, h, DXGI_FORMAT_R16G16_FLOAT, depthRawTex_, depthRawSrv_, depthRawUav_);
        inertia_.Reset();
        frameIdx_ = 0;
    }

    void UnbindCS() {
        ID3D11ShaderResourceView* nullSrvs[4] = {};
        ID3D11UnorderedAccessView* nullUavs[2] = {};
        ctx_->CSSetShaderResources(0, 4, nullSrvs);
        ctx_->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);
    }

    void RunComputePipeline(ID3D11ShaderResourceView* gameSceneSrv, bool hudMaskEnabled) {
        const int curr = ping_;
        const int prev = 1 - ping_;
        const UINT gx = (anW_ + 15) / 16;
        const UINT gy = (anH_ + 15) / 16;

        AnalysisCB cb{};
        cb.anW = anW_; cb.anH = anH_;
        cb.invAnW = 1.0f / anW_; cb.invAnH = 1.0f / anH_;
        cb.camFlowX = lastVO_.meanFlowX;
        cb.camFlowY = lastVO_.meanFlowY;
        cb.camDiv   = lastVO_.divergence;
        cb.camCurl  = lastVO_.curl;
        cb.camMotion = lastVO_.motionMag;
        cb.hudMaskOn = hudMaskEnabled ? 1.0f : 0.0f;
        cb.temporalAlpha = (frameIdx_ < 4) ? 1.0f : 0.24f;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(ctx_->Map(cbAnalysis_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            memcpy(m.pData, &cb, sizeof(cb));
            ctx_->Unmap(cbAnalysis_.Get(), 0);
        }

        ID3D11Buffer* cbs[1] = { cbAnalysis_.Get() };
        ID3D11SamplerState* smps[1] = { linSmp_.Get() };
        ctx_->CSSetConstantBuffers(0, 1, cbs);
        ctx_->CSSetSamplers(0, 1, smps);

        // Pass 1: Downsample -> lumaTex_[curr]
        {
            ID3D11ShaderResourceView* srvs[1] = { gameSceneSrv };
            ID3D11UnorderedAccessView* uavs[1] = { lumaUav_[curr].Get() };
            ctx_->CSSetShader(csDown_.Get(), nullptr, 0);
            ctx_->CSSetShaderResources(0, 1, srvs);
            ctx_->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            ctx_->Dispatch(gx, gy, 1);
            UnbindCS();
        }

        // Pass 2: Optical Flow (5x5 Lucas-Kanade + Sobel) -> flowTex_[curr]
        {
            ID3D11ShaderResourceView* srvs[3] = {
                lumaSrv_[curr].Get(), lumaSrv_[prev].Get(), flowSrv_[prev].Get()
            };
            ID3D11UnorderedAccessView* uavs[1] = { flowUav_[curr].Get() };
            ctx_->CSSetShader(csFlow_.Get(), nullptr, 0);
            ctx_->CSSetShaderResources(0, 3, srvs);
            ctx_->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            ctx_->Dispatch(gx, gy, 1);
            UnbindCS();
        }

        // Pass 3: Visual Odometry Reduction -> voBuf_ + async staging readback
        {
            const UINT zeros[4] = { 0, 0, 0, 0 };
            ctx_->ClearUnorderedAccessViewUint(voUav_.Get(), zeros);
            ID3D11ShaderResourceView* srvs[2] = { flowSrv_[curr].Get(), hudSrv_[prev].Get() };
            ID3D11UnorderedAccessView* uavs[1] = { voUav_.Get() };
            ctx_->CSSetShader(csVO_.Get(), nullptr, 0);
            ctx_->CSSetShaderResources(0, 2, srvs);
            ctx_->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            ctx_->Dispatch(gx, gy, 1);
            UnbindCS();

            int writeSlot = (int)(frameIdx_ & 1);
            int readSlot  = 1 - writeSlot;
            ctx_->CopyResource(voStaging_[writeSlot].Get(), voBuf_.Get());
            if (frameIdx_ > 0) {
                D3D11_MAPPED_SUBRESOURCE rm{};
                if (SUCCEEDED(ctx_->Map(voStaging_[readSlot].Get(), 0, D3D11_MAP_READ,
                                        D3D11_MAP_FLAG_DO_NOT_WAIT, &rm))) {
                    const int32_t* acc = static_cast<const int32_t*>(rm.pData);
                    int32_t cnt = acc[2];
                    if (cnt > 20) {
                        float inv = 1.0f / (float)(cnt * 256.0f);
                        float totalPx = (float)(anW_ * anH_) * 0.70f;
                        auto ema = [](float prevV, float nextV, float a) { return prevV + (nextV - prevV) * a; };
                        lastVO_.meanFlowX  = ema(lastVO_.meanFlowX,  acc[0] * inv, 0.55f);
                        lastVO_.meanFlowY  = ema(lastVO_.meanFlowY,  acc[1] * inv, 0.55f);
                        lastVO_.divergence = ema(lastVO_.divergence, acc[3] * inv, 0.45f);
                        lastVO_.curl       = ema(lastVO_.curl,       acc[4] * inv, 0.45f);
                        lastVO_.motionMag  = ema(lastVO_.motionMag,  acc[5] * inv, 0.50f);
                        lastVO_.validRatio = std::min(1.0f, (float)cnt / std::max(1.0f, totalPx));
                    } else {
                        lastVO_.meanFlowX  *= 0.85f;
                        lastVO_.meanFlowY  *= 0.85f;
                        lastVO_.divergence *= 0.85f;
                        lastVO_.curl       *= 0.85f;
                        lastVO_.motionMag  *= 0.85f;
                        lastVO_.validRatio  = 0.0f;
                    }
                    ctx_->Unmap(voStaging_[readSlot].Get(), 0);
                }
            }
        }

        // Pass 4: Pseudo-Depth + Static HUD Masking -> depthRawTex_, hudTex_[curr]
        {
            ID3D11ShaderResourceView* srvs[4] = {
                lumaSrv_[curr].Get(), lumaSrv_[prev].Get(),
                flowSrv_[curr].Get(), hudSrv_[prev].Get()
            };
            ID3D11UnorderedAccessView* uavs[2] = { depthRawUav_.Get(), hudUav_[curr].Get() };
            ctx_->CSSetShader(csDepth_.Get(), nullptr, 0);
            ctx_->CSSetShaderResources(0, 4, srvs);
            ctx_->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
            ctx_->Dispatch(gx, gy, 1);
            UnbindCS();
        }

        // Pass 5: Flow-Reprojected Joint Bilateral Depth Filter -> depthSmoothTex_[curr]
        {
            ID3D11ShaderResourceView* srvs[4] = {
                depthRawSrv_.Get(), depthSmoothSrv_[prev].Get(),
                lumaSrv_[curr].Get(), flowSrv_[curr].Get()
            };
            ID3D11UnorderedAccessView* uavs[1] = { depthSmoothUav_[curr].Get() };
            ctx_->CSSetShader(csBilat_.Get(), nullptr, 0);
            ctx_->CSSetShaderResources(0, 4, srvs);
            ctx_->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
            ctx_->Dispatch(gx, gy, 1);
            UnbindCS();
        }

        ctx_->CSSetShader(nullptr, nullptr, 0);
        ping_ = prev;
        ++frameIdx_;
    }

    // Uses DirectWrite TextLayout directly (avoids Win32 <winuser.h> DrawText macro conflict)
    void DrawFormattedText(const std::wstring& s, IDWriteTextFormat* fmt,
                           float x, float y, float w, float h, ID2D1Brush* brush) {
        if (s.empty() || !fmt || !brush) return;
        Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
        if (SUCCEEDED(dwFactory_->CreateTextLayout(s.c_str(), (UINT32)s.size(), fmt, w, h, &layout)) && layout) {
            d2dCtx_->DrawTextLayout(D2D1_POINT_2F{ x, y }, layout.Get(), brush);
        }
    }

    void UpdateLyricsTextureD2D(const liner::LyricsSnapshot& snap) {
        auto now = std::chrono::steady_clock::now();
        bool textChanged = (snap.activeLine != lastActiveLine_ ||
                            snap.prevLine   != lastPrevLine_ ||
                            snap.nextLine   != lastNextLine_ ||
                            snap.trackTitle != lastTrackTitle_);
        bool dueForAnim = (snap.playing && (now - lastD2dPaint_ >= std::chrono::milliseconds(16)));
        if (!textChanged && !dueForAnim && lastRenderPosMs_ == snap.positionMs) return;

        lastActiveLine_  = snap.activeLine;
        lastPrevLine_    = snap.prevLine;
        lastNextLine_    = snap.nextLine;
        lastTrackTitle_  = snap.trackTitle;
        lastRenderPosMs_ = snap.positionMs;
        lastD2dPaint_    = now;

        const float W = (float)kTexW;

        d2dCtx_->BeginDraw();
        d2dCtx_->SetTransform(D2D1_MATRIX_3X2_F{ 1, 0, 0, 1, 0, 0 });
        d2dCtx_->Clear(D2D1_COLOR_F{ 0, 0, 0, 0 });

        auto makeBrush = [&](float r, float g, float b, float a,
                             Microsoft::WRL::ComPtr<ID2D1SolidColorBrush>& br) {
            d2dCtx_->CreateSolidColorBrush(D2D1_COLOR_F{ r, g, b, a }, &br);
        };

        Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brShadow, brDim, brBright, brGlow, brPill, brAccent;
        makeBrush(0.02f, 0.03f, 0.06f, 0.72f, brShadow);
        makeBrush(1.00f, 1.00f, 1.00f, 0.42f, brDim);
        makeBrush(1.00f, 1.00f, 1.00f, 0.99f, brBright);
        makeBrush(0.62f, 0.92f, 1.00f, 0.35f, brGlow);
        makeBrush(0.05f, 0.06f, 0.10f, 0.52f, brPill);
        makeBrush(0.38f, 0.78f, 1.00f, 0.95f, brAccent);

        if (!snap.activeLine.empty()) {
            D2D1_ROUNDED_RECT bgPill{ D2D1_RECT_F{ 80.0f, 108.0f, W - 80.0f, 304.0f }, 28.0f, 28.0f };
            Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brSoftBg;
            makeBrush(0.02f, 0.03f, 0.06f, 0.24f, brSoftBg);
            d2dCtx_->FillRoundedRectangle(bgPill, brSoftBg.Get());

            if (!snap.prevLine.empty()) {
                Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brPrev;
                makeBrush(0.88f, 0.92f, 1.0f, 0.28f, brPrev);
                DrawFormattedText(snap.prevLine, fmtSub_.Get(), 90.0f, 34.0f, W - 180.0f, 62.0f, brShadow.Get());
                DrawFormattedText(snap.prevLine, fmtSub_.Get(), 90.0f, 32.0f, W - 180.0f, 62.0f, brPrev.Get());
            }

            const float boxX = 72.0f, boxY = 112.0f, boxW = W - 144.0f, boxH = 188.0f;
            Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
            if (SUCCEEDED(dwFactory_->CreateTextLayout(snap.activeLine.c_str(), (UINT32)snap.activeLine.size(),
                                                       fmtMain_.Get(), boxW, boxH, &layout)) && layout) {
                static const float kShOff[4][2] = { {0, 4}, {0, -2}, {-3, 2}, {3, 2} };
                for (const auto& o : kShOff) {
                    d2dCtx_->DrawTextLayout(D2D1_POINT_2F{ boxX + o[0], boxY + o[1] },
                                            layout.Get(), brShadow.Get());
                }

                d2dCtx_->DrawTextLayout(D2D1_POINT_2F{ boxX, boxY }, layout.Get(), brDim.Get());

                if (!snap.words.empty()) {
                    for (const auto& w : snap.words) {
                        if (w.progress <= 0.001f || w.charLength == 0) continue;
                        UINT32 hitCount = 0;
                        layout->HitTestTextRange((UINT32)w.charOffset, (UINT32)w.charLength,
                                                 0.0f, 0.0f, nullptr, 0, &hitCount);
                        if (hitCount == 0) continue;
                        std::vector<DWRITE_HIT_TEST_METRICS> hits(hitCount);
                        if (FAILED(layout->HitTestTextRange((UINT32)w.charOffset, (UINT32)w.charLength,
                                                            0.0f, 0.0f, hits.data(), hitCount, &hitCount)))
                            continue;

                        float liftY = (w.progress > 0.01f && w.progress < 0.99f)
                            ? -std::sin(w.progress * 3.14159265f) * 4.2f : 0.0f;

                        for (UINT32 hi = 0; hi < hitCount; ++hi) {
                            const auto& hm = hits[hi];
                            float left   = boxX + hm.left - 3.0f;
                            float top    = boxY + hm.top - 6.0f;
                            float right  = boxX + hm.left + hm.width + 3.0f;
                            float bottom = boxY + hm.top + hm.height + 6.0f;

                            if (w.progress >= 0.995f) {
                                d2dCtx_->PushAxisAlignedClip(D2D1_RECT_F{ left, top, right, bottom },
                                                             D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                                d2dCtx_->DrawTextLayout(D2D1_POINT_2F{ boxX, boxY }, layout.Get(), brBright.Get());
                                d2dCtx_->PopAxisAlignedClip();
                            } else {
                                float sweepX = boxX + hm.left + hm.width * w.progress;
                                float feather = std::max(14.0f, hm.width * 0.22f);
                                D2D1_GRADIENT_STOP stops[3] = {
                                    { 0.00f, D2D1_COLOR_F{ 1.00f, 1.00f, 1.00f, 1.00f } },
                                    { 0.65f, D2D1_COLOR_F{ 0.72f, 0.94f, 1.00f, 0.95f } },
                                    { 1.00f, D2D1_COLOR_F{ 1.00f, 1.00f, 1.00f, 0.00f } },
                                };
                                Microsoft::WRL::ComPtr<ID2D1GradientStopCollection> gsc;
                                Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> lgb;
                                if (SUCCEEDED(d2dCtx_->CreateGradientStopCollection(stops, 3, &gsc))) {
                                    D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES lgp{
                                        D2D1_POINT_2F{ sweepX - feather, 0.0f },
                                        D2D1_POINT_2F{ sweepX + feather * 0.55f, 0.0f }
                                    };
                                    d2dCtx_->CreateLinearGradientBrush(lgp, gsc.Get(), &lgb);
                                }
                                d2dCtx_->PushAxisAlignedClip(
                                    D2D1_RECT_F{ left, top - 8.0f, std::min(right, sweepX + feather), bottom + 4.0f },
                                    D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                                d2dCtx_->DrawTextLayout(D2D1_POINT_2F{ boxX, boxY + liftY - 1.5f },
                                                        layout.Get(), brGlow.Get());
                                d2dCtx_->DrawTextLayout(D2D1_POINT_2F{ boxX, boxY + liftY },
                                                        layout.Get(), lgb ? (ID2D1Brush*)lgb.Get() : (ID2D1Brush*)brBright.Get());
                                d2dCtx_->PopAxisAlignedClip();
                            }
                        }
                    }
                } else {
                    float sweepX = boxX + boxW * snap.lineProgress;
                    d2dCtx_->PushAxisAlignedClip(D2D1_RECT_F{ boxX, boxY, sweepX, boxY + boxH },
                                                 D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
                    d2dCtx_->DrawTextLayout(D2D1_POINT_2F{ boxX, boxY }, layout.Get(), brBright.Get());
                    d2dCtx_->PopAxisAlignedClip();
                }
            }

            if (!snap.nextLine.empty()) {
                Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brNext;
                makeBrush(0.86f, 0.91f, 1.0f, 0.42f, brNext);
                DrawFormattedText(snap.nextLine, fmtSub_.Get(), 90.0f, 324.0f, W - 180.0f, 64.0f, brShadow.Get());
                DrawFormattedText(snap.nextLine, fmtSub_.Get(), 90.0f, 322.0f, W - 180.0f, 64.0f, brNext.Get());
            }
        } else if (!snap.trackTitle.empty()) {
            D2D1_ROUNDED_RECT pill{ D2D1_RECT_F{ 260.0f, 118.0f, W - 260.0f, 302.0f }, 26.0f, 26.0f };
            d2dCtx_->FillRoundedRectangle(pill, brPill.Get());

            DrawFormattedText(snap.trackTitle, fmtSub_.Get(), 290.0f, 136.0f, W - 580.0f, 76.0f, brBright.Get());

            std::wstring sub = snap.trackArtist.empty()
                ? std::wstring(liner::SourceKindName(snap.source))
                : snap.trackArtist + L"  \u00B7  " + liner::SourceKindName(snap.source);
            DrawFormattedText(sub, fmtMeta_.Get(), 290.0f, 206.0f, W - 580.0f, 42.0f, brDim.Get());

            float prog = (snap.durationMs > 0)
                ? (float)std::max(0.0, std::min(1.0, (double)snap.positionMs / (double)snap.durationMs))
                : 0.0f;
            float bx0 = 330.0f, bx1 = W - 330.0f, by = 268.0f;
            d2dCtx_->FillRoundedRectangle(
                D2D1_ROUNDED_RECT{ D2D1_RECT_F{ bx0, by, bx1, by + 8.0f }, 4.0f, 4.0f }, brDim.Get());
            if (prog > 0.005f) {
                d2dCtx_->FillRoundedRectangle(
                    D2D1_ROUNDED_RECT{ D2D1_RECT_F{ bx0, by, bx0 + (bx1 - bx0) * prog, by + 8.0f }, 4.0f, 4.0f },
                    brAccent.Get());
            }
        }

        d2dCtx_->EndDraw();
    }

    void CompositeSpatialLyrics(ID3D11ShaderResourceView* gameSceneSrv,
                                ID3D11RenderTargetView* targetRtv,
                                int outW, int outH,
                                const SpatialParams& params) {
        const int latest = 1 - ping_;
        float aspect = (float)outW / std::max(1.0f, (float)outH);
        float worldZ = 2.5f;
        Mat4 mvp = Mat4Transpose(inertia_.BuildMVP(params, aspect, worldZ));

        CompositeCB cb{};
        memcpy(cb.mvp, mvp.m, sizeof(cb.mvp));
        cb.invW = 1.0f / (float)outW;
        cb.invH = 1.0f / (float)outH;
        cb.lyricDepth = std::max(0.05f, std::min(0.98f, params.depthPlane));
        cb.occlusionStrength = std::max(0.0f, std::min(1.0f, params.occlusion));
        cb.opacity = std::max(0.0f, std::min(1.0f, params.opacity));
        cb.hudMaskOn = params.hudMask ? 1.0f : 0.0f;
        cb.curvature = 0.09f;

        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(ctx_->Map(cbComposite_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            memcpy(m.pData, &cb, sizeof(cb));
            ctx_->Unmap(cbComposite_.Get(), 0);
        }

        D3D11_VIEWPORT vp{ 0.0f, 0.0f, (float)outW, (float)outH, 0.0f, 1.0f };
        ID3D11Buffer* cbs[1] = { cbComposite_.Get() };
        ID3D11SamplerState* smps[1] = { linSmp_.Get() };
        ID3D11ShaderResourceView* srvs[4] = {
            lyricsSrv_.Get(), depthSmoothSrv_[latest].Get(), gameSceneSrv, flowSrv_[latest].Get()
        };
        const float blendFactor[4] = { 0, 0, 0, 0 };

        ctx_->OMSetRenderTargets(1, &targetRtv, nullptr);
        ctx_->OMSetBlendState(blendPremul_.Get(), blendFactor, 0xFFFFFFFF);
        ctx_->RSSetState(rsNoCull_.Get());
        ctx_->RSSetViewports(1, &vp);
        ctx_->IASetInputLayout(nullptr);
        ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx_->VSSetShader(vsLyrics_.Get(), nullptr, 0);
        ctx_->VSSetConstantBuffers(0, 1, cbs);
        ctx_->PSSetShader(psLyrics_.Get(), nullptr, 0);
        ctx_->PSSetConstantBuffers(0, 1, cbs);
        ctx_->PSSetShaderResources(0, 4, srvs);
        ctx_->PSSetSamplers(0, 1, smps);

        ctx_->Draw(16 * 4 * 6, 0);

        ID3D11ShaderResourceView* nullSrvs[4] = {};
        ctx_->PSSetShaderResources(0, 4, nullSrvs);
        ctx_->OMSetBlendState(nullptr, blendFactor, 0xFFFFFFFF);
        ctx_->RSSetState(nullptr);
    }

    void CompositeDebugPip(ID3D11RenderTargetView* targetRtv, int outW, int outH, const SpatialParams& params) {
        const int latest = 1 - ping_;
        CompositeCB cb{};
        cb.lyricDepth = params.depthPlane;
        cb.hudMaskOn  = params.hudMask ? 1.0f : 0.0f;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(ctx_->Map(cbComposite_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            memcpy(m.pData, &cb, sizeof(cb));
            ctx_->Unmap(cbComposite_.Get(), 0);
        }

        D3D11_VIEWPORT vp{ 0.0f, 0.0f, (float)outW, (float)outH, 0.0f, 1.0f };
        ID3D11Buffer* cbs[1] = { cbComposite_.Get() };
        ID3D11SamplerState* smps[1] = { linSmp_.Get() };
        ID3D11ShaderResourceView* srvs[4] = {
            lyricsSrv_.Get(), depthSmoothSrv_[latest].Get(), nullptr, flowSrv_[latest].Get()
        };
        const float blendFactor[4] = { 0, 0, 0, 0 };

        ctx_->OMSetRenderTargets(1, &targetRtv, nullptr);
        ctx_->OMSetBlendState(blendPremul_.Get(), blendFactor, 0xFFFFFFFF);
        ctx_->RSSetState(rsNoCull_.Get());
        ctx_->RSSetViewports(1, &vp);
        ctx_->IASetInputLayout(nullptr);
        ctx_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ctx_->VSSetShader(vsDebug_.Get(), nullptr, 0);
        ctx_->PSSetShader(psDebug_.Get(), nullptr, 0);
        ctx_->PSSetConstantBuffers(0, 1, cbs);
        ctx_->PSSetShaderResources(0, 4, srvs);
        ctx_->PSSetSamplers(0, 1, smps);
        ctx_->Draw(6, 0);

        ID3D11ShaderResourceView* nullSrvs[4] = {};
        ctx_->PSSetShaderResources(0, 4, nullSrvs);
        ctx_->OMSetBlendState(nullptr, blendFactor, 0xFFFFFFFF);
        ctx_->RSSetState(nullptr);
    }
};
#endif // _WIN32

} // namespace spatial
