// Real-time ray-traced global illumination (RayTraced path): the diffuse light that reaches every visible surface from
// the rest of the scene, at half resolution. It runs BEFORE the scene pass and finds its own primary surfaces with a
// ray, so the scene shaders (mmd.hlsl GiAt) read a finished result instead of the sky / ground ambient fill, and no
// render-target layout changes.
//   u0  rgb = mean incoming radiance (irradiance / PI), a = 1 on a surface, 0 on the sky
//   u1  oct world normal (xy), MAT_FLAT (z), surface (w)
//   u2  positive view z (R32_FLOAT, 0 = sky)
//   u3  uv(current) - uv(previous) (xy), the surface's view z in the previous frame (z)
// Light sources, units and the diffuse model are pathtrace.hlsl's: the reference the result is compared with.
#include "rt_common.hlsli"   // includes common.hlsli
#include "light_pick.hlsli"
#include "gobo.hlsli"
#define PBR_SAMPLE_LEVEL0     // compute: no screen-space gradients
#include "pt_pbr.hlsli"
#define EMISSIVE_CANDIDATES 4
#include "emissive_nee.hlsli"
#include "sky_env.hlsli"
#define SKY_MAP_TEX(i) gBindlessTex[NonUniformResourceIndex((uint)(i))]
#define SKY_MAP_SAMPLER gRtWrap
#include "sky_map.hlsli"
// gP0: x = paths per pixel, y = bounces, z = studio floor on, w = the previous frame's result is usable
// gP1: x = frame counter (wraps at 65536), y = highest luminance one path may bring
cbuffer PassCB : register(b1) { float4 gP0; float4 gP1; float4 gP2; float4 gP3; };
SamplerState gPoint : register(s0);
SamplerState gLinear : register(s1);
SamplerState gLinearWrap : register(s2);

Texture2D<float4> gPrevGi : register(t0);      // last frame's filtered result (a = its view z)
Texture2D<float4> gPrevNormal : register(t1);  // last frame's u1

RWTexture2D<float4> gGiOut : register(u0);
RWTexture2D<float4> gNormalOut : register(u1);
RWTexture2D<float> gZOut : register(u2);
RWTexture2D<float4> gMotionOut : register(u3);

// Same layout as PtLight in pathtrace.hlsl.
struct GiLight {
    float3 pos; float invRange;
    float3 color; float cosOuter;
    float3 dir; float cosInner;
    float shadowSlice; float shadowType; float shadowSoftness; float shadowDensity;
    float3 shadowColor; float falloff;
    float affectDiffuse; float affectSpecular; float pointShadowSlice; float pad;
    float areaWidth; float areaHeight; float isArea; float pad2;
};
StructuredBuffer<GiLight> gGiLights : register(t2, space1);

static const float kGiFloorExtent = 900.0;   // mmd.hlsl kFloorExtent
static const float kGiSunCos = 0.99996;      // pathtrace.hlsl kSunCosMax
static const float kGiAmbientEmission = 0.5; // pathtrace.hlsl kAmbientEmission
static const uint kGiMaxLights = 256u;
static const uint kGiGlassCrossings = 4u;
static const uint kGiMirrors = 3u;           // rtreflect.hlsl kMaxMirrorBounces

struct GiVertex {
    float3 pos, prevPos, n, faceN;
    float3 albedo;     // linear diffuse reflectance
    float3 emission;   // radiance the light sampling can also find (MIS)
    float3 ambient;    // a stage material's own MMD ambient term (radiance, not light-sampled)
    uint flags;
    uint geometryId, prim;
    bool mesh, frontFace, mirror;
    float t;
};

GiVertex FloorVertex(float3 origin, float3 dir, float t) {
    GiVertex v = (GiVertex)0;
    v.pos = origin + dir * t;
    v.prevPos = v.pos;
    v.n = v.faceN = float3(0, 1, 0);
    v.albedo = lerp(float3(0.80, 0.83, 0.86), gSkyHorizon * 0.95, smoothstep(40.0, 420.0, length(v.pos.xz)));
    v.flags = MAT_RECEIVE | MAT_STAGE;
    v.frontFace = true;
    v.t = t;
    return v;
}

GiVertex MeshVertex(RtHit hit, RtGeometry g, float3 dir, float lod) {
    GiVertex v = (GiVertex)0;
    RtSurface s = FetchSurface(g, hit.prim, hit.bary);
    v.frontFace = dot(s.faceNormal, dir) <= 0.0;
    if (!v.frontFace) s.faceNormal = -s.faceNormal;
    if (dot(s.normal, s.faceNormal) < 0.0) s.normal = -s.normal;
    v.pos = s.pos; v.prevPos = s.prevPos; v.n = s.normal; v.faceN = s.faceNormal;
    v.flags = g.flags;
    v.geometryId = hit.instanceId + hit.geometryIndex;
    v.prim = hit.prim;
    v.mesh = true;
    v.mirror = (g.flags & MAT_MIRROR) != 0;
    v.t = hit.t;
    const float4 tex = SampleBaseTexture(g, s.uv, lod);
    const float3 texLin = SrgbToLinear(saturate(tex.rgb));
    if ((g.flags & MAT_SCREEN) != 0) {
        v.emission = EmissionAt(g, texLin, 0.0, false);
        return v;
    }
    v.albedo = SrgbToLinear(saturate(MaterialAlbedo(g, tex.rgb)));
    float3 pbrEmissive = 0.0;
    bool pbr = g.pbrIndex != 0xFFFFFFFFu;
    if (pbr) {
        const GpuPbrMaterial m = PbrLoadMaterial((int)g.pbrSrv, g.pbrIndex);
        v.albedo = saturate(PbrAlbedo(m, s.uv, g.diffuse.rgb));
        // a mirror keeps its whole colour (it tints the reflected ray); a metal has no diffuse lobe
        if (!v.mirror) v.albedo *= 1.0 - saturate(PbrSlotMetalness(m.slots[PBR_SLOT_METALNESS], s.uv));
        pbrEmissive = PbrEmissive(m, s.uv);
    }
    v.emission = EmissionAt(g, texLin, pbrEmissive, pbr);
    if (pbr) v.emission += EmissionAt(g, texLin, 0.0, false);
    if (g.flags & MAT_STAGE) v.ambient = SrgbToLinear(saturate(g.ambient * tex.rgb)) * StageGlowLevel() * kGiAmbientEmission;
    return v;
}

// The closest surface along a ray, looking through glass: every pane crossed multiplies `tint` and sets `glass`.
// False = the sky.
bool TraceSurface(float3 origin, float3 dir, float tMin, float alpha, float lod, out GiVertex v, inout float3 tint,
                  out bool glass) {
    v = (GiVertex)0;
    glass = false;
    float travelled = 0.0;
    [loop] for (uint i = 0u; i <= kGiGlassCrossings; ++i) {
        float tMax = 1e5;
        float tFloor = -1.0;
        if (gP0.z > 0.5 && dir.y < -1e-5) {
            const float t = -origin.y / dir.y;
            if (t > tMin && length((origin + dir * t).xz) < kGiFloorExtent) { tFloor = t; tMax = t; }
        }
        RtHit hit;
        if (!TraceClosest(origin, dir, tMin, tMax, alpha, hit)) {
            if (tFloor < 0.0) return false;
            v = FloorVertex(origin, dir, tFloor);
            v.t += travelled;
            return true;
        }
        const RtGeometry g = LoadGeometry(hit.instanceId, hit.geometryIndex);
        if ((g.flags & RTG_TRANSMISSIVE) != 0 && g.pbrIndex != 0xFFFFFFFFu && i < kGiGlassCrossings) {
            glass = true;
            tint *= TransmissiveShadowTint(g, hit.prim, hit.bary, dir, hit.frontFace);
            if (dot(tint, 1.0) <= 1e-4) break;   // absorbed: a black vertex
            travelled += hit.t;
            const float3 p = origin + dir * hit.t;
            float3 fn = FetchSurface(g, hit.prim, hit.bary).faceNormal;
            if (dot(fn, dir) < 0.0) fn = -fn;
            origin = OffsetRayOrigin(p, fn);
            tMin = 0.0;
            continue;
        }
        v = MeshVertex(hit, g, dir, lod + log2(1.0 + hit.t / 40.0));
        v.t += travelled;
        return true;
    }
    tint = 0.0;
    return true;
}

// Sun + one punctual light at a surface, as the diffuse factor of its albedo (irradiance / PI).
float3 DirectLight(float3 pos, float3 n, float3 faceN, uint flags, inout uint rng) {
    float3 e = 0.0;
    const float3 L = -gLightDir;
    const float ndl = dot(n, L);
    if (ndl > 0.0 && dot(faceN, L) > 0.0 && gSunIntensity > 0.0) {
        float3 vis = 1.0;
        if ((flags & MAT_RECEIVE) && gShadowParams.w < 0.5 && gSunShadowParams.x > 0.5)
            vis = saturate(TraceShadowRayTinted(OffsetRayOrigin(pos, faceN),
                                                SampleCone(float2(Rand(rng), Rand(rng)), L, SunShadowConeCos(kGiSunCos)),
                                                1e5, 0xFFu, 0.012));
        e += SrgbToLinear(gLightColor) * (3.0 * gSunIntensity * ndl) *
             ShadowTransmissionRgb(vis, gSunShadowParams.z, gSunShadowColor.rgb);
    }
    // Every light is scored without its shadow and one is kept in proportion (weighted reservoir), so a rig of dozens
    // of narrow spots costs one shadow ray and the estimate stays unbiased.
    const uint nl = min((uint)gNumLights, kGiMaxLights);
    float total = 0.0, kept = 0.0;
    float3 keptE = 0.0, keptDir = 0.0;
    float keptDist = 0.0;
    uint keptI = 0u;
    [loop] for (uint i = 0u; i < nl; ++i) {
        const GiLight l = gGiLights[i];
        if (l.affectDiffuse <= 0.0) continue;
        float3 d = l.pos - pos;
        if (l.isArea > 0.5) {   // a random point of the rectangle, as in the path tracer
            const float3 c = cross(float3(0, 1, 0), l.dir);
            const float cLen = length(c);
            const float3 right = cLen > 1e-4 ? c / cLen : float3(1, 0, 0);
            d += right * ((Rand(rng) - 0.5) * l.areaWidth) + cross(l.dir, right) * ((Rand(rng) - 0.5) * l.areaHeight);
        }
        const float dist = length(d);
        const float3 ld = d / max(dist, 1e-4);
        float atten = PunctualFalloff(dist, l.invRange, l.falloff) * max(dot(n, ld), 0.0);
        if (l.isArea > 0.5) atten *= max(0.0, dot(l.dir, -ld));
        else if (l.cosOuter > -1.0) atten *= smoothstep(l.cosOuter, l.cosInner, dot(-ld, l.dir));
        if (atten <= 0.0) continue;
        const float score = Luminance(l.color) * atten;
        if (score <= 0.0) continue;
        total += score;
        if (Rand(rng) * total < score) {
            kept = score; keptE = l.color * atten; keptDir = ld; keptDist = dist; keptI = i;
        }
    }
    if (kept > 0.0) {
        const GiLight l = gGiLights[keptI];
        if (l.cosOuter > -1.0) keptE *= GoboSample(GoboOf(keptI), pos, l.pos, l.dir, l.cosOuter, 2.0);
        if (l.shadowType > 0.5 && any(keptE > 0.0)) {
            const float vis = Luminance(saturate(TraceShadowRayTinted(OffsetRayOrigin(pos, faceN), keptDir,
                                                                      max(keptDist - 0.05, 0.0), RT_MASK_CHARACTER)));
            keptE *= ShadowTransmission(vis, l.shadowDensity, l.shadowColor);
        }
        e += keptE * (total / kept);
    }
    return e;
}

// Light sampling of the emitters (screens, AutoLuminous, PBR emissive) and of the Physical / image sky, weighted
// against the cosine-sampled ray that continues the path (MIS). `last` = no ray continues it: the full weight.
// Same unit as DirectLight.
float3 SampledEmitters(float3 pos, float3 n, float3 faceN, bool last, inout uint rng) {
    float3 e = 0.0;
    if (EmissiveOn()) {
        EmissiveSample es;
        if (EmissiveSampleResampled(rng, pos, n, faceN, es)) {
            const float3 wi = (es.pos - pos) / es.dist;
            const float cosS = dot(n, wi);
            const float3 Le = EmissiveSampleRadiance(es.tri, es.uv, 2.0);
            if (any(Le > 0.0))
                e += Le * (cosS / PI * es.weight * (last ? 1.0 : MisWeightLight(es.pdf, cosS / PI)) *
                           EmissiveVisible(OffsetRayOrigin(pos, faceN), wi, es.dist, max(Rand(rng), 0.004)));
        }
    }
    if (SkyEnvOn()) {
        float3 wi;
        float pdf;
        if (SkyEnvSample(float2(Rand(rng), Rand(rng)), wi, pdf)) {
            const float cosS = dot(n, wi);
            if (cosS > 0.0 && dot(faceN, wi) > 0.0) {
                const float3 vis = TraceShadowRayTinted(OffsetRayOrigin(pos, faceN), wi, 1e5, 0xFFu);
                e += SkyColor(wi) * vis * (cosS / PI / pdf * (last ? 1.0 : MisWeightLight(pdf, cosS / PI)));
            }
        }
    }
    return e;
}

// Last frame's result at a surface a path landed on, when that surface was on screen: it carries every further bounce.
bool LastFrameGi(GiVertex v, out float3 gi) {
    gi = 0.0;
    if (gP0.w < 0.5) return false;
    const float4 c = mul(float4(v.prevPos, 1.0), gPrevViewProjNoJitter);
    if (c.w <= gNearZ) return false;
    const float2 uv = c.xy / c.w * float2(0.5, -0.5) + 0.5;
    if (any(uv <= 0.0) || any(uv >= 1.0)) return false;
    uint w, h;
    gPrevGi.GetDimensions(w, h);
    const int2 p = (int2)(uv * float2(w, h));
    const float4 g = gPrevGi.Load(int3(p, 0));
    if (g.a <= 0.0 || abs(g.a - c.w) > 0.02 * c.w + 0.1) return false;
    if (dot(OctDecode(gPrevNormal.Load(int3(p, 0)).xy), v.n) < 0.7) return false;
    gi = g.rgb;
    return true;
}

// One path: the radiance arriving at (pos, n) along a cosine-distributed direction, plus the light samples at pos.
float3 GiPath(float3 pos, float3 n, float3 faceN, float2 u, inout uint rng) {
    float3 sum = SampledEmitters(pos, n, faceN, false, rng);
    float3 thr = 1.0;
    float3 dir = CosineSampleHemisphere(u, n);
    float pdf = max(dot(dir, n), 0.0) / PI;
    if (dot(dir, faceN) <= 0.0) return sum;
    float3 from = pos;
    float3 origin = OffsetRayOrigin(pos, faceN);
    const uint bounces = max((uint)gP0.y, 1u);
    uint b = 0u;
    [loop] for (uint step = 0u; step < bounces + 2u; ++step) {
        GiVertex v;
        float3 tint = 1.0;
        bool glass;
        const bool hit = TraceSurface(origin, dir, 0.0, max(Rand(rng), 0.004), 2.0, v, tint, glass);
        thr *= tint;
        if (!hit) {
            const float w = SkyEnvOn() && pdf > 0.0 ? MisWeightBsdf(pdf, SkyEnvPdf(dir)) : 1.0;
            return sum + thr * SkyColor(dir) * w;
        }
        if (any(v.emission > 0.0)) {
            float w = 1.0;
            // behind glass the light sample found nothing (EmissiveVisible): this ray is the whole estimate
            if (!glass && pdf > 0.0 && EmissiveOn() && v.mesh && v.frontFace && EmissiveBase(v.geometryId) != 0xFFFFFFFFu) {
                const float pl = EmissiveHitPdf(v.geometryId, v.prim, v.pos, from);
                if (pl > 0.0) w = MisWeightBsdf(pdf, pl);
            }
            sum += thr * v.emission * w;
        }
        sum += thr * v.ambient;
        if (max(v.albedo.r, max(v.albedo.g, v.albedo.b)) <= 0.004) return sum;
        thr *= v.albedo;
        origin = OffsetRayOrigin(v.pos, v.faceN);
        if (v.mirror) {   // a delta event: emitters found through it keep their full weight
            dir = reflect(dir, v.n);
            pdf = 0.0;
            continue;
        }
        sum += thr * DirectLight(v.pos, v.n, v.faceN, v.flags, rng);
        float3 older;
        if (LastFrameGi(v, older)) return sum + thr * older;
        const bool last = ++b >= bounces;
        sum += thr * SampledEmitters(v.pos, v.n, v.faceN, last, rng);
        if (last) return sum;
        dir = CosineSampleHemisphere(float2(Rand(rng), Rand(rng)), v.n);
        pdf = max(dot(dir, v.n), 0.0) / PI;
        if (dot(dir, v.faceN) <= 0.0) return sum;
        from = v.pos;
    }
    return sum;
}

[numthreads(8, 8, 1)]
void CSRtgi(uint3 id : SV_DispatchThreadID) {
    uint w, h;
    gGiOut.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    const uint2 p = id.xy;

    // The primary surface through the UNJITTERED pixel centre (gInvProj carries the frame's jitter: aim at the shifted
    // point), so a still camera sees the same surface point every frame.
    const float2 uv = (p + 0.5) / float2(w, h);
    const float2 juv = uv + gJitterUv;
    const float4 vv = mul(float4(juv.x * 2.0 - 1.0, 1.0 - juv.y * 2.0, 1.0, 1.0), gInvProj);
    const float3 dir = normalize(mul(normalize(vv.xyz / vv.w), (float3x3)gInvView));
    GiVertex v;
    float3 tint = 1.0;
    bool glass;
    if (!TraceSurface(gEyePos, dir, gNearZ, 0.5, 2.0, v, tint, glass) || v.t <= 0.0) {
        gGiOut[p] = 0.0;
        gNormalOut[p] = 0.0;
        gZOut[p] = 0.0;
        gMotionOut[p] = 0.0;
        return;
    }
    // A mirror shows another surface: the pixel holds the light of what is seen in it (the mirror pass of rtreflect.hlsl
    // reads it), and the denoiser is given the surface's mirror image, which moves and lies on the screen like one.
    float3 seenDir = dir;
    float4 mirrorPlane[kGiMirrors];
    uint mirrors = 0u;
    [loop] while (v.mirror && mirrors < kGiMirrors) {
        const float3 mn = dot(v.n, seenDir) < 0.0 ? v.n : v.faceN;
        const float3 r = reflect(seenDir, mn);
        GiVertex next;
        float3 behind = 1.0;
        if (dot(r, v.faceN) <= 0.0 || !TraceSurface(OffsetRayOrigin(v.pos, v.faceN), r, 0.0, 0.5, 2.0, next, behind, glass) ||
            next.t <= 0.0) break;   // t = 0: glass in the mirror took all the light, there is no surface (its normal is 0)
        mirrorPlane[mirrors++] = float4(mn, dot(mn, v.pos));
        v = next;
        seenDir = r;
    }
    float3 seenPos = v.pos, seenPrev = v.prevPos;
    [loop] for (int m = (int)mirrors - 1; m >= 0; --m) {
        const float4 pl = mirrorPlane[m];
        seenPos -= 2.0 * (dot(seenPos, pl.xyz) - pl.w) * pl.xyz;
        seenPrev -= 2.0 * (dot(seenPrev, pl.xyz) - pl.w) * pl.xyz;
    }
    const float4 cur = mul(float4(seenPos, 1.0), gViewProjNoJitter);
    const float4 prev = mul(float4(seenPrev, 1.0), gPrevViewProjNoJitter);
    gZOut[p] = cur.w;
    gMotionOut[p] = float4((cur.xy / cur.w - prev.xy / max(prev.w, 1e-4)) * float2(0.5, -0.5), prev.w, 0.0);

    // A flat material (anime faces) takes one even fill: the light arriving from the camera's side and above, sampled
    // clear of the face's own nose and fringe, instead of a gradient that would model the face.
    float3 n = v.n, faceN = v.faceN, pos = v.pos;
    const bool flat = (v.flags & MAT_FLAT) != 0;
    if (flat) {
        n = normalize(float3(-seenDir.x, 0.0, -seenDir.z) + float3(0.0, 0.6, 0.0));
        faceN = n;
        pos += n * 0.8;
    }
    float3 seenN = n;
    [loop] for (int k1 = (int)mirrors - 1; k1 >= 0; --k1) seenN = reflect(seenN, mirrorPlane[k1].xyz);
    gNormalOut[p] = float4(OctEncode(seenN), flat ? 1.0 : 0.0, 1.0);

    uint rng = RngSeed(p, (uint)gP1.x, 7u);
    // first direction: an R2 sequence over the frames with a per-pixel shift, so the history averages a well-spread set
    const uint paths = max((uint)gP0.x, 1u);
    const uint k0 = (uint)gP1.x * paths;
    const float2 shift = float2(RandValue(PcgHash(p.x + (p.y << 16))), RandValue(PcgHash(p.y + (p.x << 16) + 77u)));
    float3 sum = 0.0;
    [loop] for (uint i = 0u; i < paths; ++i) {
        const uint k = k0 + i;
        const float2 r2 = float2((k * 3242174889u) >> 8, (k * 2447445414u) >> 8) * (1.0 / 16777216.0);
        float3 c = GiPath(pos, n, faceN, frac(r2 + shift), rng);
        if (any(isnan(c)) || any(isinf(c))) c = 0.0;
        c = max(c, 0.0);
        sum += c * min(1.0, gP1.y / max(Luminance(c), 1e-4));
    }
    gGiOut[p] = float4(sum / paths, 1.0);
}
