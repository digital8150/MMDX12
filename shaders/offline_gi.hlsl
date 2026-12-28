// Offline GI renderer, part 1: irradiance cache + path tracer (see src/render/OfflineRenderer.h for
// the dispatch order). Indirect diffuse at camera hits comes from the irradiance cache built by the
// prepass (Cinema 4D style, see the cache section); everything else is path traced:
//  * Hits the cache does not cover, and every vertex after a mirror bounce, are brute force.
//  * Every vertex takes next-event estimation (soft sun through a cone sample, one punctual light
//    picked by its unshadowed contribution) and continues with a Fresnel-weighted mirror or cosine
//    diffuse bounce, up to kMaxDepth bounces with Russian roulette.
//  * Characters keep the MMD toon look: the camera-facing key light goes through the toon ramp
//    (ToonSun, as in pathtrace.hlsl) and GI adds coloured fill on top. Faces (MAT_FLAT) take an even
//    fill gathered around the view direction that ignores nearby geometry (nose, fringe).
//  * Skin (character texels with a skin tone, SkinWeight) gets subsurface scattering: sun
//    visibility diffused over per-channel scatter radii (soft, red-fringed shadow edges), light
//    leaking past the toon terminator, and translucency of thin backlit parts (ears, fingers)
//    from a traced thickness with per-channel extinction.
//  * Camera: thin lens focused on gP2.y (per-pixel lens samples) and a shutter time gP2.x shared by
//    the whole dispatch: the host rebuilds the character geometry at that time (RtScene::Build) and
//    the camera is interpolated from the shutter-open camera (offline_common.hlsli).
//  * Adaptive sampling: a pixel stops once the standard error of its perceptual luminance drops
//    below a threshold (after a minimum sample count).
//  * S9c in-path medium (full haze): every path segment travels through the frame's medium
//    (medium_common.hlsli: the height fog + the local fog volumes of the single-scatter pass), sampled by delta
//    tracking, with next-event estimation at each scattering event (sun + one punctual light, phase weighted, times
//    the medium transmittance) and the path continuing in a Henyey-Greenstein direction; the surface shadow rays are
//    dimmed by the medium too. GpuMedium::mode 0 (t5 space1) = today's code, no tracking loop entered.
//    Defining MMDX_MEDIUM_SINGLE_EVENT limits the medium to ONE event per path with sun + punctual NEE only (the S9c
//    correctness check against the single-scatter pass; a temporary build define, never set by the app).
//
// UAV table (identical for every kernel in this file):
//   u0 accum         RGBA32F image: radiance sum rgb, a = samples
//   u1 albedo accum  RGBA32F image: primary albedo sum rgb (1 for sky), a = primary hit count
//   u2 moments       RG32F image: sum of t, sum of t^2 (t = perceptual luminance of a sample)
//   u3 gbuffer       RGBA32F image: world normal of sample 0, w = view depth (1e6 = sky)
//   u4 counter       R32_UINT 1x1: pixels that traced in this dispatch (CSRender adds)
//   u5 outline accum RGBA32F image: sum of the per-iteration outline layers (only cleared here)
// Root constants:
//   gP0 = (seed, studioFloor, sampleIndex, minSamples)
//   gP1 = (imageWidth, imageHeight, 0, error threshold)
//   gP2 = (shutter time 0..1, focus distance (view z, <= 0: pinhole), lens radius, 0)
#include "rt_common.hlsli"   // includes common.hlsli
#include "light_pick.hlsli"   // S7a: the punctual-light CDF pick
#include "gobo.hlsli"        // S7b: spot gobos (the light lists below)
#include "offline_common.hlsli"
#include "dielectric.hlsli"
#include "offline_glass.hlsli"
#include "medium_common.hlsli"   // S9c: the in-path medium (fog_shapes.hlsli + the GpuMedium buffer t5 space1)
#define PBR_SAMPLE_LEVEL0     // compute: no screen-space gradients
#include "pt_pbr.hlsli"
#define EMISSIVE_CANDIDATES 8   // table samples per emissive light pick (resampled)
#include "emissive_nee.hlsli"   // S8a: emissive-triangle NEE + MIS (needs the PBR record decode)
#include "sky_env.hlsli"        // S9b-2: the sky as an importance-sampled light
// S9b-3: the Sky light's image (SkyColor's gSkyParams.x > 1.5 branch); the RT bindless texture table
#define SKY_MAP_TEX(i) gBindlessTex[NonUniformResourceIndex((uint)(i))]
#define SKY_MAP_SAMPLER gRtWrap
#include "sky_map.hlsli"
cbuffer PassCB : register(b1) { float4 gP0; float4 gP1; float4 gP2; float4 gP3; };
// Debug (OfflineJobDesc::lightDebugOff, RenderTypes.h kLightOff*): gP3.w = light classes switched off for every kernel
// that lights (CSRender, CSPrepassLevel, CSPrepassDisplay). 0 = all on, the normal image. An off class neither lights
// surfaces / the medium (its NEE is skipped) nor counts when a non-primary ray finds it; the camera still sees it.
static const uint kLightOffSun = 1u, kLightOffPunctual = 2u, kLightOffEmissive = 4u, kLightOffSky = 8u;
bool LightOff(uint bit) { return ((uint)gP3.w & bit) != 0u; }
SamplerState gPoint : register(s0);
SamplerState gLinear : register(s1);
SamplerState gLinearWrap : register(s2);
#ifdef MMDX_PT_PACK
#include "pt_pack_api.hlsli"
#include "pt_pack_glue.hlsli"
#include MMDX_PT_PACK
#endif

RWTexture2D<float4> gAccum : register(u0);
RWTexture2D<float4> gAlbedoAccum : register(u1);
RWTexture2D<float2> gMoments : register(u2);
RWTexture2D<float4> gGbuffer : register(u3);
RWTexture2D<uint> gCounter : register(u4);
RWTexture2D<float4> gEdgeAccum : register(u5);
RWTexture2D<uint> gGbufId : register(u6);

struct PtLight {
    float3 pos; float invRange;
    float3 color; float cosOuter;
    float3 dir; float cosInner;
    float shadowSlice; float shadowType; float shadowSoftness; float shadowDensity;
    float3 shadowColor; float falloff;
    float affectDiffuse; float affectSpecular; float pointShadowSlice;
    float volumetric;   // S9: the light's share of the haze (GpuLight::_pad, 1 = physical)
    float areaWidth; float areaHeight; float isArea;
    float aniso;        // S9: this light's scattering anisotropy (GpuLight::_pad2); -1 = the fog's own
};
StructuredBuffer<PtLight> gPtLights : register(t2, space1);

static const float kSunCosMax = 0.99978;      // ~1.2 degree sun: soft, contact-hardening shadows
// Under the roof of a stage with `environment.shade: "physical"` the sun comes in through windows, often far from what it
// lights: the wide disc would melt a stained glass picture that the other paths draw. There the disc is the path
// tracer's (pathtrace.hlsl kSunCosMax).
float GiSunCos() { return gAutoLumParams.z > 0.5 ? 0.99996 : kSunCosMax; }
// The shafts in the air there take the real sun (0.27 degrees): they run for hundreds of units behind the window, and the
// real-time haze draws them with a point sun.
float GiShaftCos() { return gAutoLumParams.z > 0.5 ? 0.999989 : kSunCosMax; }
static const float kFloorExtent = 900.0;      // same as mmd.hlsl
static const float kAmbientEmission = 0.7;    // stage ambient emitted as light (raster unlit stage ~0.62 of lit)
float GiStageGlow() { return gAutoLumParams.z > 0.5 ? 0.5 : kAmbientEmission; }   // under a roof: the real-time paths' share
static const float kToonIndirect = 0.6;       // GI fill on characters, on top of the toon key light
static const float kFlatGatherSkip = 1.5;     // faces: fill rays ignore geometry closer than this
static const uint kMaxDepth = 12u;
static const float kFirefly = 24.0;           // per-sample luminance clamp
static const float kHaze = 0.35;
// S9c: the medium NEE weights of the single-scatter pass (offline_volumetric.hlsl CSVolMarch: spotBoost / pointBoost)
static const float kMediumSpotBoost = 3.0;
static const float kMediumPointBoost = 0.45;
// Skin SSS (MMD units: 1 ~ 8 cm). Scatter radii diffuse the incident sun (red travels furthest);
// transmission depths drive the translucency of thin parts.
static const float3 kSkinRadius = float3(0.16, 0.07, 0.04);
static const float3 kSkinDepth = float3(0.18, 0.06, 0.035);
static const float3 kSkinScatterTint = float3(1.0, 0.36, 0.22);  // light leaking past the terminator
static const float kSkinThicknessMax = 0.8;     // thicker than this transmits nothing
static const float kSkinTranslucency = 0.6;              // aerial perspective, the raster default fog (composite.hlsl)

float3 SunIrradiance() { return SrgbToLinear(gLightColor) * (PI * 3.0) * gSunIntensity; }

// Radiance of rays that leave the scene. With the studio floor the world below the horizon is
// the faded-out cyclorama, i.e. the horizon colour (mmd.hlsl PSFloor fades to it).
float3 Background(float3 d) {
    if (gP0.y > 0.5 && d.y < 0.0) return SkyColor(normalize(float3(d.x, 0.0, d.z) + float3(0, 1e-4, 0)));
    return SkyColor(d);
}

float Perceptual(float3 c) {
    float l = Luminance(max(c, 0.0));
    return pow(l / (1.0 + l), 1.0 / 2.2);
}

// Uniform unit-disk sample (Shirley-Chiu concentric map).
float2 ConcentricDisk(float2 u) {
    float2 o = u * 2.0 - 1.0;
    if (o.x == 0.0 && o.y == 0.0) return 0.0;
    float r, phi;
    if (abs(o.x) > abs(o.y)) {
        r = o.x;
        phi = (PI / 4.0) * (o.y / o.x);
    } else {
        r = o.y;
        phi = (PI / 2.0) - (PI / 4.0) * (o.x / o.y);
    }
    return r * float2(cos(phi), sin(phi));
}

// ---- analytic props: glass box and softboxes (render benchmark scene) ------------------------
// The glass box (geometry in offline_glass.hlsli) is a smooth dielectric with dispersion (one hero
// colour channel per path once it refracts) and Beer-Lambert absorption inside.

// FresnelDielectric / the refraction step live in dielectric.hlsli (shared with the S2b mesh dielectrics).

// Index of refraction for the path's hero channel (-1: none chosen yet, green).
float GlassIor(int ch) { return gGlassParams.z + gGlassParams.w * 0.5 * (float)((ch < 0 ? 1 : ch) - 1); }

// Smooth dielectric scattering at a glass crossing (n faces the incoming ray): Fresnel-weighted
// choice between mirror reflection and refraction, through the same dielectric step a transmissive
// mesh uses with its own ior (dielectric.hlsli). The first refraction of a path picks its hero
// colour channel (dispersion): the throughput keeps that channel only, x3.
float3 GlassScatter(float3 d, float3 n, bool inside, inout int ch, inout float3 T, inout uint rng, out bool refracted) {
    refracted = false;
    const float u = Rand(rng);
    const float ior = GlassIor(ch);
    float eta = inside ? 1.0 / ior : ior;
    if (u < FresnelDielectric(saturate(dot(-d, n)), eta)) return reflect(d, n);
    if (ch < 0 && gGlassParams.w > 0.0) {
        ch = min((int)(Rand(rng) * 3.0), 2);
        T *= float3(ch == 0, ch == 1, ch == 2) * 3.0;
    }
    return DielectricRefract(d, n, inside, GlassIor(ch), refracted);
}

// Transparent shadow of the glass along a shadow ray: interface transmission at both crossings and
// Beer-Lambert absorption over the chord (the light is attenuated, not bent).
float3 GlassShadow(float3 o, float3 d, float tMax) {
    if (!GlassOn()) return 1.0;
    float tE, tX;
    float3 nE, nX;
    bool inE, inX;
    float3 tr = 1.0;
    if (!GlassIntersect(o, d, 0.0, tMax, tE, nE, inE)) return 1.0;
    float ior = gGlassParams.z;
    if (inE) {   // starts inside: only the exit
        tr *= 1.0 - FresnelDielectric(saturate(dot(d, nE)), 1.0 / ior);
        return tr * exp(-gGlassAbsorb.xyz * tE);
    }
    tr *= 1.0 - FresnelDielectric(saturate(-dot(d, nE)), ior);
    float3 p = o + d * (tE + kGlassEps * 4.0);
    if (GlassIntersect(p, d, 0.0, max(tMax - tE, 0.0), tX, nX, inX)) {
        tr *= 1.0 - FresnelDielectric(saturate(dot(d, nX)), 1.0 / ior);
        tr *= exp(-gGlassAbsorb.xyz * tX);
    } else {
        tr *= exp(-gGlassAbsorb.xyz * max(tMax - tE, 0.0));
    }
    return tr;
}

// Closest softbox (one-sided emissive rectangle, emitting on the side of cross(U, V)) in (tMin, tMax).
bool SoftboxIntersect(float3 o, float3 d, float tMin, float tMax, out float tHit, out float3 L) {
    tHit = tMax;
    L = 0;
    bool hit = false;
    [unroll] for (int i = 0; i < 2; ++i) {
        float4 c = gSoftbox[i * 4];
        if (c.w < 0.5) continue;
        float3 U = gSoftbox[i * 4 + 1].xyz, V = gSoftbox[i * 4 + 2].xyz;
        float3 n = cross(U, V);
        float dn = dot(d, n);
        if (dn >= 0.0) continue;
        float th = dot(c.xyz - o, n) / dn;
        if (th <= tMin || th >= tHit) continue;
        float3 p = o + d * th - c.xyz;
        if (abs(dot(p, U)) > dot(U, U) || abs(dot(p, V)) > dot(V, V)) continue;
        tHit = th;
        L = gSoftbox[i * 4 + 3].xyz;
        hit = true;
    }
    return hit;
}

// ---- scene ------------------------------------------------------------------------------

struct Surf {
    float3 pos, n, faceN;   // normals face the incoming ray
    float3 albedo;          // linear
    float3 emission;        // linear radiance (stage ambient, softboxes)
    float3 tableEmission;   // S8a: the part of `emission` the emissive-triangle pick table models (screen radiance /
                            // AutoLuminous): next-event estimated as well, so its BSDF-sampled hits take the MIS weight
    float refl, rough;
    bool character, flat, receive;
    bool glass, inside;     // glass crossing; inside = leaving the glass body
    bool backFace;          // S2b: the ray hit the back face of the mesh (it is inside a transmissive body)
    bool emitter;           // softbox: the path ends here with `emission`
    bool pbr;               // the mesh hit has a PBR record (pt_pbr decoded into `pb`)
    RtGeometry g;           // undefined for the studio floor and the props
    uint geomId, prim;      // S8a: the hit's RtGeometry index and primitive (the emissive table lookup)
    float4 tex;
    float2 uv;
    float4 uv1, uv2;        // additional UV1/UV2 (zero for the floor / props)
    PtPbrSurface pb;        // PBR record (valid when `pbr`)
};

// Closest surface along a ray: meshes (stochastic alpha), the analytic studio floor, the glass box
// (unless skipGlass: the prepass sees straight through it) and the softboxes.
bool TraceScene(float3 o, float3 d, float tMin, inout uint rng, float lod, out Surf s, out float t,
                bool skipGlass = false) {
    s = (Surf)0;
    t = 1e5;
    float tMax = 1e5;
    bool floorHit = false;
    float tProp;
    float3 propN, propL;
    bool propInside;
    int prop = 0;   // 1 glass, 2 softbox
    if (!skipGlass && GlassIntersect(o, d, tMin, tMax, tProp, propN, propInside)) {
        tMax = tProp;
        prop = 1;
    }
    float tBox;
    if (SoftboxIntersect(o, d, tMin, tMax, tBox, propL)) {
        tMax = tBox;
        tProp = tBox;
        prop = 2;
    }
    if (gP0.y > 0.5 && d.y < -1e-5) {
        float tf = -o.y / d.y;
        // The floor dissolves into the sky with distance like the raster cyclorama (mmd.hlsl
        // PSFloor): stochastic coverage, so camera rays and GI see the same seamless fade.
        float r = length((o + d * tf).xz);
        if (tf > tMin && tf < tMax && r < kFloorExtent && Rand(rng) >= smoothstep(260.0, 820.0, r)) {
            tMax = tf;
            floorHit = true;
        }
    }
    RtHit hit;
    bool mesh = TraceClosest(o, d, tMin, tMax, max(Rand(rng), 0.004), hit);
    if (!mesh && !floorHit && prop == 0) return false;
    if (!mesh && !floorHit) {
        t = tProp;
        s.pos = o + d * t;
        if (prop == 2) {
            s.emitter = true;
            s.emission = propL;
            s.n = -d;
            s.faceN = -d;
            return true;
        }
        s.glass = true;
        s.inside = propInside;
        s.n = dot(propN, d) > 0.0 ? -propN : propN;   // toward the incoming ray
        s.faceN = s.n;
        s.albedo = 1.0;
        s.refl = 1.0;
        return true;
    }
    if (mesh) {
        t = hit.t;
        RtGeometry g = LoadGeometry(hit.instanceId, hit.geometryIndex);
        RtSurface sf = FetchSurface(g, hit.prim, hit.bary);
        s.geomId = hit.instanceId + hit.geometryIndex;   // index into the RtGeometry table
        s.prim = hit.prim;
        s.backFace = dot(sf.faceNormal, d) > 0.0;   // S2b: the geometric normal faces away from the ray
        if (s.backFace) sf.faceNormal = -sf.faceNormal;
        if (dot(sf.normal, sf.faceNormal) < 0) sf.normal = -sf.normal;
        float4 tex = SampleBaseTexture(g, sf.uv, lod);
        s.g = g;
        s.tex = tex;
        s.uv = sf.uv;
        s.uv1 = sf.uv1;
        s.uv2 = sf.uv2;
        s.pos = sf.pos;
        s.n = sf.normal;
        s.faceN = sf.faceNormal;
        s.albedo = SrgbToLinear(saturate(MaterialAlbedo(g, tex.rgb)));
        s.character = (g.flags & MAT_STAGE) == 0;
        s.flat = (g.flags & MAT_FLAT) != 0;
        s.receive = (g.flags & MAT_RECEIVE) != 0;
        float r = g.reflectivity;
        if (!s.character) r = saturate(r + gFloorGloss * smoothstep(0.82, 0.97, sf.normal.y));
        s.refl = r;
        s.rough = clamp(sqrt(2.0 / (g.specularPower + 2.0)), 0.03, 0.6);
        bool canPbr = !(g.flags & MAT_SCREEN) && (g.pbrIndex != 0xFFFFFFFFu);
        bool packShaded = false;
#ifdef MMDX_PT_PACK
        // S6b: a material a live pack record shades (a character's pack, or a stage part's bundled surface pack) takes
        // the pack's shading, not the engine's ambient-only stage term; the render loop's pack path composes the direct
        // term. A kPackClassOff material keeps the default shading.
        packShaded = !(g.flags & MAT_SCREEN) && (g.flags & RTG_PT_PACK) != 0 &&
                     LoadPtPackRecord(g.packSrv).materialClass != PACK_CLASS_OFF;
        // a PT pack wins over the record (raster rule): keep the plain surface the pack expects
        if (canPbr && packShaded) canPbr = false;
#endif
        s.emission = (s.character || packShaded)
                         ? 0.0
                         : SrgbToLinear(saturate(g.ambient * tex.rgb)) * StageGlowLevel() *
                               ((g.flags & MAT_MIRROR) != 0 ? 0.0 : GiStageGlow());   // a mirror has no glow of its own
        // AutoLuminous (そぼろ) / S5 screens: the emission terms the emissive-triangle pick table samples as well (see
        // emissive_nee.hlsli). Kept apart from the ambient term: only this part takes the emissive MIS weight.
        s.tableEmission = EmissionAt(g, SrgbToLinear(saturate(tex.rgb)), 0.0, false);
        s.emission += s.tableEmission;
        // S5: a stage screen surface emits its texture and nothing else (black behind it, no ambient / bounce).
        if (g.flags & MAT_SCREEN) {
            s.emission = s.tableEmission;
            s.albedo = 0.0;
            s.refl = 0.0;
        }
        if (canPbr) {   // PBR record: mapped normal, albedo, GGX, AO, emissive
            s.pb = PtPbrDecode(hit.prim, g, sf, sf.normal, g.diffuse.rgb);
            s.n = s.pb.N;
            s.albedo = s.pb.baseColor;
            s.refl = saturate(Luminance(s.pb.f0) * (1.0 - s.pb.rough));
            s.rough = s.pb.rough;
            s.pbr = true;
            // S8a: the record's emissive is a pick-table emitter as well (EmissiveSampleRadiance), so it travels with
            // the MIS-weighted table emission (the gather paths now see it too)
            s.tableEmission += s.pb.emissive;
            s.emission += s.pb.emissive;
        }
    } else {
        t = tMax;
        s.pos = o + d * t;
        s.n = float3(0, 1, 0);
        s.faceN = s.n;
        float r = length(s.pos.xz);
        const bool custom = gFloorParams.w >= 0.0;
        s.albedo = lerp(custom ? gFloorParams.xyz : float3(0.80, 0.83, 0.86), gSkyHorizon * 0.95, smoothstep(40.0, 420.0, r));
        s.refl = (custom ? gFloorParams.w : 0.42) * (1.0 - smoothstep(120.0, 600.0, r));
        s.rough = 0.12;
        s.receive = true;
    }
    return true;
}

// Camera ray through `pix` (pixel units) at this dispatch's shutter time, from a point on the lens.
void CameraRay(float2 pix, float2 lensU, out float3 o, out float3 d) {
    float2 uv = pix * gInvViewportSize;
    float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    float4 v = mul(float4(ndc, 1.0, 1.0), gInvProj);
    float3 vd = normalize(v.xyz / v.w);
    float3x3 basis;
    float3 eye;
    OfflineCameraAt(gP2.x, basis, eye);
    float3 lens = 0;
    if (gP2.y > 0.0 && gP2.z > 0.0) {
        lens = float3(ConcentricDisk(lensU) * gP2.z, 0.0);
        vd = normalize(vd * (gP2.y / vd.z) - lens);   // toward the in-focus point
    }
    o = eye + mul(lens, basis);
    d = normalize(mul(vd, basis));
}

// ---- lighting ---------------------------------------------------------------------------

// ---- S9c: the in-path medium (medium_common.hlsli) -------------------------------------------
// The GI paths travel through the same haze the single-scatter pass marches (level of detail: every segment of every
// path). Cheap helpers so mode 0 (the default when the haze is off) runs the old code and consumes no random numbers:
// every call below returns 1 / does nothing while gMedium[0].mode == 0.

// Transmittance of the medium between o and a light / the sky (shadow rays).
float MediumShadowT(float3 o, float3 d, float tMax, inout uint rng) {
#ifdef MMDX_MEDIUM_SINGLE_EVENT
    return 1.0;   // validation: the single-scatter pass only dims by the camera path (lit * T + L)
#endif
    return MediumOn() ? MediumTransmittance(o, d, tMax, rng) : 1.0;
}

// The haze's phase function for a light sampled in it. Under a roof (environment.shade "physical") the three octaves of
// volumetric_froxel.hlsl VolPhaseMS and its spot boost, so the shafts hang in the air as brightly as in the real-time view.
float MediumPhase(float c, float g) {
    if (gAutoLumParams.z < 0.5) return HgEval(c, g);
    return HgEval(c, g) + 0.5 * HgEval(c, g * 0.5) + 0.25 * HgEval(c, g * 0.25);
}
float MediumSpotBoost() { return gAutoLumParams.z > 0.5 ? 6.0 : kMediumSpotBoost; }

// The sun's in-scattered radiance at p towards a path that travels along d (phase x tinted visibility): the same soft cone
// the surfaces sample, the single pass's sun colour (offline_volumetric.hlsl CSVolMarch).
float3 MediumSunAt(float3 p, float3 d, inout uint rng) {
    if (LightOff(kLightOffSun)) return 0;
    const float3 sd = SampleCone(float2(Rand(rng), Rand(rng)), -gLightDir, SunShadowConeCos(GiShaftCos()));
    float3 visSun = 1.0;
    if (gSunShadowParams.x >= 0.5) {
        visSun = ShadowTransmissionRgb(TraceShadowRayTinted(p, sd, 1e5, 0xFFu), gSunShadowParams.z, gSunShadowColor.rgb);
        if (all(visSun <= 0.0)) return 0;
    }
    visSun *= MediumShadowT(p, sd, 1e5, rng);   // the medium between the point and the sun
    const float3 sunCol = SrgbToLinear(gLightColor) / SrgbToLinear(float3(0.6, 0.6, 0.6)) * gSunIntensity;
    return sunCol * (gMedium[0].sunVolumetric * MediumPhase(dot(d, sd), gMedium[0].sunG)) * visSun;
}

// The sun's in-scattering on the segment [0, tEnd], sampled along it rather than at the path's scattering events. In a
// thin haze an event is rare (5 % of the paths) and each one carries the sun's whole forward lobe, far above the
// per-sample clamp (kFirefly): the shafts lost more than half their light and the rest came out as noise.
// The camera's segment takes stratified samples; a bounce segment is sampled one time in four.
static const uint kMediumSunSamples = 3u;
float3 MediumSunSegment(float3 o, float3 d, float tEnd, bool primary, inout uint rng) {
#ifdef MMDX_MEDIUM_SINGLE_EVENT
    return 0;   // validation: the event's NEE
#endif
    if (gMedium[0].sunVolumetric <= 0.0 || gSunIntensity <= 0.0 || LightOff(kLightOffSun)) return 0;
    const float2 seg = MediumRange(o, d, tEnd);
    if (seg.x >= seg.y) return 0;
    uint n = kMediumSunSamples;
    float scale = 1.0;
    if (!primary) {
        if (Rand(rng) >= 0.25) return 0;
        n = 1u;
        scale = 4.0;
    }
    const float dt = (seg.y - seg.x) / float(n);
    float3 L = 0;
    [loop] for (uint i = 0u; i < n; ++i) {
        const float t = seg.x + (float(i) + Rand(rng)) * dt;
        const float3 p = o + d * t;
        const float3 sigmaS = MediumAlbedo(p) * MediumSigma(p);
        if (all(sigmaS <= 0.0)) continue;
        L += sigmaS * MediumSunAt(p, d, rng) * (MediumTransmittance(o, d, t, rng) * dt);
    }
    return L * scale;
}

// In-scattered radiance at a medium collision p looking along d (the path's direction): next-event estimation to the
// sun and (S9c-2: only in the validation build) to one punctual light. The visibility is the tinted mesh shadow ray
// times the medium transmittance along it.
float3 MediumNee(float3 p, float3 d, inout uint rng) {
    float3 L = 0;
#ifdef MMDX_MEDIUM_SINGLE_EVENT
    L += MediumSunAt(p, d, rng);   // the app takes the sun per segment (MediumSunSegment)
#endif
    // S9c-2: the punctual / spot lights are equiangular light samples per segment (MediumPunctualSegment), not events:
    // their in-scattering is not a density along the path, so the deltas-tracking estimator does not own it. Only the
    // S9c validation build (which compares against the single pass's march) keeps the event's punctual NEE.
#ifdef MMDX_MEDIUM_SINGLE_EVENT

    // punctual: one light by its unshadowed contribution (weights = the single pass's in-scattering integrand)
    const uint nl = LightOff(kLightOffPunctual) ? 0u : (uint)gNumLights;   // debug: punctual class off
    float total = 0.0;
    [loop] for (uint i = 0; i < nl; ++i) {
        PtLight l = gPtLights[i];
        if (l.volumetric <= 0.0) continue;
        float3 dv = l.pos - p;
        float dL = length(dv);
        float3 ld = dv / max(dL, 1e-4);
        float atten = PunctualFalloff(dL, l.invRange, (int)l.falloff);
        if (l.cosOuter > -1.0) atten *= smoothstep(l.cosOuter, l.cosInner, dot(-ld, l.dir));
        else if (l.isArea > 0.5) atten *= max(0.0, dot(l.dir, -ld));
        if (atten <= 0.0) continue;
        const float g = l.aniso > -0.99 ? l.aniso : gMedium[0].g;
        total += Luminance(l.color * (l.volumetric * atten * HgEval(dot(d, ld), g)));
    }
    if (total > 0.0) {
        const float u = Rand(rng) * total;
        int picked = -1;
        float w = 0.0;
        float acc = 0.0;   // walked weight before this light
        [loop] for (uint i = 0; i < nl; ++i) {
            PtLight l = gPtLights[i];
            if (l.volumetric <= 0.0) continue;
            float3 dv = l.pos - p;
            float dL = length(dv);
            float3 ld = dv / max(dL, 1e-4);
            float atten = PunctualFalloff(dL, l.invRange, (int)l.falloff);
            if (l.cosOuter > -1.0) atten *= smoothstep(l.cosOuter, l.cosInner, dot(-ld, l.dir));
            else if (l.isArea > 0.5) atten *= max(0.0, dot(l.dir, -ld));
            if (atten <= 0.0) continue;
            const float g = l.aniso > -0.99 ? l.aniso : gMedium[0].g;
            w = Luminance(l.color * (l.volumetric * atten * HgEval(dot(d, ld), g)));
            picked = (int)i;
            if (w > 0.0) {
                if (u <= acc + w) break;
                acc += w;
            }
        }
        if (picked >= 0 && w > 0.0) {
            PtLight l = gPtLights[(uint)picked];
            float3 dv = l.pos - p;
            float dL = length(dv);
            float3 ld = dv / max(dL, 1e-4);
            float atten = PunctualFalloff(dL, l.invRange, (int)l.falloff);
            if (l.cosOuter > -1.0) atten *= smoothstep(l.cosOuter, l.cosInner, dot(-ld, l.dir));
            else if (l.isArea > 0.5) atten *= max(0.0, dot(l.dir, -ld));
            const float g = l.aniso > -0.99 ? l.aniso : gMedium[0].g;
            const bool spot = l.cosOuter > -1.0;
            const float boost = spot ? kMediumSpotBoost : kMediumPointBoost;
            float3 vis = 1.0;
            if (l.shadowType != 0.0) {
                vis = ShadowTransmissionRgb(TraceShadowRayTinted(p, ld, max(dL - 0.05, 0.0), RT_MASK_CHARACTER),
                                            l.shadowDensity, l.shadowColor);
            }
            vis *= MediumShadowT(p, ld, max(dL - 0.05, 0.0), rng);
            // S7b: a spot's gobo dims / tints its in-scattering at the sample point (+1 mip: the volume is noisy)
            const float3 lc = spot ? l.color * GoboSample(GoboOf((uint)picked), p, l.pos, l.dir, l.cosOuter, 1.0)
                                   : l.color;
            L += lc * (boost * l.volumetric) * (atten * HgEval(dot(d, ld), g)) * (total / w) * vis;
        }
    }
#endif
    return L;
}

// ---- S9c-2: equiangular punctual / spot light in-scattering on one path segment ----------------
// The punctual lights are delta lights: a path can never hit them, so their in-scattered radiance along a segment is the
// whole radiance they add to the medium there (only glass crossings of the segment clip it, as for any light). It is
// estimated per segment, independent of the medium's scattering events:
//
//   L = sum_lights int_a^b sigma_s(p(t)) * T(o->p(t)) * phase(d, ld) * Li(p(t)) * T(p(t)->light) dt
//
// with [a, b] the segment [0, tEnd] clipped to the haze sphere (MediumRange), the light's range sphere and, for a spot,
// its cone -- so a beam that only clips the segment still gets samples inside it. t is drawn with the equiangular
// (Kulla & Fajardo 2012) distribution around the light (MediumEquiangular), which for a point light makes
// 1 / pdf * T(o->p) ~ constant, so the estimate does not spike where the delta-tracking distance sampler rarely puts
// its events (a narrow cone seen along a long segment). Every light takes one sample (gNumLights <=
// kMediumAllLights), else one light is picked with the weights MediumNee used (total / w compensates, so the mean is
// the all-light sum).
//
// The scattering albedo is part of sigma_s here (unlike the collision event's NEE, which the path's albedo roulette
// weights), so the single-scatter energy matches the single pass's march.
static const uint kMediumAllLights = 8u;
// S7a: above this many lights the segment pick stops scoring every light and samples the frame's power CDF instead.
static const uint kMediumScoredLights = 64u;

// The part of the segment [0, tEnd] where light `l` can reach the medium: the haze sphere (MediumRange), the light's
// range sphere and, for a spot, its cone. Empty when x >= y.
float2 MediumLightRange(PtLight l, float3 o, float3 d, float tEnd) {
    const float2 seg = MediumRange(o, d, tEnd);
    if (seg.x >= seg.y) return float2(1, 0);
    float2 s = MediumRaySphere(o, d, l.pos, 1.0 / max(l.invRange, 1e-6), seg.y);
    s.x = max(s.x, seg.x);
    if (l.cosOuter > -1.0 && s.x < s.y) s = MediumRayCone(o, d, l.pos, l.dir, l.cosOuter, s.x, s.y);
    return s;
}

// The light's haze radiance at `p` (the pick's weight): falloff * phase * the light's haze share, with the spot cone /
// area window exactly as MediumNee's pick computed it.
float MediumPickWeight(PtLight l, float3 p, float3 d) {
    float3 dv = l.pos - p;
    float dL = length(dv);
    float atten = PunctualFalloff(dL, l.invRange, (int)l.falloff);
    if (l.cosOuter > -1.0) atten *= smoothstep(l.cosOuter, l.cosInner, dot(-dv / max(dL, 1e-4), l.dir));
    else if (l.isArea > 0.5) atten *= max(0.0, dot(l.dir, -dv / max(dL, 1e-4)));
    const float g = l.aniso > -0.99 ? l.aniso : gMedium[0].g;
    return Luminance(l.color * (l.volumetric * atten * HgEval(dot(d, dv / max(dL, 1e-4)), g)));
}

// The pick's score: the weight at the middle of the light's own clipped interval (the stretch of the segment it actually
// lights, so a beam that clips the segment scores by its in-beam radiance, not by a window test at one fixed point),
// floored by a tiny share of the light's haze so the pick covers every light with a nonempty interval. Any pick is
// unbiased (total / w compensates); the floor only removes a support hole (a phase lobe facing away from the segment).
float MediumPickScore(PtLight l, float3 o, float3 d, float tEnd) {
    const float2 s = MediumLightRange(l, o, d, tEnd);
    if (s.x >= s.y) return 0.0;
    return MediumPickWeight(l, o + d * (0.5 * (s.x + s.y)), d) + 1e-4 * Luminance(l.color * l.volumetric);
}

// One equiangular sample of light `l` on the segment [0, tEnd] (0 when the segment misses it): see the block comment.
float3 MediumPunctualLight(PtLight l, uint lightIndex, float3 o, float3 d, float tEnd, float scale,
                           inout uint rng) {
    const float2 s = MediumLightRange(l, o, d, tEnd);
    if (s.x >= s.y) return 0;
    float pdf;
    const float t = MediumEquiangular(o, d, l.pos, s.x, s.y, Rand(rng), pdf);
    if (pdf <= 0.0) return 0;
    float3 p = o + d * t;
    float3 dv = l.pos - p;
    float dL = length(dv);
    float3 ld = dv / max(dL, 1e-4);
    float atten = PunctualFalloff(dL, l.invRange, (int)l.falloff);
    if (l.cosOuter > -1.0) atten *= smoothstep(l.cosOuter, l.cosInner, dot(-ld, l.dir));
    else if (l.isArea > 0.5) atten *= max(0.0, dot(l.dir, -ld));
    if (atten <= 0.0) return 0;
    const float g = l.aniso > -0.99 ? l.aniso : gMedium[0].g;
    const float boost = l.cosOuter > -1.0 ? MediumSpotBoost() : kMediumPointBoost;
    // the tinted mesh shadow ray and the medium between the sample and the light (as MediumNee's punctual part)
    float3 vis = 1.0;
    if (l.shadowType != 0.0) {
        vis = ShadowTransmissionRgb(TraceShadowRayTinted(p, ld, max(dL - 0.05, 0.0), RT_MASK_CHARACTER),
                                    l.shadowDensity, l.shadowColor);
    }
    vis *= MediumShadowT(p, ld, max(dL - 0.05, 0.0), rng);
    const float3 sigmaS = MediumAlbedo(p) * MediumSigma(p);
    const float Tview = MediumTransmittance(o, d, t, rng);
    // S7b: a spot's gobo dims / tints its in-scattering at the sample point (+1 mip: the volume is noisy)
    const float3 lc = l.cosOuter > -1.0 ? l.color * GoboSample(GoboOf(lightIndex), p, l.pos, l.dir, l.cosOuter, 1.0)
                                        : l.color;
    const float3 Li = lc * (atten * (boost * l.volumetric)) * MediumPhase(dot(d, ld), g);
    return sigmaS * Li * (Tview * scale * vis / pdf);
}

// The punctual / spot lights' in-scattered radiance on this segment (see the block comment above).
float3 MediumPunctualSegment(float3 o, float3 d, float tEnd, inout uint rng) {
#ifdef MMDX_MEDIUM_SINGLE_EVENT
    return 0;   // validation: the event's punctual NEE below is the whole punctual contribution (matches the single pass)
#endif
    const uint nl = (uint)gNumLights;
    if (nl == 0u || LightOff(kLightOffPunctual)) return 0;   // debug: punctual class off
    if (nl <= kMediumAllLights) {
        float3 L = 0;
        [loop] for (uint i = 0; i < nl; ++i) {
            PtLight l = gPtLights[i];
            if (l.volumetric <= 0.0) continue;
            L += MediumPunctualLight(l, i, o, d, tEnd, 1.0, rng);
        }
        return L;
    }
    // one light by its unshadowed contribution (the pick MediumNee's punctual part used): each light is scored at the
    // middle of the stretch of this segment it lights, and total / w makes the one-sample mean the all-light sum.
    if (MediumRange(o, d, tEnd).x >= MediumRange(o, d, tEnd).y) return 0;
    // S7a: with more than kMediumScoredLights lights two scoring passes per segment cost too much: one sample of the
    // frame's power CDF instead (weight 1 / pdf; position-blind, so noisier per sample, but O(log lights)).
    if (nl > kMediumScoredLights && (int)gLightCdf.x >= 0) {
        float pdf = 0.0;
        const uint li = LightCdfPick(Rand(rng), nl, pdf);
        if (pdf <= 0.0) return 0;
        PtLight l = gPtLights[li];
        if (l.volumetric <= 0.0) return 0;
        return MediumPunctualLight(l, li, o, d, tEnd, 1.0 / pdf, rng);
    }
    float total = 0.0;
    [loop] for (uint i = 0; i < nl; ++i) {
        PtLight l = gPtLights[i];
        if (l.volumetric <= 0.0) continue;
        total += MediumPickScore(l, o, d, tEnd);
    }
    if (total <= 0.0) return 0;
    const float u = Rand(rng) * total;
    PtLight picked = gPtLights[0];
    uint pickedIndex = 0;
    float w = 0.0;
    float acc = 0.0;
    [loop] for (uint j = 0; j < nl; ++j) {
        PtLight l = gPtLights[j];
        if (l.volumetric <= 0.0) continue;
        w = MediumPickScore(l, o, d, tEnd);
        if (w <= 0.0) continue;
        picked = l;
        pickedIndex = j;
        if (u <= acc + w) break;
        acc += w;
    }
    if (w <= 0.0) return 0;
    return MediumPunctualLight(picked, pickedIndex, o, d, tEnd, total / w, rng);
}

// The denoiser's albedo guide of a stage screen seen along [0, t]. A screen has no albedo: with 0 the denoiser compared
// radiance / 0.03 and wiped the picture out, and the few samples the haze scattered (guide ~1) left bright single pixels.
// The guide is the picture itself, mixed with the haze's albedo by the transmittance: a fixed quadrature without random
// numbers, the same for every sample of the pixel whether or not it scattered.
float3 ScreenGuide(float3 texRgb, float3 o, float3 d, float t) {
    const float3 picture = SrgbToLinear(saturate(texRgb));
    if (!MediumOn()) return picture;
    const float2 seg = MediumRange(o, d, t);
    if (seg.x >= seg.y) return picture;
    static const uint kSteps = 8u;
    const float dt = (seg.y - seg.x) / float(kSteps);
    float depth = 0.0;
    [loop] for (uint i = 0u; i < kSteps; ++i) depth += MediumSigma(o + d * (seg.x + (float(i) + 0.5) * dt)) * dt;
    return lerp(MediumAlbedo(o + d * (0.5 * (seg.x + seg.y))), picture, exp(-depth));
}

// One step through the medium along [0, tEnd] from o: a real collision consumes one event and reports the event point
// (the returned distance) and the path's new direction (HG around the current one); the caller then traces the scene
// again from there. When the event budget is spent the segment is handled by transmittance only.
//   0 = the segment is done (no medium change), 1 = the ray bent (trace the scene again), 2 = the path ends here
//   (the albedo roulette killed it, or the S9c validation build after its one event).
int MediumStep(inout float3 o, inout float3 d, float tEnd, inout float3 T, inout float3 radiance, inout uint events,
               inout uint rng, bool primary) {
    if (!MediumOn()) return 0;
    // S9c-2: the punctual / spot lights in the medium are one equiangular sample over the whole segment, taken before the
    // events (they are delta lights: no path can hit them, so this is the whole in-scattering they add here). Outside
    // the event budget: it is not a scattering event, so a spent budget (transmittance only) still keeps it.
    radiance += T * MediumPunctualSegment(o, d, tEnd, rng);
    radiance += T * MediumSunSegment(o, d, tEnd, primary, rng);
#ifdef MMDX_MEDIUM_SINGLE_EVENT
    // Validation build (the S9c correctness check): ONE event per path, sun + punctual NEE only. The event adds its NEE
    // (and the sky's isotropic fill the fast pass adds as ambient * (1 - T), on the camera segment) and the path then
    // continues unchanged, so this estimates exactly the single-scatter integral the fast pass marches -- only the
    // sampling differs. Never set by the app.
    if (events >= 1u) return 0;
    if (primary && !LightOff(kLightOffSky)) {   // debug: the sky's fill is the sky class
        const float3 amb = (gSkyZenith + gSkyHorizon + gGroundColor) * (1.0 / 3.0) * gSunIntensity * 0.25;
        radiance += T * amb * (1.0 - MediumTransmittance(o, d, tEnd, rng));
    }
#endif
    if (events >= MediumMaxEvents()) {
        T *= MediumTransmittance(o, d, tEnd, rng);
        return 0;
    }
    float t;
    float3 albedo;
    if (!MediumSampleDistance(o, d, tEnd, rng, t, albedo)) return 0;
    float3 p = o + d * t;
    radiance += T * MediumNee(p, d, rng);
    // scattering albedo: Russian roulette on its luminance (throughput *= albedo / the survival probability)
    const float q = min(max(albedo.r, max(albedo.g, albedo.b)), 0.95);
    if (q <= 0.0 || Rand(rng) > q) return 2;
    T *= albedo / q;
    ++events;
#ifdef MMDX_MEDIUM_SINGLE_EVENT
    return 0;   // validation: the event's NEE is the whole medium contribution; the ray continues unchanged
#endif
    d = HgSample(d, gMedium[0].g, float2(Rand(rng), Rand(rng)));
    o = p;
    return 1;
}

// Unshadowed irradiance from punctual light `li` (pi * colour * attenuation * N.L, so that Lambert
// albedo / pi * E matches the raster albedo * colour * attenuation * N.L). Characters use the raster
// soft toon terminator (faces: almost no N.L).
float3 PunctualUnshadowed(Surf s, uint li, bool toon, out float3 ld, out float dist) {
    PtLight l = gPtLights[li];
    float3 d = l.pos - s.pos;
    dist = length(d);
    ld = d / max(dist, 1e-4);
    float atten = PunctualFalloff(dist, l.invRange, (int)l.falloff);
    if (l.cosOuter > -1.0) atten *= smoothstep(l.cosOuter, l.cosInner, dot(-ld, l.dir));
    else if (l.isArea > 0.5) atten *= max(0.0, dot(l.dir, -ld));
    float ndl = dot(s.n, ld);
    float flat = s.flat ? 1.0 : 0.0;
    float diff = toon ? lerp(smoothstep(-0.05, 0.25, ndl), saturate(ndl * 0.3 + 0.7), flat) : ndl;
    if (atten <= 0.0 || diff <= 0.0 || l.affectDiffuse <= 0.5) return 0.0;
    // S7b: the spot's gobo scales the light's colour (this function only feeds the pick weights)
    const float3 lc = (l.cosOuter > -1.0) ? l.color * GoboSample(GoboOf(li), s.pos, l.pos, l.dir, l.cosOuter, 0.0)
                                          : l.color;
    return PI * lc * atten * diff;
}

// S7a: how the punctual lights are sampled at one shading point. Up to kGiAllLights lights take the scored estimator
// (every light's unshadowed contribution at the point is evaluated, the diffuse NEE goes to one light drawn in
// proportion, the specular lobe of every light is added); with more lights K = kGiCdfSamples samples come from the
// frame's power CDF (value / pdf), which is O(log lights) per sample instead of two passes over all of them.
// The CDF is blind to where the point is: on a rig of ~50 narrow spots most of its picks miss the point, a pixel is
// lit by rare, huge samples and the adaptive stop then freezes the pixels that saw none (measured on arena_round:
// 2048 samples did not converge the characters). So the scored estimator covers every rig up to 64 lights (it was 4).
static const uint kGiAllLights = 64u;
static const uint kGiCdfSamples = 4u;

// The diffuse albedo a light sample multiplies. A plain surface splits its light between the lobes ((1 - pSpec) here,
// pSpec in the specular one); a PBR record's lobes carry their own energy (pSpec only picks the continuation, which
// divides by it): the full diffuse x AO, as in EmissiveLighting / SkyLighting and the path tracer.
float3 DirectDiffuse(Surf s, float pSpec) { return s.pbr ? s.pb.diffuse * s.pb.ao : (1.0 - pSpec) * s.albedo; }

// One punctual light's direct contribution at s: its unshadowed irradiance (PI * colour * atten * diff) and its
// specular NEE radiance, both through the light's shadow ray (and the medium between). None of the picking weights:
// the caller applies them.
void PunctualOne(Surf s, PtLight l, uint lightIndex, float3 V, bool toon, float pSpec, float3 R, float cosHalfAngle,
                 float omega, bool wantDiff, inout uint rng, out float3 diffIrradiance, out float3 specRadiance) {
    diffIrradiance = 0;
    specRadiance = 0;
    int shadowType = (int)l.shadowType;
    float3 ld;
    float dist;
    float atten;
    float diff;
    if (l.isArea > 0.5) {
        float3 norm = l.dir;
        float3 c = cross(float3(0, 1, 0), norm);
        float cLen = length(c);
        float3 right = (cLen > 1e-4) ? (c / cLen) : float3(1, 0, 0);
        float3 up = cross(norm, right);
        float uA = (Rand(rng) - 0.5) * l.areaWidth;
        float vA = (Rand(rng) - 0.5) * l.areaHeight;
        float3 samplePos = l.pos + right * uA + up * vA;
        float3 d = samplePos - s.pos;
        dist = length(d);
        ld = d / max(dist, 1e-4);
        atten = PunctualFalloff(dist, l.invRange, (int)l.falloff) * max(0.0, dot(norm, -ld));
    } else {
        float3 d = l.pos - s.pos;
        dist = length(d);
        ld = d / max(dist, 1e-4);
        atten = PunctualFalloff(dist, l.invRange, (int)l.falloff);
        if (l.cosOuter > -1.0) atten *= smoothstep(l.cosOuter, l.cosInner, dot(-ld, l.dir));
    }
    float ndl = dot(s.n, ld);
    float flat = s.flat ? 1.0 : 0.0;
    diff = toon ? lerp(smoothstep(-0.05, 0.25, ndl), saturate(ndl * 0.3 + 0.7), flat) : ndl;

    bool evalDiff = wantDiff && (atten > 0.0) && (diff > 0.0) && (l.affectDiffuse > 0.5);
    bool evalSpec = (pSpec > 0.0) && (l.affectSpecular > 0.5) && (atten > 0.0) &&
                    ((s.pbr ? dot(s.pb.N, ld) > 0.0 : dot(R, ld) >= cosHalfAngle)) && (dot(s.faceN, ld) > 0.0);
    if (!(evalDiff || evalSpec)) return;

    float3 vis = 1.0;
    if (shadowType != 0) {
        float3 po = OffsetRayOrigin(s.pos, s.faceN);
        float3 dir = ld;
        if (l.isArea <= 0.5 && shadowType == 2 && l.shadowSoftness > 0.0) {
            float cosTheta = PunctualShadowConeCos(1.0, l.shadowSoftness);
            dir = SampleCone(float2(Rand(rng), Rand(rng)), ld, cosTheta);
        }
        float3 meshTrans = TraceShadowRayTinted(po, dir, max(dist - 0.05, 0.0), RT_MASK_CHARACTER);
        float hitVis = Luminance(meshTrans);
        float3 shadowTrans = ShadowTransmissionRgb(meshTrans, l.shadowDensity, l.shadowColor);
        vis = shadowTrans * (hitVis > 0.0 ? GlassShadow(po, dir, max(dist - 0.05, 0.0)) : float3(1, 1, 1));
    }
    // S9c: the medium between the surface and the light dims / tints it as well (mode 0: 1, no random numbers)
    vis *= MediumShadowT(OffsetRayOrigin(s.pos, s.faceN), ld, max(dist - 0.05, 0.0), rng);

    // S7b: a spot's gobo multiplies the light's colour (both lobes)
    const float3 lc = (l.cosOuter > -1.0) ? l.color * GoboSample(GoboOf(lightIndex), s.pos, l.pos, l.dir, l.cosOuter, 0.0)
                                          : l.color;
    if (evalDiff) diffIrradiance = PI * lc * atten * diff * vis;
    if (evalSpec)
        specRadiance = lc * atten * vis *
                       (s.pbr ? PtPbrEvalSpecular(s.pb, V, ld) * saturate(dot(s.pb.N, ld)) : (pSpec / omega).xxx);
}

// S8a: emissive-triangle next-event estimation at a shading point (one sample, IN ADDITION to the sun / punctual NEE):
// the LED screens / AutoLuminous / PBR emitters of the frame light the surface directly. MIS against the BSDF path
// that could have found the same triangle. Returns the radiance the surface would receive along the sampled direction.
// mode 0: the path continues with the full BSDF (diffuse + specular): MIS against PathBsdfPdf.
// mode 1: the vertex reads its diffuse indirect from the irradiance cache, whose gather paths skip the table emitters
//         they hit first: the diffuse lobe has no BSDF side (weight 1), the traced specular lobe MIS against PathSpecPdf.
// mode 2: the path ends here (max depth): no BSDF side at all, weight 1.
float3 EmissiveLighting(Surf s, float3 V, float pSpec, bool toonDiffuse, int mode, inout uint rng) {
    if (!EmissiveOn() || LightOff(kLightOffEmissive)) return 0.0;
    // A face (MAT_FLAT) gathers its fill around the view direction instead of the cosine hemisphere, so in mode 0 the
    // MIS of this vertex has no matching pdf: it keeps the emission it finds by tracing, as before.
    if (mode == 0 && s.character && s.flat) return 0.0;
    EmissiveSample es;
    if (!EmissiveSampleResampled(rng, s.pos, s.n, s.faceN, es)) return 0.0;
    const float3 wi = (es.pos - s.pos) / es.dist;
    const float cosS = dot(s.n, wi);
    if (cosS <= 0.0 || dot(s.faceN, wi) <= 0.0 || dot(es.nLight, -wi) <= 0.0) return 0.0;   // one-sided emitter
    const float3 Le = EmissiveSampleRadiance(es.tri, es.uv, 0.0);
    if (!any(Le > 0.0)) return 0.0;
    // visibility as the path itself would find the emitter (EmissiveVisible), times the medium's transmittance
    const float3 po = OffsetRayOrigin(s.pos, s.faceN);
    const float vis = EmissiveVisible(po, wi, es.dist, max(Rand(rng), 0.004)) *
                      MediumShadowT(po, wi, max(es.dist - 0.05, 0.0), rng);
    // The BSDF the path's own continuation (or the cache read) applies, so both halves of the MIS estimate one integral:
    //   diffuse: cosine-sampled, weight albedo (x AO for a record, x kToonIndirect for a character's first diffuse
    //   bounce); a record's continuation divides by its probability and its cache read is not scaled (the full
    //   lobe), the plain one does not / is ((1 - pSpec)); a flat face's cache fill is the full lobe;
    //   specular: a record's VNDF sample is the full GGX lobe (PbrSpecCosine), the plain cone is pSpec / omega.
    const float3 baseDiffuse = (s.pbr ? s.pb.diffuse * s.pb.ao : s.albedo) * (toonDiffuse ? kToonIndirect : 1.0);
    const bool flatFill = mode == 1 && s.character && s.flat;
    const float diffuseShare = flatFill ? 1.0 : (s.pbr ? 1.0 : 1.0 - pSpec);
    const float3 fd = diffuseShare * baseDiffuse / PI * cosS;
    float3 fs = 0.0;
    if (flatFill) {
        // the face's cache fill ends the path: no specular lobe is traced there
    } else if (s.pbr) {
        if (pSpec > 0.0) fs = PbrSpecCosine(s.pb, V, wi);
    } else if (pSpec > 0.0) {
        const float cosHalfAngle = cos(s.rough * 0.5);
        if (dot(reflect(-V, s.n), wi) >= cosHalfAngle)
            fs = pSpec / max(2.0 * PI * (1.0 - cosHalfAngle), 1e-6);
    }
    float3 f;
    if (mode == 2) f = fd + fs;
    else if (mode == 1) f = fd + MisWeightLight(es.pdf, PathSpecPdf(s.pbr, s.pb, s.rough, pSpec, s.n, V, wi)) * fs;
    else f = MisWeightLight(es.pdf, PathBsdfPdf(s.pbr, s.pb, s.rough, pSpec, s.n, V, wi)) * (fd + fs);
    return f * Le * vis * es.weight;
}

// S9b-2: the Physical Sky as a light at a shading point: a copy of EmissiveLighting with one importance-sampled sky
// direction instead of a point on an emissive triangle (no one-sided emitter test, no distance: the sky is at
// infinity and every direction the surface's normal side reaches is a candidate). Everything else is the same: the
// same modes, the same BSDF the path's own continuation applies, the same MIS formulas.
float3 SkyLighting(Surf s, float3 V, float pSpec, bool toonDiffuse, int mode, inout uint rng) {
    if (!SkyEnvOn() || LightOff(kLightOffSky)) return 0.0;
    if (mode == 0 && s.character && s.flat) return 0.0;
    float3 wi;
    float pdfSky;
    if (!SkyEnvSample(float2(Rand(rng), Rand(rng)), wi, pdfSky)) return 0.0;
    const float cosS = dot(s.n, wi);
    if (cosS <= 0.0 || dot(s.faceN, wi) <= 0.0) return 0.0;
    const float3 Le = Background(wi);
    if (!any(Le > 0.0)) return 0.0;
    const float3 po = OffsetRayOrigin(s.pos, s.faceN);
    const float vis = EmissiveVisible(po, wi, 1e7, max(Rand(rng), 0.004)) * MediumShadowT(po, wi, 1e4, rng);
    const float3 baseDiffuse = (s.pbr ? s.pb.diffuse * s.pb.ao : s.albedo) * (toonDiffuse ? kToonIndirect : 1.0);
    const bool flatFill = mode == 1 && s.character && s.flat;
    const float diffuseShare = flatFill ? 1.0 : (s.pbr ? 1.0 : 1.0 - pSpec);
    const float3 fd = diffuseShare * baseDiffuse / PI * cosS;
    float3 fs = 0.0;
    if (flatFill) {
        // the face's cache fill ends the path: no specular lobe is traced there
    } else if (s.pbr) {
        if (pSpec > 0.0) fs = PbrSpecCosine(s.pb, V, wi);
    } else if (pSpec > 0.0) {
        const float cosHalfAngle = cos(s.rough * 0.5);
        if (dot(reflect(-V, s.n), wi) >= cosHalfAngle)
            fs = pSpec / max(2.0 * PI * (1.0 - cosHalfAngle), 1e-6);
    }
    float3 f;
    if (mode == 2) f = fd + fs;
    else if (mode == 1) f = fd + MisWeightLight(pdfSky, PathSpecPdf(s.pbr, s.pb, s.rough, pSpec, s.n, V, wi)) * fs;
    else f = MisWeightLight(pdfSky, PathBsdfPdf(s.pbr, s.pb, s.rough, pSpec, s.n, V, wi)) * (fd + fs);
    return f * Le * vis / pdfSky;
}

// Punctual light direct lighting: diffuse irradiance plus specular NEE for the specular lobe around
// reflect(-V, s.n) with half-angle rough * 0.5. Shadow rays are shared by both lobes.
// S7a: <= kGiAllLights lights keep the exact estimator; above it kGiCdfSamples CDF picks (weight / pdf).
void PunctualLighting(Surf s, float3 V, bool toon, float pSpec, inout uint rng, out float3 diffE, out float3 specR) {
    diffE = 0;
    specR = 0;
    uint nl = (uint)gNumLights;
    if (nl == 0u || LightOff(kLightOffPunctual)) return;   // debug: punctual class off

    float3 R = reflect(-V, s.n);
    float cosHalfAngle = cos(s.rough * 0.5);
    float omega = max(2.0 * PI * (1.0 - cosHalfAngle), 1e-6);
    bool canSpec = (pSpec > 0.0);

    if (nl <= kGiAllLights) {
        // the exact estimator: one light picked by its unshadowed contribution carries the diffuse NEE (weighted by
        // total / picked), every other light still contributes its specular lobe
        float total = 0.0;
        uint nArea = 0u;
        for (uint i = 0; i < nl; ++i) {
            float3 ld;
            float dist;
            total += Luminance(PunctualUnshadowed(s, i, toon, ld, dist));
            if (gPtLights[i].isArea > 0.5) ++nArea;
        }
        // An area light is scored at its centre, which misses a rectangle only partly above the point's horizon (score
        // 0 while its upper part still lights the point). A share of the picks therefore goes uniformly to the area
        // lights, so every light that can contribute keeps a positive pick probability. No area lights: no share, the
        // pick (and its random number) is the plain scored one.
        const float areaShare = (nArea == 0u) ? 0.0 : ((total > 0.0) ? 0.1 : 1.0);
        int pickedJ = -1;
        if (total > 0.0 || nArea > 0u) {
            float u = Rand(rng);
            int pick = -1;
            if (u < areaShare) {
                uint target = min((uint)(u / areaShare * (float)nArea), nArea - 1u);
                for (uint j = 0; j < nl; ++j) {
                    if (gPtLights[j].isArea <= 0.5) continue;
                    if (target == 0u) { pick = (int)j; break; }
                    --target;
                }
            } else {
                u = (u - areaShare) / (1.0 - areaShare) * total;
                for (uint j = 0; j < nl; ++j) {
                    float3 ld;
                    float dist;
                    float w = Luminance(PunctualUnshadowed(s, j, toon, ld, dist));
                    if (w <= 0.0) continue;
                    u -= w;
                    if (u <= 0.0 || j == nl - 1u) { pick = (int)j; break; }
                }
            }
            if (pick >= 0) {
                const uint j = (uint)pick;
                float3 ld;
                float dist;
                const float w = Luminance(PunctualUnshadowed(s, j, toon, ld, dist));
                float pPick = (total > 0.0) ? (1.0 - areaShare) * (w / total) : 0.0;
                if (gPtLights[j].isArea > 0.5) pPick += areaShare / (float)nArea;
                if (pPick > 0.0) {
                    float3 de, sp;
                    PunctualOne(s, gPtLights[j], j, V, toon, pSpec, R, cosHalfAngle, omega, true, rng, de, sp);
                    diffE = de / pPick;
                    specR += sp;
                    pickedJ = (int)j;
                }
            }
        }
        if (canSpec) {
            for (uint k = 0; k < nl; ++k) {
                if ((int)k == pickedJ) continue;
                float3 de, sp;
                PunctualOne(s, gPtLights[k], k, V, toon, pSpec, R, cosHalfAngle, omega, false, rng, de, sp);
                specR += sp;
            }
        }
        return;
    }

    // S7a: K CDF samples of the frame's light distribution (the sample's weight is 1 / (K * pdf))
    [loop] for (uint k = 0; k < kGiCdfSamples; ++k) {
        float pdf = 0.0;
        uint li = LightCdfPick(Rand(rng), nl, pdf);
        if (pdf <= 0.0) continue;
        float3 de, sp;
        PunctualOne(s, gPtLights[li], li, V, toon, pSpec, R, cosHalfAngle, omega, true, rng, de, sp);
        const float w = 1.0 / (pdf * (float)kGiCdfSamples);
        diffE += de * w;
        specR += sp * w;
    }
}

float3 PunctualIrradiance(Surf s, bool toon, inout uint rng) {
    float3 diffE = 0, specR = 0;
    PunctualLighting(s, float3(0, 1, 0), toon, 0.0, rng, diffE, specR);
    return diffE;
}

// Sun visibility (soft cone sample), tinted by the glass it passes through.
float3 SunVisibility(Surf s, inout uint rng) {
    if (!s.receive) return 1.0;
    if (gSunShadowParams.x < 0.5)   // NoCast: the rays are clear, the medium still dims the sun
        return MediumShadowT(s.pos, -gLightDir, 1e5, rng);
    float cosMax = SunShadowConeCos(GiSunCos());
    float3 sd = SampleCone(float2(Rand(rng), Rand(rng)), -gLightDir, cosMax);
    float3 po = OffsetRayOrigin(s.pos, s.faceN);
    float3 meshTrans = TraceShadowRayTinted(po, sd, 1e5, 0xFFu);
    float v = Luminance(meshTrans);
    float3 trans = ShadowTransmissionRgb(meshTrans, gSunShadowParams.z, gSunShadowColor.rgb);
    // S9c: the medium between the surface and the sun dims / tints the light reaching it
    return trans * (v > 0.0 ? GlassShadow(po, sd, 1e5) : float3(1, 1, 1)) *
           MediumShadowT(po, sd, 1e5, rng);
}

// Lambert irradiance from the sun and the punctual lights (one shadow ray each).
float3 DirectIrradiance(Surf s, inout uint rng) {
    float3 E = 0;
    float3 L = -gLightDir;
    float ndl = dot(s.n, L);
    if (!LightOff(kLightOffSun) && ndl > 0.0 && dot(s.faceN, L) > 0.0) E += SunIrradiance() * ndl * SunVisibility(s, rng);
    if (gNumLights >= 1.0) E += PunctualIrradiance(s, false, rng);
    return E;
}

// ---- skin subsurface scattering -----------------------------------------------------------

// 0..1 skin likelihood of a character texel from its fully lit colour (gamma space): warm
// low-saturation tones with r >= g >= b (peach to pale pink). Eyes, brows, hair and clothes in the
// same texture atlas fall outside the range.
float SkinWeight(Surf s) {
    if (!s.character) return 0.0;
    float3 c = saturate(s.g.ambient + s.g.diffuse.rgb) * s.tex.rgb;
    float mx = max(c.r, max(c.g, c.b)), mn = min(c.r, min(c.g, c.b));
    if (mx < 0.3 || c.r < c.g || c.g < c.b - 0.02) return 0.0;
    float sat = (mx - mn) / mx;
    float hue = 60.0 * (c.g - c.b) / max(mx - mn, 1e-4);   // degrees within the red sector
    float w = smoothstep(0.04, 0.10, sat) * (1.0 - smoothstep(0.45, 0.60, sat));
    w *= smoothstep(-3.0, 5.0, hue) * (1.0 - smoothstep(30.0, 40.0, hue));
    return w * smoothstep(0.30, 0.50, mx);
}

// Sun visibility per colour channel for skin: each channel's shadow ray starts from a point
// jittered on the surface within that channel's scatter radius, so the averaged image shows the
// incident light diffused under the skin (soft, red-fringed shadow edges).
float3 SkinSunVisibility(Surf s, float skin, inout uint rng) {
    if (!s.receive) return 1.0;
    if (gSunShadowParams.x < 0.5)   // NoCast: the rays are clear, the medium still dims the sun
        return MediumShadowT(s.pos, -gLightDir, 1e5, rng).xxx;
    float cosMax = SunShadowConeCos(GiSunCos());
    float3 t, b;
    BuildBasis(s.faceN, t, b);
    float3 vis;
    [unroll] for (int c = 0; c < 3; ++c) {
        float r = kSkinRadius[c] * skin * sqrt(Rand(rng));
        float phi = 6.2831853 * Rand(rng);
        float3 p = s.pos + (t * cos(phi) + b * sin(phi)) * r;
        float3 sd = SampleCone(float2(Rand(rng), Rand(rng)), -gLightDir, cosMax);
        float3 po = OffsetRayOrigin(p, s.faceN);
        float3 meshTrans = TraceShadowRayTinted(po, sd, 1e5, 0xFFu);
        float v = Luminance(meshTrans);
        float3 trans = ShadowTransmissionRgb(meshTrans, gSunShadowParams.z, gSunShadowColor.rgb);
        vis[c] = (v > 0.0 ? trans * GlassShadow(po, sd, 1e5) : trans)[c] *
                 MediumShadowT(po, sd, 1e5, rng);
    }
    return vis;
}

// Closest character surface along a ray from inside the mesh (back faces included): the exit
// distance of light passing through a thin part. Returns -1 when nothing is hit within tMax.
float ExitDistance(float3 origin, float3 dir, float tMax) {
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    RayDesc r;
    r.Origin = origin;
    r.Direction = dir;
    r.TMin = 0.0;
    r.TMax = tMax;
    q.TraceRayInline(gTlas, RAY_FLAG_NONE, RT_MASK_CHARACTER, r);
    while (q.Proceed()) {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE) {
            RtGeometry g = LoadGeometry(q.CandidateInstanceID(), q.CandidateGeometryIndex());
            if (CandidateAlpha(g, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics()) >= 0.5)
                q.CommitNonOpaqueTriangleHit();
        }
    }
    return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? q.CommittedRayT() : -1.0;
}

// Light arriving from `dir` (unit, toward the light) through the skin behind the shaded point:
// per-channel transmittance exp(-thickness / depth) times the light's visibility at the exit point.
float3 SkinTransmittance(Surf s, float3 dir, float lightDist, inout uint rng) {
    float3 inside = s.pos - s.faceN * 0.004;   // just beneath the surface
    float d = ExitDistance(inside, dir, kSkinThicknessMax);
    if (d < 0.0) return 0.0;
    float3 trans = exp(-d / kSkinDepth);
    if (Luminance(trans) < 1e-3) return 0.0;
    float3 exitP = inside + dir * (d + 0.01);
    float3 meshVis = TraceShadowRayTinted(exitP, dir, max(lightDist - d, 0.0), 0xFFu);
    float vis = Luminance(meshVis);
    const float medT = MediumShadowT(exitP, dir, max(lightDist - d, 0.0), rng);
    return vis > 0.0 ? trans * meshVis * GlassShadow(exitP, dir, max(lightDist - d, 0.0)) * medT : 0.0;
}

// Translucency of thin skin (ears, fingers) lit from behind by the sun and one punctual light
// (picked uniformly), as radiance toward the camera.
float3 SkinTranslucency(Surf s, float skin, inout uint rng) {
    float3 c = 0;
    float3 L = -gLightDir;
    if (!LightOff(kLightOffSun) && dot(s.faceN, L) < 0.2) {
        float3 sd = SampleCone(float2(Rand(rng), Rand(rng)), L, GiSunCos());
        c += SunIrradiance() * SkinTransmittance(s, sd, 1e5, rng);
    }
    if (gNumLights >= 1.0 && !LightOff(kLightOffPunctual)) {
        uint nl = (uint)gNumLights;
        // S7a: one light, the frame's CDF when it has one (weight 1 / pdf), else uniform (weight nl)
        float pickPdf = 1.0 / (float)nl;
        uint li = min((uint)(Rand(rng) * (float)nl), nl - 1u);
        if ((int)gLightCdf.x >= 0) {
            float pdf = 0.0;
            uint pick = LightCdfPick(Rand(rng), nl, pdf);
            if (pdf > 0.0) { li = pick; pickPdf = pdf; }
        }
        PtLight l = gPtLights[li];
        float3 d = l.pos - s.pos;
        float dist = length(d);
        float3 ld = d / max(dist, 1e-4);
        float atten = PunctualFalloff(dist, l.invRange, (int)l.falloff);
        if (l.cosOuter > -1.0) atten *= smoothstep(l.cosOuter, l.cosInner, dot(-ld, l.dir));
        else if (l.isArea > 0.5) atten *= max(0.0, dot(l.dir, -ld));
        if (atten > 0.0 && dot(s.faceN, ld) < 0.2 && l.affectDiffuse > 0.5) {
            // S7b: a spot's gobo scales the light's colour
            const float3 lc = (l.cosOuter > -1.0) ? l.color * GoboSample(GoboOf(li), s.pos, l.pos, l.dir, l.cosOuter, 0.0)
                                                  : l.color;
            c += PI * lc * atten * (1.0 / pickPdf) * SkinTransmittance(s, ld, dist, rng);
        }
    }
    return s.albedo / PI * c * kSkinTranslucency * skin;
}

// Character materials keep the raster toon model (mmd.hlsl PSMain) for the sun, with the traced
// soft-shadow visibility `sh`. Same as pathtrace.hlsl ToonSun. Linear output.
float3 ToonSun(Surf s, float3 V, float3 sh, float skin) {
    RtGeometry g = s.g;
    float3 n = s.n;
    float3 L = -gLightDir;
    float3 lit = saturate(g.ambient + g.diffuse.rgb * gLightColor) * s.tex.rgb;
    if (g.flags & (MAT_SPHERE_MUL | MAT_SPHERE_ADD)) {
        float3 nv = normalize(mul(n, (float3x3)gView));
        float2 suv = nv.xy * float2(0.5, -0.5) + 0.5;
        float3 sp = ApplyTexFactor3(gBindlessTex[NonUniformResourceIndex(SafeSrvU(g.sphereSrv))].SampleLevel(gLinear, suv, 0).rgb, g.sphereMul, g.sphereAdd, (g.flags & MAT_SPHERE_MUL) ? 1.0 : 0.0);
        if (g.flags & MAT_SPHERE_MUL) lit *= sp; else lit += sp;
    }
    float ndl = dot(n, L);
    float flat = s.flat ? 1.0 : 0.0;
    float3 c;
    if (g.flags & MAT_TOON_MAP) {
        float3 shadowTex = ApplyTexFactor3(gBindlessTex[NonUniformResourceIndex(SafeSrvU(g.toonSrv))].SampleLevel(gRtWrap, s.uv, 0).rgb, g.toonMul, g.toonAdd, 1.0);
        float3 term = sh * lerp(smoothstep(-0.03, 0.06, ndl), 1.0, flat);
        c = lerp(saturate(g.ambient + g.diffuse.rgb * gLightColor) * shadowTex, lit, term);
    } else if (g.flags & MAT_HAS_TOON) {
        // cast shadows push the lookup to the dark end of the ramp (per channel for skin)
        Texture2D toon = gBindlessTex[NonUniformResourceIndex(SafeSrvU(g.toonSrv))];
        float3 rampLit = ApplyTexFactor3(toon.SampleLevel(gLinear, float2(0.5, saturate(0.5 - 0.5 * ndl)), 0).rgb, g.toonMul, g.toonAdd, 1.0);
        float3 rampShadow = ApplyTexFactor3(toon.SampleLevel(gLinear, float2(0.5, 1.0), 0).rgb, g.toonMul, g.toonAdd, 1.0);
        c = lit * lerp(rampShadow, rampLit, sh);
    } else {
        c = lit;
    }
    if (!(g.flags & MAT_TOON_MAP)) {
        float3 term = lerp(sh * smoothstep(-0.12, 0.22, ndl), lerp(1.0, sh, 0.8), flat);
        // the shaded side of skin stays warm (light scattered through it), other materials cool
        float3 tint = lerp(float3(0.90, 0.90, 0.96), float3(1.0, 0.88, 0.84), skin);
        float3 shade = c * lerp(1.0, saturate(c), 0.55) * tint;
        c = lerp(shade, c, term);
        // light leaking past the terminator into the shadow side
        float band = smoothstep(-0.35, -0.02, ndl) * (1.0 - smoothstep(-0.02, 0.25, ndl)) * (1.0 - flat);
        c += lit * kSkinScatterTint * band * skin * 0.3 * sh;
    }
    if (g.specularPower > 0.0)
        c += pow(saturate(dot(normalize(L + V), n)), g.specularPower) * g.specular * gLightColor * sh;
    float3 color = SrgbToLinear(saturate(c)) * ToonSunLevel(sh, ndl, flat);
    float rim = pow(1.0 - saturate(dot(n, V)), 4.0);
    float side = smoothstep(-0.2, 0.5, ndl + 0.25);
    color += gRimColor * rim * side * sh * gRimStrength * gSunIntensity * (1.0 - 0.6 * flat);
    return color;
}

// PBR sun direct at a camera/mirror hit (mirrors mmd.hlsl MmdShadePbr; linear). CEL/TONEBASED keep the toon
// structure with the PBR mapped normal; the MMD Blinn specular is replaced by GGX. Emissive is added by the caller.
float3 PbrSunDirect(Surf s, float3 V, float3 sh) {
    PtPbrSurface p = s.pb;
    RtGeometry g = s.g;
    float3 L = -gLightDir;
    float3 n = p.N;
    float ndl = dot(n, L);
    float flat = s.flat ? 1.0 : 0.0;
    float3 mddLight = saturate(g.ambient + g.diffuse.rgb * gLightColor);

    if (p.model == 9u) {   // TONEBASED: hardness toon toward the customB shadow colour
        float hard = saturate(p.customA);
        float3 litAmt = saturate(ndl * hard + 1.0 - hard) * sh;   // per channel (coloured glass), as pathtrace.hlsl
        float3 c9 = SrgbToLinear(saturate(mddLight * s.tex.rgb)) * lerp(p.customB, 1.0, litAmt) * ToonSunLevelAt(litAmt);
        float3 rim9 = pow(1.0 - saturate(dot(n, V)), 4.0) * smoothstep(-0.2, 0.5, dot(n, L) + 0.25);
        c9 += gRimColor * rim9 * sh * gRimStrength * gSunIntensity * (1.0 - 0.6 * flat);
        return c9;
    }

    float3 cAlbedo = LinearToSrgb(saturate(p.diffuse));
    float3 c = mddLight * cAlbedo;
    if (p.model == 8u) {   // CEL: toon ramp replaces the PBR diffuse colour
        float v = lerp(1.0, saturate(0.5 - 0.5 * ndl), max(sh.r, max(sh.g, sh.b)));
        c = mddLight * s.tex.rgb * ApplyTexFactor3(gBindlessTex[NonUniformResourceIndex(SafeSrvU(g.toonSrv))].SampleLevel(gLinear, float2(0.5, v), 0).rgb, g.toonMul, g.toonAdd, 1.0);
    } else {
        float3 term = sh * lerp(smoothstep(-0.12, 0.22, ndl), 1.0, flat);
        float3 shade = c * lerp(1.0, saturate(c), 0.55) * float3(0.90, 0.90, 0.96);
        c = lerp(shade, c, term);
    }
    float3 color = SrgbToLinear(saturate(c)) * ToonSunLevel(sh, ndl, flat);

    if (p.model == 1u) {   // SKIN: soft SSS tint, the raster / PT term (customA curvature, customB transmittance)
        float ss = pow(1.0 - saturate(ndl), 2.0) * pow(1.0 - saturate(-ndl), 3.0 / (p.customA + 0.001)) *
                   saturate(p.customA - 0.04);
        color += p.customB * (ss * 0.7) * SrgbToLinear(saturate(gLightColor)) * gSunIntensity * sh;
    }
    if (p.specOn)   // MMD Blinn replaced by GGX (per-model lobe), scaled by the sun visibility
        color += PtPbrEvalSpecular(p, V, L) * sh * SrgbToLinear(saturate(gLightColor)) * gSunIntensity * saturate(ndl) * p.specScale;
    float rim = pow(1.0 - saturate(dot(n, V)), 4.0);
    float side = smoothstep(-0.2, 0.5, dot(n, L) + 0.25);
    float3 rimTint = lerp(float3(1, 1, 1), dot(p.f0, float3(1.0 / 3.0, 1.0 / 3.0, 1.0 / 3.0)).xxx, p.metal);
    return color + gRimColor * rimTint * rim * side * sh * gRimStrength * gSunIntensity * (1.0 - 0.6 * flat);
}

// Glass crossing seen by the camera (or a mirror): delta lights have no mirror image in a smooth
// dielectric, so the sun and the spots add a tight normalized Blinn-Phong glint weighted by Fresnel.
float3 GlassGlint(Surf s, float3 V, inout uint rng) {
    const float e = 1200.0, norm = (e + 8.0) / (8.0 * PI);
    float3 c = 0;
    float3 L = -gLightDir;
    float3 h = normalize(L + V);
    float ndl = dot(s.n, L);
    if (ndl > 0.0 && !LightOff(kLightOffSun)) {
        float spec = norm * pow(saturate(dot(s.n, h)), e) * FresnelDielectric(saturate(dot(h, V)), gGlassParams.z);
        if (spec > 1e-3) {
            float3 po = OffsetRayOrigin(s.pos, s.faceN);
            float vis = 1.0;
            if (gSunShadowParams.x > 0.5)
                vis = Luminance(saturate(TraceShadowRayTinted(po, L, 1e5, 0xFFu)));
            vis *= MediumShadowT(po, L, 1e5, rng);   // S9c: the medium dims the glint too
            c += spec * SunIrradiance() * ndl * vis;
        }
    }
    if (LightOff(kLightOffPunctual)) return c;   // debug: punctual class off
    uint nl = (uint)gNumLights;
    // S7a: above kGiAllLights lights, kGiCdfSamples CDF picks instead of every light (weight 1 / (K * pdf))
    const uint glintSamples = nl > kGiAllLights ? kGiCdfSamples : nl;
    [loop] for (uint si = 0; si < glintSamples; ++si) {
        float glintW = 1.0;
        uint i = si;
        if (nl > kGiAllLights) {
            float pdf = 0.0;
            i = LightCdfPick(Rand(rng), nl, pdf);
            if (pdf <= 0.0) continue;
            glintW = 1.0 / (pdf * (float)kGiCdfSamples);
        }
        PtLight l = gPtLights[i];
        if (l.affectSpecular <= 0.5) continue;
        float3 dl = l.pos - s.pos;
        float dist = length(dl);
        float3 ld = dl / max(dist, 1e-4);
        float atten = PunctualFalloff(dist, l.invRange, (int)l.falloff);
        if (l.cosOuter > -1.0) atten *= smoothstep(l.cosOuter, l.cosInner, dot(-ld, l.dir));
        else if (l.isArea > 0.5) atten *= max(0.0, dot(l.dir, -ld));
        float nl2 = dot(s.n, ld);
        if (atten <= 0.0 || nl2 <= 0.0) continue;
        float3 hh = normalize(ld + V);
        c += glintW * norm * pow(saturate(dot(s.n, hh)), e) * FresnelDielectric(saturate(dot(hh, V)), gGlassParams.z) *
             PI * l.color * atten * nl2 * MediumShadowT(s.pos, ld, max(dist - 0.05, 0.0), rng);
    }
    return c;
}

// S2b: the same tight glint for a transmissive MESH surface (a smooth dielectric reflects the delta lights, which a
// sampled reflection direction would almost never find). Weighted by Fresnel at the material's ior.
float3 FresnelGlint(Surf s, float3 V, inout uint rng) {
    const float e = 1200.0, norm = (e + 8.0) / (8.0 * PI);
    const float ior = max(s.pb.ior, 1.0);
    float3 c = 0;
    float3 L = -gLightDir;
    float3 h = normalize(L + V);
    float ndl = dot(s.n, L);
    if (ndl > 0.0 && !LightOff(kLightOffSun)) {
        float spec = norm * pow(saturate(dot(s.n, h)), e) * FresnelDielectric(saturate(dot(h, V)), ior);
        if (spec > 1e-3) {
            float3 po = OffsetRayOrigin(s.pos, s.faceN);
            float3 vis = gSunShadowParams.x > 0.5 ? TraceShadowRayTinted(po, L, 1e5, 0xFFu) : float3(1, 1, 1);
            vis *= MediumShadowT(po, L, 1e5, rng);   // S9c: the medium dims the glint too
            c += spec * SunIrradiance() * ndl * vis;
        }
    }
    if (LightOff(kLightOffPunctual)) return c;   // debug: punctual class off
    uint nl = (uint)gNumLights;
    // S7a: above kGiAllLights lights, kGiCdfSamples CDF picks instead of every light (weight 1 / (K * pdf))
    const uint glintSamples = nl > kGiAllLights ? kGiCdfSamples : nl;
    [loop] for (uint si = 0; si < glintSamples; ++si) {
        float glintW = 1.0;
        uint i = si;
        if (nl > kGiAllLights) {
            float pdf = 0.0;
            i = LightCdfPick(Rand(rng), nl, pdf);
            if (pdf <= 0.0) continue;
            glintW = 1.0 / (pdf * (float)kGiCdfSamples);
        }
        PtLight l = gPtLights[i];
        if (l.affectSpecular <= 0.5) continue;
        float3 dl = l.pos - s.pos;
        float dist = length(dl);
        float3 ld = dl / max(dist, 1e-4);
        float atten = PunctualFalloff(dist, l.invRange, (int)l.falloff);
        if (l.cosOuter > -1.0) atten *= smoothstep(l.cosOuter, l.cosInner, dot(-ld, l.dir));
        else if (l.isArea > 0.5) atten *= max(0.0, dot(l.dir, -ld));
        float nl2 = dot(s.n, ld);
        if (atten <= 0.0 || nl2 <= 0.0) continue;
        float3 hh = normalize(ld + V);
        c += glintW * norm * pow(saturate(dot(s.n, hh)), e) * FresnelDielectric(saturate(dot(hh, V)), ior) * PI * l.color *
             atten * nl2 * MediumShadowT(s.pos, ld, max(dist - 0.05, 0.0), rng);
    }
    return c;
}

// Direct light toward the camera (or a mirror): toon key for characters, Lambert sun for the
// stage, the punctual lights. `pSpec` is the probability of the specular continuation.
float3 CameraDirect(Surf s, float3 V, float pSpec, inout uint rng) {
    float3 c = s.emission;
    if (s.pbr && s.character) {
        // PBR record: MMD sun structure with GGX, like the raster / PT. No texture-hue skin heuristic here
        // (SkinWeight thresholds the mip-filtered base texture: blocky translucency patches on mapped skin); the
        // record's SKIN model carries its own SSS term.
        if (!LightOff(kLightOffSun))
            c += PbrSunDirect(s, V, SunVisibility(s, rng));   // (the record's emissive is in s.emission)
    } else if (s.character) {
        float skin = SkinWeight(s);
        if (skin > 0.01) {
            if (!LightOff(kLightOffSun)) c += ToonSun(s, V, SkinSunVisibility(s, skin, rng), skin);
            c += SkinTranslucency(s, skin, rng);   // (gates its sun / punctual parts itself)
        } else if (!LightOff(kLightOffSun)) {
            c += ToonSun(s, V, SunVisibility(s, rng), 0.0);
        }
    } else {
        float3 L = -gLightDir;
        float ndl = dot(s.n, L);
        if (!LightOff(kLightOffSun) && ndl > 0.0 && dot(s.faceN, L) > 0.0)
        {
            const float3 vis = SunVisibility(s, rng);
            c += DirectDiffuse(s, pSpec) / PI * SunIrradiance() * ndl * vis;
            if (s.pbr && pSpec > 0.0)   // a stage record's sun highlight, at the raster path's strength
                c += PtPbrEvalSpecular(s.pb, V, L) * SrgbToLinear(gLightColor) * (gSunIntensity * ndl) * vis;
        }
    }
    if (gNumLights >= 1.0) {
        float3 diffE = 0, specR = 0;
        PunctualLighting(s, V, s.character, pSpec, rng, diffE, specR);
        c += DirectDiffuse(s, pSpec) / PI * diffE + specR;
    }
    return c;
}

// Faces (MAT_FLAT): even environment fill gathered around the view direction, ignoring nearby
// geometry (nose, fringe), like the raster flat fill but lit by the scene.

// ---- irradiance cache (Cinema 4D-style IC prepass, used by the render) --------------------------
// Six passes place irradiance samples on screen grids from coarse to fine (stride halves per pass).
// A point at a finer level gets its own sample only where the geometry changes (normal / depth
// against the parent level) or the parent irradiance varies; elsewhere it inherits the parent's
// interpolated value. Every sample is the INDIRECT irradiance of its surface point, gathered with
// multi-bounce diffuse paths (faces: the even fill around the view direction). An edge-aware smoothing
// of the finest level gives the cache CSRender reads: indirect diffuse at camera hits comes from it
// (looked up by projecting the hit into the frame's camera, so it serves the lens / shutter samples
// too); direct light, reflections, depth of field and motion blur stay per-pixel ray traced, and hits
// the cache does not cover fall back to brute-force paths.
//   CSPrepassLevel   gP0 = (seed, studioFloor, level, stride), gP1 = (w, h, parent stride, rays)
//                    t0..t5 level indirect irradiance (a = 1 where sampled), t6 parent level geometry
//                    u6 this level's irradiance, u7 this level's geometry (oct view normal, view z, hit)
//   CSPrepassDisplay gP0 = (seed, studioFloor, level, stride), gP1 = (w, h, 0, 0), gP3.x = dot radius
//                    t0..t5 level irradiance, t6 this level's geometry; writes u0 (accum, 1 sample):
//                    the scene lit by direct light + the cache, sample points as white dots
//   CSPrepassSmooth  t5 finest level irradiance, t6 its geometry; u6 = the final cache
//   CSRender         t6 finest level geometry, t7 final cache, gP2.w = 1 when the cache is valid,
//                    gP3.x = max path depth (0: kMaxDepth), gP3.y = finest level stride
Texture2D<float4> gLevelE[6] : register(t0);
Texture2D<float4> gLevelG : register(t6);
Texture2D<float4> gIcFinal : register(t7);
RWTexture2D<float4> gPreE : register(u6);
RWTexture2D<float4> gPreG : register(u7);

static const uint kGatherDepth = 4u;   // diffuse bounces of a cache sample's gather paths

// Radiance arriving along a ray from diffusely lit surroundings: a brute-force diffuse path with
// next-event estimation at every vertex (Russian roulette from the second bounce).
float3 GatherPath(float3 o, float3 d, float tMin, inout uint rng) {
    float3 L = 0, T = 1;
    int ch = -1;
    uint glassEvents = 0u;
    uint medEvents = 0;   // S9c: medium events of the whole gather path (MediumMaxEvents, then transmittance)
    // S8a: emissive MIS. The first segment leaves the cache sample along the cosine lobe; the camera vertex that reads
    // the cache light-samples the table emitters itself (EmissiveLighting mode 1), so a table emitter hit first here is
    // left out. Later hits take the BSDF weight against the NEE of the previous gather vertex.
    bool firstSeg = true;
    bool prevValid = false;
    float prevPdf = 0.0;
    float3 prevPos = 0;
    [loop] for (uint depth = 0; depth < kGatherDepth; ++depth) {
        Surf y;
        float t;
        bool hit = TraceScene(o, d, depth == 0u ? tMin : 0.0, rng, 1.0, y, t);
        // S9c: the gather paths run the same medium (the cache then holds fogged irradiance): a scattering event adds its
        // NEE and bends the ray, so the segment is traced again from the event point.
        bool ended = false;
        if (MediumOn()) {
            [loop] for (uint guard = 0; guard <= kMediumMaxEvents; ++guard) {
                const int step = MediumStep(o, d, hit ? t : 1e30, T, L, medEvents, rng, false);
                if (step == 0) break;
                if (step == 2) {
                    ended = true;
                    break;
                }
                firstSeg = false;   // S8a: a bent ray: its emitter hits keep weight 1
                prevValid = false;
                hit = TraceScene(o, d, 0.0, rng, 1.0, y, t);
            }
        }
        if (ended) break;
        if (!hit) {
            // S9b-2: the sky also light-samples the gather vertices (and the camera vertex that reads this cache), so
            // an escaped gather ray is weighted exactly as a table emitter hit below: left out on the first segment (the
            // camera vertex light-samples the sky itself, diffuse weight 1) and BSDF-weighted afterwards. Without a sky
            // environment the line is the original one.
            // (debug: with the sky class off a gather ray, never a camera ray, finds nothing)
            if (LightOff(kLightOffSky)) {
            } else if (SkyEnvOn())
                L += T * (firstSeg ? 0.0 : (prevValid ? Background(d) * MisWeightBsdf(prevPdf, SkyEnvPdf(d))
                                                      : Background(d)));
            else
                L += T * Background(d);
            break;
        }
        if (y.emitter) {
            L += T * y.emission;
            break;
        }
        if (y.glass) {   // crossings do not count as diffuse bounces (at most 8 per path)
            if (y.inside) T *= exp(-gGlassAbsorb.xyz * t);
            bool refr;
            d = GlassScatter(d, y.n, y.inside, ch, T, rng, refr);
            o = OffsetRayOrigin(y.pos, refr ? -y.faceN : y.faceN);
            if (++glassEvents < 8u) --depth;
            firstSeg = false;
            prevValid = false;
            continue;
        }
        float3 yEmission = y.emission;
        if (EmissiveOn() && (firstSeg || prevValid) && !y.backFace && any(y.tableEmission > 0.0) &&
            EmissiveBase(y.geomId) != 0xFFFFFFFFu) {
            const float pdfLight = EmissiveHitPdf(y.geomId, y.prim, y.pos, firstSeg ? o : prevPos);
            if (pdfLight > 0.0)
                yEmission -= y.tableEmission * (firstSeg ? 1.0 : 1.0 - MisWeightBsdf(prevPdf, pdfLight));
        }
        if (LightOff(kLightOffEmissive)) yEmission = y.emission - y.tableEmission;   // debug: no gather hit is primary
        firstSeg = false;
        L += T * (yEmission + (y.pbr ? y.pb.diffuse : y.albedo) / PI * DirectIrradiance(y, rng));
        // S8a: the emissive triangles' direct light (screens / AutoLuminous / PBR emitters), cosine BSDF MIS
        if (EmissiveOn() && !LightOff(kLightOffEmissive)) {
            EmissiveSample es;
            if (EmissiveSampleResampled(rng, y.pos, y.n, y.faceN, es)) {
                const float3 wi = (es.pos - y.pos) / es.dist;
                const float cosS = dot(y.n, wi);
                if (cosS > 0.0 && dot(y.faceN, wi) > 0.0 && dot(es.nLight, -wi) > 0.0) {
                    const float3 Le = EmissiveSampleRadiance(es.tri, es.uv, 1.0);
                    if (any(Le > 0.0)) {
                        const float3 po = OffsetRayOrigin(y.pos, y.faceN);
                        const float vis = EmissiveVisible(po, wi, es.dist, max(Rand(rng), 0.004)) *
                                          MediumShadowT(po, wi, max(es.dist - 0.05, 0.0), rng);
                        // the last gather vertex has no continuation: the light sample carries everything
                        const float w = depth + 1u >= kGatherDepth ? 1.0 : MisWeightLight(es.pdf, cosS / PI);
                        L += T * w * (y.pbr ? y.pb.diffuse : y.albedo) / PI * cosS * Le * vis * es.weight;
                    }
                }
            }
        }
        // S9b-2: the sky's direct light at the gather vertex too (the same cosine BSDF MIS; the last vertex has no
        // continuation and keeps weight 1)
        if (SkyEnvOn() && !LightOff(kLightOffSky)) {
            float3 wi;
            float pdfSky;
            if (SkyEnvSample(float2(Rand(rng), Rand(rng)), wi, pdfSky)) {
                const float cosS = dot(y.n, wi);
                if (cosS > 0.0 && dot(y.faceN, wi) > 0.0) {
                    const float3 Le = Background(wi);
                    if (any(Le > 0.0)) {
                        const float3 po = OffsetRayOrigin(y.pos, y.faceN);
                        const float vis = EmissiveVisible(po, wi, 1e7, max(Rand(rng), 0.004)) *
                                          MediumShadowT(po, wi, 1e4, rng);
                        const float w = depth + 1u >= kGatherDepth ? 1.0 : MisWeightLight(pdfSky, cosS / PI);
                        L += T * w * (y.pbr ? y.pb.diffuse : y.albedo) / PI * cosS * Le * vis / pdfSky;
                    }
                }
            }
        }
        float3 nd = CosineSampleHemisphere(float2(Rand(rng), Rand(rng)), y.n);
        if (dot(nd, y.faceN) <= 0.0) break;
        T *= (y.pbr ? y.pb.diffuse : y.albedo);
        prevPdf = saturate(dot(y.n, nd)) / PI;
        prevPos = y.pos;
        prevValid = prevPdf > 0.0;
        o = OffsetRayOrigin(y.pos, y.faceN);
        d = nd;
        if (depth >= 1u) {
            float q = min(max(T.r, max(T.g, T.b)), 0.95);
            if (Rand(rng) > q) break;
            T /= q;
        }
    }
    return L;
}

// Irradiance at `q` (pixel units) interpolated from a grid (stride s) with geometry-aware bilinear
// weights; `cover` = bilinear weight on samples of the same surface (0..1).
float3 InterpolateGrid(Texture2D<float4> etex, float s, float2 q, float3 n, float z, float normalMin,
                       float depthTol, out float cover, out float lmin, out float lmax, out bool discontinuity) {
    uint lw, lh;
    gLevelG.GetDimensions(lw, lh);
    float2 pc = q / s - 0.5;
    int2 p0 = (int2)floor(pc);
    float2 f = pc - (float2)p0;
    float3 E = 0;
    lmin = 1e9;
    lmax = 0;
    discontinuity = false;
    cover = 0;
    [unroll] for (int c = 0; c < 4; ++c) {
        int2 off = int2(c & 1, c >> 1);
        int2 pp = clamp(p0 + off, int2(0, 0), int2(lw - 1, lh - 1));
        float4 g = gLevelG[pp];
        float wb = (off.x ? f.x : 1.0 - f.x) * (off.y ? f.y : 1.0 - f.y) + 1e-4;
        bool same = g.w > 0.5 && dot(OctDecode(g.xy), n) > normalMin && abs(g.z - z) < depthTol * z;
        if (!same) {
            discontinuity = true;
            continue;
        }
        float3 e = etex[pp].rgb;
        float l = Luminance(e);
        lmin = min(lmin, l);
        lmax = max(lmax, l);
        E += e * wb;
        cover += wb;
    }
    return cover > 1e-3 ? E / cover : 0.0;
}

// Indirect irradiance of a camera hit from the final cache (false when not covered). S2b: never across a
// transmissive interface -- the cache holds the irradiance of the opaque surfaces it sampled, so a dielectric vertex
// is always brute force.
bool IcLookup(Surf s, out float3 E) {
    E = 0;
    if (s.pbr && PtPbrIsTransmissive(s.pb)) return false;
    float4 c = mul(float4(s.pos, 1.0), gViewProjNoJitter);
    if (c.w <= 0.0) return false;
    float2 ndc = c.xy / c.w;
    float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    if (any(uv < 0.0) || any(uv > 1.0)) return false;
    float3 vn = normalize(mul(s.n, (float3x3)gView));
    float z = mul(float4(s.pos, 1.0), gView).z;
    float cover, lmin, lmax;
    bool disc;
    E = InterpolateGrid(gIcFinal, gP3.y, uv * gViewportSize, vn, z, 0.85, 0.03, cover, lmin, lmax, disc);
    return cover > 0.5;
}

// One thread group per cache sample: the gather paths are spread over the group's lanes (a thread per sample
// left the GPU idle on the coarse levels, a few hundred samples each running every path serially). All lanes
// trace the same camera ray with the same seed, so they agree on the hit and on `need` (uniform branches).
static const uint kPrepassLanes = 32u;
groupshared float3 gsPrepassInd[kPrepassLanes];

[numthreads(32, 1, 1)]
void CSPrepassLevel(uint3 gid : SV_GroupID, uint lane : SV_GroupIndex) {
    uint W = (uint)gP1.x, H = (uint)gP1.y;
    uint level = (uint)gP0.z;
    float s = gP0.w, ps = gP1.z;
    uint2 dims = (uint2(W, H) + (uint)s - 1u) / (uint)s;
    if (gid.x >= dims.x || gid.y >= dims.y) return;
    float2 q = min((float2)gid.xy * s + s * 0.5, float2(W, H) - 0.5);
    uint rng = RngSeed(gid.xy, (uint)gP0.x, 17u);
    float3 o, d;
    CameraRay(q, float2(0.5, 0.5), o, d);
    Surf sf;
    float t;
    if (!TraceScene(o, d, gNearZ, rng, 0.0, sf, t, true) || sf.emitter) {
        if (lane == 0u) {
            gPreG[gid.xy] = float4(0, 0, 1e6, 0);
            gPreE[gid.xy] = 0;
        }
        return;
    }
    float3 vn = normalize(mul(sf.n, (float3x3)gView));
    float z = mul(float4(sf.pos, 1.0), gView).z;
    if (lane == 0u) gPreG[gid.xy] = float4(OctEncode(vn), z, 1.0);

    bool need = level == 0u;
    float3 Ei = 0;
    if (!need) {
        float cover, lmin, lmax;
        bool disc;
        Ei = InterpolateGrid(gLevelE[level - 1u], ps, q, vn, z, 0.75, 0.06, cover, lmin, lmax, disc);
        if (cover <= 1e-3 || disc || lmax > lmin * 1.8 + 0.05) need = true;
    }
    if (!need) {
        if (lane == 0u) gPreE[gid.xy] = float4(Ei, 0.0);
        return;
    }
    // indirect irradiance: multi-bounce diffuse gather (faces: around the view direction, nearby
    // geometry skipped, like the render's face fill)
    // PT pack surfaces: the pack's flatFace decides at render time (not known here), so gather around the normal
    bool face = sf.character && sf.flat && (sf.g.flags & RTG_PT_PACK) == 0;
    float3 axis = face ? -d : sf.n;
    float tMin = face ? kFlatGatherSkip : 0.0;
    uint rays = max((uint)gP1.w, 1u);
    uint prng = RngSeed(gid.xy, (uint)gP0.x, 29u + lane);
    float3 ind = 0;
    [loop] for (uint i = lane; i < rays; i += kPrepassLanes) {
        float3 dir = CosineSampleHemisphere(float2(Rand(prng), Rand(prng)), axis);
        if (!face && dot(dir, sf.faceN) <= 0.0) continue;
        ind += GatherPath(OffsetRayOrigin(sf.pos, sf.faceN), dir, tMin, prng);
    }
    gsPrepassInd[lane] = ind;
    GroupMemoryBarrierWithGroupSync();
    if (lane == 0u) {
        float3 sum = 0;
        [loop] for (uint k = 0u; k < kPrepassLanes; ++k) sum += gsPrepassInd[k];
        gPreE[gid.xy] = float4(PI * sum / (float)rays, 1.0);
    }
}

[numthreads(8, 8, 1)]
void CSPrepassDisplay(uint3 id : SV_DispatchThreadID) {
    uint W = (uint)gP1.x, H = (uint)gP1.y;
    if (id.x >= W || id.y >= H) return;
    uint level = (uint)gP0.z;
    float s = gP0.w;
    float2 q = (float2)id.xy + 0.5;
    uint rng = RngSeed(id.xy, (uint)gP0.x, 19u);
    float3 o, d;
    CameraRay(q, float2(0.5, 0.5), o, d);
    Surf sf;
    float t;
    float3 color;
    if (!TraceScene(o, d, gNearZ, rng, 0.0, sf, t, true)) {
        color = Background(d);
    } else if (sf.emitter) {
        color = sf.emission;
    } else {
        float3 vn = normalize(mul(sf.n, (float3x3)gView));
        float z = mul(float4(sf.pos, 1.0), gView).z;
        float cover, lmin, lmax;
        bool disc;
        float3 E = InterpolateGrid(gLevelE[level], s, q, vn, z, 0.75, 0.06, cover, lmin, lmax, disc);
        if (cover <= 1e-3) {
            uint lw, lh;
            gLevelG.GetDimensions(lw, lh);
            E = gLevelE[level][min((uint2)(q / s), uint2(lw - 1, lh - 1))].rgb;   // nearest sample
        }
        color = sf.emission + sf.albedo / PI * (DirectIrradiance(sf, rng) + E);
    }
    // sample points of every finished level as white dots
    [loop] for (uint l = 0; l <= level; ++l) {
        float sl = s * (float)(1u << (level - l));
        uint lw, lh;
        gLevelE[l].GetDimensions(lw, lh);
        uint2 cell = min((uint2)(q / sl), uint2(lw - 1, lh - 1));
        float2 c = min((float2)cell * sl + sl * 0.5, float2(W, H) - 0.5);
        float radius = clamp(0.22 * sl, 0.75, gP3.x);   // finer passes leave smaller specks
        if (length(q - c) < radius && gLevelE[l][cell].a > 0.5) color = float3(1.4, 1.4, 1.4);
    }
    gAccum[id.xy] = float4(color, 1.0);
}

// Edge-aware smoothing of the finest level (the cache's interpolation noise), into the final cache.
[numthreads(8, 8, 1)]
void CSPrepassSmooth(uint3 id : SV_DispatchThreadID) {
    uint lw, lh;
    gLevelG.GetDimensions(lw, lh);
    if (id.x >= lw || id.y >= lh) return;
    float4 g0 = gLevelG[id.xy];
    float4 e0 = gLevelE[5][id.xy];
    if (g0.w < 0.5) {
        gPreE[id.xy] = e0;
        return;
    }
    float3 n0 = OctDecode(g0.xy);
    float3 sum = 0;
    float wsum = 0;
    [unroll] for (int dy = -2; dy <= 2; ++dy) {
        [unroll] for (int dx = -2; dx <= 2; ++dx) {
            int2 p = clamp(int2(id.xy) + int2(dx, dy), int2(0, 0), int2(lw - 1, lh - 1));
            float4 g = gLevelG[p];
            if (g.w < 0.5) continue;
            float w = exp(-(float)(dx * dx + dy * dy) / 4.5) * pow(saturate(dot(n0, OctDecode(g.xy))), 8.0) *
                      exp(-abs(g.z - g0.z) / (0.02 * g0.z + 1e-3));
            sum += gLevelE[5][p].rgb * w;
            wsum += w;
        }
    }
    gPreE[id.xy] = float4(sum / max(wsum, 1e-6), e0.a);
}

// ---- kernels ----------------------------------------------------------------------------

[numthreads(8, 8, 1)]
void CSClearImage(uint3 id : SV_DispatchThreadID) {
    if (id.x >= (uint)gP1.x || id.y >= (uint)gP1.y) return;
    gAccum[id.xy] = 0.0;
    gAlbedoAccum[id.xy] = 0.0;
    gMoments[id.xy] = 0.0;
    gGbuffer[id.xy] = float4(0, 0, 0, 1e6);
    gEdgeAccum[id.xy] = 0.0;
}

[numthreads(1, 1, 1)]
void CSClearCounter(uint3 id : SV_DispatchThreadID) {
    gCounter[uint2(0, 0)] = 0u;
}

// ---- sampling tail: active tile compaction --------------------------------------------------------
// Once few pixels still sample, a whole-image dispatch keeps a full wave busy for every scattered active
// pixel. The tile list (R32_UINT, tilesX x (tilesY + 1)) holds the 8x8 tiles with a pixel still sampling
// (x | y << 16); texel (0, tilesY) is their count.
//   CSClearTiles   u7 list: count = 0
//   CSActiveTiles  gP0 = (seed, studioFloor, 0, minSamples), gP1 = (w, h, 0, error threshold); a group per tile
//   CSRender       gP3.z = 1: groups walk the list (t5) instead of the whole image
RWTexture2D<uint> gTileListW : register(u7);
Texture2D<uint> gTileList : register(t5);

// The stop rule. A pixel's own statistics (at least minSamples, standard error of the perceptual luminance under the
// threshold) are not enough on their own: where the light arrives through rare large samples, a pixel that happened
// to draw none of them in its first minSamples has a small sample variance and a mean that is too low, and stopping
// it there leaves a dark speckle next to neighbours that kept sampling. So a pixel whose own statistics pass keeps
// sampling while a pixel within kStopRadius is still short of them: the neighbours' variance is the evidence its own
// samples missed.
static const int kStopRadius = 2;      // <= 4 (CSActiveTiles covers the ring with the tile's border threads)
static const uint kStopProbes = 4u;    // neighbours CSRender looks at per dispatch

bool StatsConverged(float4 acc, float2 mom) {
    if (acc.a < gP0.w) return false;
    float2 m = mom / acc.a;
    return sqrt(max(m.y - m.x * m.x, 0.0) / acc.a) < gP1.w;
}
bool OwnConverged(int2 q) {   // off-image counts as converged
    if (any(q < 0) || q.x >= (int)gP1.x || q.y >= (int)gP1.y) return true;
    return StatsConverged(gAccum[q], gMoments[q]);
}
// CSRender's per-dispatch test: kStopProbes random neighbours of the (2 kStopRadius + 1)^2 window instead of all of
// them, so a pixel inside a noisy patch samples on nearly every dispatch and one at the patch's rim in proportion to
// the share of its window that is still noisy. A read can see a neighbour's state from before or after this
// dispatch's write: either is a valid answer here.
bool NeighbourSampling(uint2 pix) {
    uint rng = RngSeed(pix, (uint)gP0.x, 11u);
    const float span = (float)(2 * kStopRadius + 1);
    for (uint k = 0u; k < kStopProbes; ++k) {
        int2 o = min(int2(float2(Rand(rng), Rand(rng)) * span), 2 * kStopRadius) - kStopRadius;
        if (!OwnConverged(int2(pix) + o)) return true;
    }
    return false;
}

[numthreads(1, 1, 1)]
void CSClearTiles(uint3 id : SV_DispatchThreadID) {
    uint tw, th;
    gTileListW.GetDimensions(tw, th);
    gTileListW[uint2(0, th - 1u)] = 0u;
}

groupshared uint gsTileActive;

[numthreads(8, 8, 1)]
void CSActiveTiles(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID, uint gi : SV_GroupIndex) {
    if (gi == 0u) gsTileActive = 0u;
    GroupMemoryBarrierWithGroupSync();
    // A tile is listed when any pixel in it, or within kStopRadius of it (those keep the tile's own pixels sampling),
    // is short of its own statistics. The border threads take the ring: thread column 0..R-1 also tests the R columns
    // left of the tile, column 8-R..7 the R columns right of it, and the same for rows.
    const int2 base = int2(gid.xy * 8u);
    const int2 g = int2(gtid.xy);
    const int2 ring = int2(g.x < kStopRadius ? g.x - kStopRadius : (g.x >= 8 - kStopRadius ? g.x + kStopRadius : g.x),
                           g.y < kStopRadius ? g.y - kStopRadius : (g.y >= 8 - kStopRadius ? g.y + kStopRadius : g.y));
    bool sampling = !OwnConverged(base + g);
    if (!sampling && ring.x != g.x) sampling = !OwnConverged(base + int2(ring.x, g.y));
    if (!sampling && ring.y != g.y) sampling = !OwnConverged(base + int2(g.x, ring.y));
    if (!sampling && ring.x != g.x && ring.y != g.y) sampling = !OwnConverged(base + ring);
    if (sampling) InterlockedOr(gsTileActive, 1u);
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0u && gsTileActive != 0u) {
        uint tw, th;
        gTileListW.GetDimensions(tw, th);
        uint idx;
        InterlockedAdd(gTileListW[uint2(0, th - 1u)], 1u, idx);
        gTileListW[uint2(idx % tw, idx / tw)] = gid.x | (gid.y << 16);
    }
}

// One camera path per pixel (pixels that already converged return early).
[numthreads(8, 8, 1)]
void CSRender(uint3 id : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
    uint2 pix = id.xy;
    if (gP3.z > 0.5) {   // tile list mode (the sampling tail)
        uint tw, th;
        gTileList.GetDimensions(tw, th);
        uint idx = gid.y * tw + gid.x;
        if (idx >= gTileList[uint2(0, th - 1u)]) return;
        uint tile = gTileList[uint2(idx % tw, idx / tw)];
        pix = uint2(tile & 0xFFFFu, tile >> 16) * 8u + gtid.xy;
    }
    if (pix.x >= (uint)gP1.x || pix.y >= (uint)gP1.y) return;
    uint sampleIndex = (uint)gP0.z;
    float4 acc = gAccum[pix];
    if (sampleIndex > 0u && StatsConverged(acc, gMoments[pix]) && !NeighbourSampling(pix)) return;
    uint active = WaveActiveCountBits(true);
    if (WaveIsFirstLane()) InterlockedAdd(gCounter[uint2(0, 0)], active);

    uint rng = RngSeed(pix, (uint)gP0.x, 3u);
    float2 sub = sampleIndex == 0u ? float2(0.5, 0.5) : float2(Rand(rng), Rand(rng));
    float2 lensU = float2(Rand(rng), Rand(rng));
    float3 o, d;
    CameraRay(pix + sub, lensU, o, d);
    const float3 d0 = d;

    float3 radiance = 0, T = 1;
    bool diffuseChain = false;   // a diffuse bounce happened: plain Lambert NEE from here on
    bool specChain = true;       // only glass crossings so far: the next opaque hit is the "primary" one
    bool cameraChain = true;     // debug (LightOff): no BSDF bounce or medium bend yet, so what the path finds is
                                 // camera-seen (glass, mirrors and mesh transmission keep it, as in pathtrace.hlsl)
    int ch = -1;                 // hero colour channel once the path refracted (dispersion)
    bool viaMesh = false;        // S2b: the path went through a mesh dielectric (sample mips, like PT after bounce 0)
    float tMinNext = 0.0;
    bool primHit = false;
    bool primLocked = false;     // S9c: a medium event already wrote the guides (item 7)
    float3 primAlbedo = 1, primN = 0;
    float primZ = 1e6, primT = 0.0, chainT = 0.0;
    uint primId = 0;
    uint medEvents = 0;          // S9c: medium scattering events this path (MediumMaxEvents, then transmittance)
    // S8a: the BSDF pdf of the direction the previous vertex sampled (0 / invalid at the camera and after a delta
    // event: those emitters keep weight 1) and the position it sampled from.
    float prevPdfBsdf = 0.0;
    float3 prevBsdfPos = 0;
    bool prevBsdfValid = false;
    const uint maxDepth = gP3.x >= 1.0 ? min((uint)gP3.x, kMaxDepth) : kMaxDepth;
    [loop] for (uint depth = 0; depth <= maxDepth; ++depth) {
        Surf s;
        float t;
        bool ended = false;      // S9c: the medium ended the path (albedo roulette / the validation build)
        // mip 0 only for the camera / mirror chain; a mesh dielectric's refracted ray reads mips, so the surface seen
        // through a glass block is filtered (pathtrace.hlsl samples mip 2 after bounce 0 the same way)
        const float lod = viaMesh ? 2.0 : (specChain ? 0.0 : 1.0);
        bool hit = TraceScene(o, d, depth == 0u ? gNearZ : tMinNext, rng, lod, s, t);
        const bool screenPrim = hit && specChain && !primLocked && !s.glass && !s.emitter && (s.g.flags & MAT_SCREEN) != 0u;
        float3 screenGuide = 0;
        if (screenPrim) screenGuide = ScreenGuide(s.tex.rgb, o, d, t);
        // S9c: every path segment travels through the medium: delta tracking up to the hit (or to the haze sphere's exit
        // for a miss); a scattering event adds its NEE and bends the ray, so the scene is traced again from it.
        if (MediumOn()) {
            [loop] for (uint guard = 0; guard <= kMediumMaxEvents; ++guard) {
                const int step = MediumStep(o, d, hit ? t : 1e30, T, radiance, medEvents, rng,
                                            depth == 0u && specChain && !primLocked);
                if (step == 0) break;
                if (step == 2) {
                    ended = true;
                    break;
                }
                prevBsdfValid = false;   // S8a: no emissive NEE at medium events: what the bent ray hits keeps weight 1
                cameraChain = false;     // debug (LightOff): the bent ray lights, it is not the camera's view
                if (specChain && !primLocked) {   // the first interaction of a camera ray is in the medium: the guides
                    primHit = true;
                    primLocked = true;
                    primAlbedo = screenPrim ? screenGuide : MediumAlbedo(o);
                    primN = normalize(-d0);       // the view direction as the normal guide
                    primZ = max(mul(float4(o, 1.0), gView).z, gNearZ);
                    primT = primZ / max(dot(d0, gInvView[2].xyz), 1e-3);   // (depth = distance x the view axis)
                }
                hit = TraceScene(o, d, 0.0, rng, lod, s, t);
            }
        }
        if (ended) break;
        if (!hit) {
            // debug: with the sky class off only the camera (the glass / mirror chain, no medium bend) still sees it
            if (LightOff(kLightOffSky) && !cameraChain) break;
            // transparent export: a primary camera ray (still before its first opaque hit, glass included) that
            // leaves the scene outputs the background override; indirect / bounce misses keep the real sky.
            // S9b-2: the sky is light-sampled at the vertices below, so a sky radiance a BSDF-sampled ray finds takes
            // the BSDF weight, exactly as the emitter hits above do (the primary miss keeps weight 1). The original
            // expression stays verbatim in the else branch, so a frame without a sky environment is byte for byte old.
            const float3 bg = (gBgOverride.w > 0.5 && specChain) ? gBgOverride.xyz : Background(d);
            if (SkyEnvOn() && prevBsdfValid)
                radiance += T * bg * MisWeightBsdf(prevPdfBsdf, SkyEnvPdf(d));
            else
                radiance += T * ((gBgOverride.w > 0.5 && specChain) ? gBgOverride.xyz : Background(d));
            break;
        }
        if (s.emitter) {   // softboxes are seen by rays only (no light sampling), so every hit counts
            radiance += T * s.emission;
            break;
        }
        if (specChain) chainT += t;
        if (s.glass) {
            if (s.inside) T *= exp(-gGlassAbsorb.xyz * t);
            else if (!diffuseChain) radiance += T * GlassGlint(s, -d, rng);
            if (depth == maxDepth) break;
            bool refr;
            d = GlassScatter(d, s.n, s.inside, ch, T, rng, refr);
            o = OffsetRayOrigin(s.pos, refr ? -s.faceN : s.faceN);
            tMinNext = 0.0;
            prevBsdfValid = false;   // S8a: a delta event
            continue;
        }
        const bool viaGlass = specChain && depth > 0u;
        // S6b: the hit is shaded by a live pack record (a character's pack, or a stage part's surface pack). The pack
        // controls the surface like a character's, so the flat-face / toon indirect handling follows it as well.
        bool packShaded = false;
#ifdef MMDX_PT_PACK
        PtPackOut ptPackOut = (PtPackOut)0;
#ifdef PT_PACK_HAS_LIGHTING
        PtPackLighting ptPackLgt;
        ptPackLgt.flatIndirect = 0.0;    // non-pack surfaces: follow s.flat
        ptPackLgt.sunShadow = 1.0;
        ptPackLgt.lit = -1.0;
#endif
        bool isPtPackHit = (s.g.flags & RTG_PT_PACK) != 0 && (s.g.flags & MAT_SCREEN) == 0;   // screens emit their texture
        float ptSunVis = 0.0;
        if (isPtPackHit) {
            RtPtPackRecord rec = LoadPtPackRecord(s.g.packSrv);
            if (rec.materialClass != PACK_CLASS_OFF) {
                PtPackBindRecord(rec);
                PtPackBindGeometry(s.g);
                PtPackIn packIn;
                packIn.pos = s.pos;
                packIn.normal = s.n;
                packIn.V = -d;
                packIn.uv = s.uv;
                packIn.uv1 = s.uv1;
                packIn.uv2 = s.uv2;
                packIn.L = -gLightDir;
                if (!diffuseChain) {
                    float3 sv = SunVisibility(s, rng);
                    ptSunVis = Luminance(sv);
                }
                packIn.sunVis = ptSunVis;
                packIn.baseColor = SrgbToLinear(saturate(s.tex.rgb * s.g.diffuse.rgb));
                packIn.materialClass = rec.materialClass;
                [unroll] for (int p = 0; p < 16; ++p)
                    packIn.params[p] = rec.params[p >> 2][p & 3];
                packIn.headRight = rec.headRight.xyz;
                packIn.headPos = rec.headPos.xyz;
                packIn.headScale = rec.headPos.w;
                packIn.headUp = rec.headUp.xyz;
                packIn.headForward = rec.headForward.xyz;
                packIn.headValid = (rec.headValid != 0);

                ptPackOut = PackEvaluate(packIn);
                s.albedo = ptPackOut.albedo;
                s.flat = ptPackOut.flatFace;   // the pack decides, not MAT_FLAT (as in pathtrace.hlsl)
#if defined(PACK_CAP_SURFACE_OUTPUT) && PACK_CAP_SURFACE_OUTPUT
                s.n = normalize(ptPackOut.normal);
                s.emission += ptPackOut.emission;
#endif
#ifdef PT_PACK_HAS_LIGHTING
                ptPackLgt = PackEvaluateLighting(packIn, ptPackOut);
#endif
            } else {
                isPtPackHit = false;
            }
        }
#endif
        // PBR record is used unless a PT pack class wins the hit (raster rule).
        bool isPbrHit = s.pbr;
#ifdef MMDX_PT_PACK
        packShaded = isPtPackHit;
        if (isPtPackHit) { isPbrHit = false; s.pbr = false; }
#endif
        const bool toonSurf = s.character || packShaded;   // the surface takes the character / pack indirect handling
        if (specChain) {
            if (!primLocked) {   // S9c: a medium event before the surface kept the guides (item 7)
                primHit = true;
                primAlbedo = screenPrim ? screenGuide : s.albedo;
                primN = s.n;
                // virtual depth along the glass chain (a reflection may hit something behind the camera)
                primZ = max(chainT * dot(d0, gInvView[2].xyz), gNearZ);
                primT = chainT;
                uint modelIdx = (s.g.flags >> 24) & 0xFFu;
                uint isChar = (s.g.flags & RTG_CHARACTER) ? 0x80u : 0u;
                uint packClass = 7u;
                uint tag = 0u;
#ifdef MMDX_PT_PACK
                if (isPtPackHit) {
                    RtPtPackRecord rec = LoadPtPackRecord(s.g.packSrv);
                    packClass = rec.materialClass & 0x7u;
#if defined(PACK_CAP_SURFACE_OUTPUT) && PACK_CAP_SURFACE_OUTPUT
                    tag = ptPackOut.tag & 0xFu;
#endif
                }
#endif
                primId = (tag & 0xFu) | ((packClass & 0x7u) << 4) | isChar | (modelIdx << 8);
            }
            specChain = false;
        }

        // S2b mesh dielectric: a transmissive PBR hit continues with the transmission event (probability = the
        // transmission factor) or the ordinary surface below -- the same policy as pathtrace.hlsl. The transmission
        // event keeps the surface out of the irradiance cache (it is not a diffuse vertex, and the cache must never
        // be read across the interface), so that path is brute force.
        // The roulette value is derived from the current state without advancing the path's stream, so a scene
        // without transmissive materials consumes exactly the random numbers it always did.
        if (isPbrHit && PtPbrIsTransmissive(s.pb) &&
            RandValue(rng) < saturate(s.pb.transmission)) {
            PtPbrTransmission tx = PtPbrTransmit(s.pb, d, s.faceN, s.backFace, t, float2(Rand(rng), Rand(rng)));
            if (!s.backFace || s.pb.thick <= 0.0) radiance += T * FresnelGlint(s, -d, rng);
            T *= tx.refracted ? tx.tint * tx.absorb : tx.absorb;
            viaMesh = true;
            if (depth == maxDepth) break;
            d = tx.dir;
            o = OffsetRayOrigin(s.pos, tx.refracted ? -s.faceN : s.faceN);
            tMinNext = 0.0;
            prevBsdfValid = false;   // S8a: a delta event
            continue;
        }
        // S10 planar mirror: a perfect specular surface, handled as a delta event before the BSDF (the same policy as
        // pathtrace.hlsl). The reflection keeps the full weight, tinted by the mirror's base colour; a roughness > 0
        // turns it into the cone lobe. `prevBsdfValid = false` keeps the S8a MIS of an emitter found through it at
        // weight 1 (a delta event has no BSDF pdf).
        if ((s.g.flags & MAT_MIRROR) != 0) {
            const float3 tint = isPbrHit ? s.pb.baseColor : s.albedo;
            const float mrough = isPbrHit ? s.pb.rough : 0.0;
            if (depth == maxDepth) break;
            T *= tint;
            d = mrough > 0.02 ? SampleCone(float2(Rand(rng), Rand(rng)), reflect(d, s.n), cos(mrough * 0.5))
                              : reflect(d, s.n);
            o = OffsetRayOrigin(s.pos, s.faceN);
            tMinNext = 0.0;
            prevBsdfValid = false;   // S8a: a delta event
            viaMesh = true;
            continue;
        }

        float3 V = -d;
        float cosV = saturate(dot(s.n, V));
        float pSpec = s.refl > 0.001 ? saturate(s.refl + (1.0 - s.refl) * pow(1.0 - cosV, 5.0) * s.refl) : 0.0;
        if (isPbrHit) pSpec = PtPbrSpecProb(s.pb, V);
        // S8a: MIS over the hit's own emission. The emissive pick table also samples this surface (around the sun / the
        // punctual lights), so the radiance arriving through a BSDF-sampled direction takes the BSDF weight; camera hits
        // (depth 0) and delta events (the transmissive branch above) keep weight 1.
        float3 tableEmission = s.tableEmission;
        // A back-face hit keeps weight 1 (the NEE samples front faces only).
        if (EmissiveOn() && prevBsdfValid && !s.backFace && any(tableEmission > 0.0) &&
            EmissiveBase(s.geomId) != 0xFFFFFFFFu) {
            const float pdfLight = EmissiveHitPdf(s.geomId, s.prim, s.pos, prevBsdfPos);
            if (pdfLight > 0.0) tableEmission *= MisWeightBsdf(prevPdfBsdf, pdfLight);
        }
        if (LightOff(kLightOffEmissive) && !cameraChain) tableEmission = 0.0;   // debug: emissive class off
        s.emission = s.emission - s.tableEmission + tableEmission;
        const float3 hitEmission = s.emission;
        // S8a: the irradiance cache decides how this vertex's emissive NEE is weighted (EmissiveLighting modes)
        float3 Eic = 0;
        const bool icHit = depth != maxDepth && (depth == 0u || viaGlass) && gP2.w > 0.5 && IcLookup(s, Eic);
        const int emisMode = depth == maxDepth ? 2 : (icHit ? 1 : 0);
        if (!diffuseChain) {
#ifdef MMDX_PT_PACK
            if (isPtPackHit) {
                float3 sunDirect = 0.0;
                if (!LightOff(kLightOffSun)) {   // debug: sun class off (the pack still got its sun visibility)
#ifdef PT_PACK_HAS_LIGHTING
                    sunDirect = PtPackComposeSunDirect(ptPackOut, ptPackLgt, s.n, ptSunVis, s.flat);
#else
                    sunDirect = PtPackComposeSunDirect(ptPackOut, s.n, ptSunVis, s.flat);
#endif
                }
                if (gNumLights >= 1.0)
                    sunDirect += (1.0 - pSpec) * s.albedo / PI * PunctualIrradiance(s, toonSurf, rng);
                radiance += T * (hitEmission + sunDirect);
                if (EmissiveOn()) radiance += T * EmissiveLighting(s, V, pSpec, toonSurf, emisMode, rng);
                if (SkyEnvOn()) radiance += T * SkyLighting(s, V, pSpec, toonSurf, emisMode, rng);
            } else
#endif
            {
                radiance += T * CameraDirect(s, V, pSpec, rng);
                // S8a: the emissive triangles' direct light (screens / AutoLuminous / PBR emitters), one sample
                if (EmissiveOn()) radiance += T * EmissiveLighting(s, V, pSpec, s.character, emisMode, rng);
                // S9b-2: the sky's direct light, one sample (the same modes / MIS as the emissive one)
                if (SkyEnvOn()) radiance += T * SkyLighting(s, V, pSpec, s.character, emisMode, rng);
            }
        } else {
            float3 sunE = 0;
            float3 L = -gLightDir;
            float ndl = dot(s.n, L);
            if (!LightOff(kLightOffSun) && ndl > 0.0 && dot(s.faceN, L) > 0.0)
                sunE = SunIrradiance() * ndl * SunVisibility(s, rng);
            float3 diffE = 0, specR = 0;
            if (gNumLights >= 1.0)
                PunctualLighting(s, V, false, pSpec, rng, diffE, specR);
            radiance += T * (hitEmission + DirectDiffuse(s, pSpec) / PI * (sunE + diffE) + specR);
            // S8a: the emissive triangles' direct light at the bounce vertex too (the same additive scheme as PT)
            if (EmissiveOn()) radiance += T * EmissiveLighting(s, V, pSpec, false, emisMode, rng);
            if (SkyEnvOn()) radiance += T * SkyLighting(s, V, pSpec, false, emisMode, rng);
        }
        if (depth == maxDepth) break;

        // indirect diffuse from the irradiance cache (the prepass); specular lobe still traced
        if (icHit) {
            {
                float flatIndirect = s.flat;
#ifdef PT_PACK_HAS_LIGHTING
                if (isPtPackHit) flatIndirect = ptPackLgt.flatIndirect;
#endif
                if (toonSurf && flatIndirect) {
                    radiance += T * s.albedo * kToonIndirect * Eic / PI;
                    break;
                }
                float3 indAlbedo = isPbrHit ? s.pb.diffuse : s.albedo;
                float indScale = (isPbrHit ? s.pb.ao : 1.0) * (toonSurf ? kToonIndirect : 1.0);
                radiance += T * (isPbrHit ? 1.0 : 1.0 - pSpec) * indAlbedo * indScale * Eic / PI;
                if (Rand(rng) >= pSpec) break;
                float3 sd;
                if (isPbrHit) {
                    float3 w;
                    PtPbrSampleSpecular(s.pb, V, float2(Rand(rng), Rand(rng)), sd, w);
                    T *= w / pSpec;
                } else {
                    sd = SampleCone(float2(Rand(rng), Rand(rng)), reflect(d, s.n), cos(s.rough * 0.5));
                }
                if (dot(sd, s.faceN) <= 0.0) break;
                // S8a: the pdf of this continuation (the specular lobe only: the diffuse one came from the cache)
                prevPdfBsdf = PathSpecPdf(isPbrHit, s.pb, s.rough, pSpec, s.n, V, sd);
                prevBsdfPos = s.pos;
                prevBsdfValid = prevPdfBsdf > 0.0;
                cameraChain = false;   // debug (LightOff): a BSDF bounce
                o = OffsetRayOrigin(s.pos, s.faceN);
                d = sd;
                tMinNext = 0.0;
                continue;
            }
        }

        float3 nd;
        tMinNext = 0.0;
        float flatIndirect = s.flat;
#ifdef PT_PACK_HAS_LIGHTING
        if (isPtPackHit) flatIndirect = ptPackLgt.flatIndirect;
#endif
        if (toonSurf && flatIndirect && !diffuseChain) {
            // faces: even fill around the view direction, skipping nearby geometry (nose, fringe)
            nd = CosineSampleHemisphere(float2(Rand(rng), Rand(rng)), V);
            T *= s.albedo * kToonIndirect;
            diffuseChain = true;
            tMinNext = kFlatGatherSkip;
        } else {
            if (isPbrHit) {
                // PBR continuation: VNDF specular vs cosine diffuse (same pSpec).
                if (Rand(rng) < pSpec) {
                    float3 w;
                    PtPbrSampleSpecular(s.pb, V, float2(Rand(rng), Rand(rng)), nd, w);
                    T *= w / pSpec;
                } else {
                    nd = CosineSampleHemisphere(float2(Rand(rng), Rand(rng)), s.n);
                    T *= s.pb.diffuse * s.pb.ao * ((toonSurf && !diffuseChain) ? kToonIndirect : 1.0) / (1.0 - pSpec);
                    diffuseChain = true;
                }
            } else if (Rand(rng) < pSpec) {
                nd = SampleCone(float2(Rand(rng), Rand(rng)), reflect(d, s.n), cos(s.rough * 0.5));
            } else {
                nd = CosineSampleHemisphere(float2(Rand(rng), Rand(rng)), s.n);
                T *= s.albedo * ((toonSurf && !diffuseChain) ? kToonIndirect : 1.0);
                diffuseChain = true;
            }
            if (dot(nd, s.faceN) <= 0.0) break;
        }
        // S8a: the pdf of this continuation, for the MIS of an emitter the next ray happens to hit.
        prevPdfBsdf = PathBsdfPdf(isPbrHit, s.pb, s.rough, pSpec, s.n, V, nd);
        prevBsdfPos = s.pos;
        prevBsdfValid = !(toonSurf && flatIndirect && !diffuseChain) && prevPdfBsdf > 0.0;
        cameraChain = false;   // debug (LightOff): a BSDF bounce
        o = OffsetRayOrigin(s.pos, s.faceN);
        d = nd;
        if (depth >= 3u) {
            float q = min(max(T.r, max(T.g, T.b)), 0.95);
            if (Rand(rng) > q) break;
            T /= q;
        }
    }

    if (any(isnan(radiance)) || any(isinf(radiance))) radiance = 0;   // also guards the firefly clamp (inf * 0)
    if (primHit && gAutoLumParams.z < 0.5) {   // not under the roof of a stage with physical shade (Renderer sc.fog)
        // aerial perspective toward the horizon colour, same curve as the raster haze
        float f = (1.0 - exp(-primT * kHaze * 0.0011)) * 0.85;
        radiance = lerp(radiance, SkyColor(float3(d0.x, max(d0.y, 0.0) * 0.3, d0.z)), f);
    }
    float lum = Luminance(radiance);
    if (lum > kFirefly) radiance *= kFirefly / lum;
    gAccum[pix] = acc + float4(radiance, 1.0);
    gAlbedoAccum[pix] = gAlbedoAccum[pix] + float4(primAlbedo, primHit ? 1.0 : 0.0);
    float tl = Perceptual(radiance);
    gMoments[pix] = gMoments[pix] + float2(tl, tl * tl);
    if (sampleIndex == 0u) {
        gGbuffer[pix] = primHit ? float4(primN, primZ) : float4(0, 0, 0, 1e6);
        gGbufId[pix] = primHit ? primId : 0u;
    }
}

