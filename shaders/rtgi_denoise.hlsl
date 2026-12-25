// Denoiser of rtgi.hlsl (half resolution), three entry points:
//   CSTemporal  reprojects two histories: a slow one (the image) and a fast one (what the light does right now)
//   CSSettle    pulls the slow history into the range the fast one spans around the pixel, so a changing stage light is
//               followed within a few frames; its spread is also the variance the spatial filter starts from
//   CSAtrous    edge-aware a-trous steps on plane distance, normal and variance-scaled luminance
#include "common.hlsli"
cbuffer PassCB : register(b1) { float4 gP0; float4 gP1; float4 gP2; float4 gP3; };
SamplerState gPoint : register(s0);
SamplerState gLinear : register(s1);
SamplerState gLinearWrap : register(s2);
float3 SkyMapRadiance(float3 dir) { return 0.0; }   // SkyColor is not used here

Texture2D<float4> gT0 : register(t0);
Texture2D<float4> gNormal : register(t1);
Texture2D<float> gZ : register(t2);
Texture2D<float4> gMotion : register(t3);
Texture2D<float4> gSlowPrev : register(t4);
Texture2D<float4> gFastPrev : register(t5);
Texture2D<float4> gNormalPrev : register(t6);
Texture2D<float> gZPrev : register(t7);
RWTexture2D<float4> gOut0 : register(u0);
RWTexture2D<float4> gOut1 : register(u1);

static const float kFastFrames = 6.0;

// gP0.x = history usable, gP0.y = slow history cap (frames), gP0.z = frames a sample without history is worth
[numthreads(8, 8, 1)]
void CSTemporal(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    gOut0.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    const int2 p = (int2)id.xy;
    const float z = gZ[p];
    const float3 c = gT0[p].rgb;
    if (z <= 0.0) { gOut0[p] = 0.0; gOut1[p] = 0.0; return; }

    float4 slow = 0.0, fast = 0.0;
    float wsum = 0.0;
    if (gP0.x > 0.5) {
        const float4 nt = gNormal[p];
        const float3 n = OctDecode(nt.xy);
        const float4 m = gMotion[p];
        const float2 pos = p - m.xy * float2(w, h);
        const int2 base = (int2)floor(pos);
        const float2 f = pos - base;
        [unroll] for (int j = 0; j < 2; ++j)
        [unroll] for (int i = 0; i < 2; ++i) {
            const int2 q = base + int2(i, j);
            if (any(q < 0) || q.x >= (int)w || q.y >= (int)h) continue;
            const float zq = gZPrev[q];
            const float4 nq = gNormalPrev[q];
            if (zq <= 0.0 || abs(zq - m.z) > 0.03 * m.z + 0.05 || abs(nq.z - nt.z) > 0.5) continue;
            // a flat material's axis follows the camera, not the surface: only its class has to agree
            if (nt.z < 0.5 && dot(OctDecode(nq.xy), n) < 0.8) continue;
            const float k = (i ? f.x : 1.0 - f.x) * (j ? f.y : 1.0 - f.y);
            slow += gSlowPrev[q] * k;
            fast += gFastPrev[q] * k;
            wsum += k;
        }
    }
    if (wsum < 0.05) {
        const float n0 = max(gP0.z, 1.0);
        gOut0[p] = float4(c, min(n0, max(gP0.y, 1.0)));
        gOut1[p] = float4(c, min(n0, kFastFrames));
        return;
    }
    slow /= wsum;
    fast /= wsum;
    const float ns = min(slow.a + 1.0, max(gP0.y, 1.0));
    const float nf = min(fast.a + 1.0, kFastFrames);
    gOut0[p] = float4(lerp(slow.rgb, c, 1.0 / ns), ns);
    gOut1[p] = float4(lerp(fast.rgb, c, 1.0 / nf), nf);
}

float3 ViewPos(int2 p, float z, float2 size) {
    const float2 ndc = (p + 0.5) / size * float2(2.0, -2.0) + float2(-1.0, 1.0);
    return float3(ndc.x / gProj[0][0], ndc.y / gProj[1][1], 1.0) * z;
}
float3 ViewNormal(float4 nt) { return normalize(mul(OctDecode(nt.xy), (float3x3)gView)); }

// t0 = the slow history, t5 = the fast one. u0 = the slow history of the next frame, u1 = rgb + variance.
[numthreads(8, 8, 1)]
void CSSettle(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    gOut0.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    const int2 p = (int2)id.xy;
    const float z = gZ[p];
    const float4 slow = gT0[p];
    if (z <= 0.0) { gOut0[p] = 0.0; gOut1[p] = 0.0; return; }
    const float4 nt = gNormal[p];
    const float3 n = OctDecode(nt.xy);
    float3 m1 = 0.0, m2 = 0.0;
    float ws = 0.0;
    [unroll] for (int y = -3; y <= 3; ++y)
    [unroll] for (int x = -3; x <= 3; ++x) {
        const int2 q = p + int2(x, y);
        if (any(q < 0) || q.x >= (int)w || q.y >= (int)h) continue;
        const float zq = gZ[q];
        const float4 nq = gNormal[q];
        if (zq <= 0.0 || abs(zq - z) > 0.05 * z || abs(nq.z - nt.z) > 0.5 || dot(OctDecode(nq.xy), n) < 0.8) continue;
        const float3 c = gFastPrev[q].rgb;
        m1 += c;
        m2 += c * c;
        ws += 1.0;
    }
    m1 /= max(ws, 1.0);
    const float3 sd = sqrt(max(m2 / max(ws, 1.0) - m1 * m1, 0.0));
    // The centre pixel itself is always in the window. Few neighbours say little about the spread: keep the history.
    float3 c = slow.rgb;
    float len = slow.a;
    if (ws >= 9.0) {
        // the mean of ws noisy samples is known to sd / sqrt(ws): the slow value may differ from it by the local
        // contrast (sd) but not by more
        const float3 held = clamp(c, m1 - sd * 1.25, m1 + sd * 1.25);
        const float moved = Luminance(abs(held - c)) / max(Luminance(m1), 0.02);
        c = held;
        len = lerp(len, min(len, kFastFrames), saturate(moved * 4.0));
    }
    gOut0[p] = float4(c, len);
    const float sdl = Luminance(sd);
    float var = sdl * sdl * kFastFrames / max(len, kFastFrames);
    if (len < 4.0) var = max(var * 4.0, 0.25 * Luminance(m1) * Luminance(m1));   // a fresh pixel: filter wide
    gOut1[p] = float4(c, var);
}

// t0 = rgb + variance. gP0.x = step (texels), gP0.y = last step (alpha = view z instead of the variance).
[numthreads(8, 8, 1)]
void CSAtrous(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    gOut0.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    const int2 p = (int2)id.xy;
    const float z = gZ[p];
    if (z <= 0.0) { gOut0[p] = 0.0; return; }
    const float2 size = float2(w, h);
    const float4 cc = gT0[p];
    const float4 nt = gNormal[p];
    const float3 n = ViewNormal(nt);
    const float3 vp = ViewPos(p, z, size);
    const int step = (int)gP0.x;
    const float lc = Luminance(cc.rgb);

    // the variance itself is noisy: a small blur steadies the luminance weight
    float var = 0.0, vw = 0.0;
    [unroll] for (int vy = -1; vy <= 1; ++vy)
    [unroll] for (int vx = -1; vx <= 1; ++vx) {
        const int2 q = clamp(p + int2(vx, vy), 0, int2(w, h) - 1);
        if (gZ[q] <= 0.0) continue;
        const float k = (vx == 0 ? 2.0 : 1.0) * (vy == 0 ? 2.0 : 1.0);
        var += gT0[q].a * k;
        vw += k;
    }
    var /= max(vw, 1.0);
    const float lScale = 1.0 / (3.0 * sqrt(max(var, 0.0)) + 0.02 * lc + 1e-4);
    const float pScale = 1.0 / (0.004 * z + 0.02);   // units off the centre's plane

    static const float kw[3] = {3.0 / 8.0, 1.0 / 4.0, 1.0 / 16.0};
    float3 sum = 0.0;
    float vsum = 0.0, ws = 0.0;
    [unroll] for (int y = -2; y <= 2; ++y)
    [unroll] for (int x = -2; x <= 2; ++x) {
        const int2 q = p + int2(x, y) * step;
        if (any(q < 0) || q.x >= (int)w || q.y >= (int)h) continue;
        const float zq = gZ[q];
        if (zq <= 0.0) continue;
        const float4 nq = gNormal[q];
        if (abs(nq.z - nt.z) > 0.5) continue;
        const float4 c = gT0[q];
        float k = kw[abs(x)] * kw[abs(y)];
        if (nt.z < 0.5) {
            k *= pow(saturate(dot(ViewNormal(nq), n)), 32.0);
            k *= exp(-abs(dot(ViewPos(q, zq, size) - vp, n)) * pScale);
        } else {
            k *= exp(-abs(zq - z) * 0.5);   // a flat face shares one fill
        }
        k *= exp(-abs(Luminance(c.rgb) - lc) * lScale);
        sum += c.rgb * k;
        vsum += c.a * k * k;
        ws += k;
    }
    ws = max(ws, 1e-6);
    gOut0[p] = float4(sum / ws, gP0.y > 0.5 ? z : vsum / (ws * ws));
}
