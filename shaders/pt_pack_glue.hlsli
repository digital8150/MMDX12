// Shared PT pack glue (docs/shader_pt_api.md). Included by offline_gi.hlsl and pathtrace.hlsl under MMDX_PT_PACK.
#ifndef PT_PACK_GLUE_HLSLI
#define PT_PACK_GLUE_HLSLI

#include "pt_pack_api.hlsli"

static uint s_PtPackTexBase = 0;
static uint s_PtPackTexCount = 0;
static uint s_PtPackClampMask = 0;
static uint s_PtPackExtBase = 0;
static uint s_PtPackExtCount = 0;
StructuredBuffer<float4> gPackExtSlots : register(t3, space1);

// Hit geometry of the current pack surface (set by PtPackBindRecord), for the sphere / toon helpers.
static RtGeometry s_PtPackGeom;
static bool s_PtPackGeomValid = false;

void PtPackBindRecord(RtPtPackRecord rec) {
    s_PtPackTexBase = rec.texBase;
    s_PtPackTexCount = rec.texInfo & 0xFFu;
    s_PtPackClampMask = (rec.texInfo >> 8) & 0xFFFFu;
    s_PtPackExtBase = rec.extSlotBase;
    s_PtPackExtCount = rec.extSlotCount;
}

#if defined(PACK_CAP_PARAMS_EXT) && PACK_CAP_PARAMS_EXT
#ifndef PACK_PARAM_COUNT
#define PACK_PARAM_COUNT 128u
#endif
float PtPackParam(uint i) { return gPackExtSlots[s_PtPackExtBase + (i & 127u)].x; }
inline int PtPackParamInt(uint i) { return (int)round(gPackExtSlots[s_PtPackExtBase + (i & 127u)].x); }
inline bool PtPackParamBool(uint i) { return (gPackExtSlots[s_PtPackExtBase + (i & 127u)].x > 0.5); }
inline float3 PtPackParamColor(uint i) { return gPackExtSlots[s_PtPackExtBase + (i & 127u)].rgb; }
inline float4 PtPackParamColor4(uint i) { return gPackExtSlots[s_PtPackExtBase + (i & 127u)]; }
inline float3 PtPackParamVec3(uint i) { return gPackExtSlots[s_PtPackExtBase + (i & 127u)].xyz; }
inline uint PtPackParamCount() { return (uint)PACK_PARAM_COUNT; }

#define PackParam(i) PtPackParam(i)
#define PackParamInt(i) PtPackParamInt(i)
#define PackParamBool(i) PtPackParamBool(i)
#define PackParamColor(i) PtPackParamColor(i)
#define PackParamColor4(i) PtPackParamColor4(i)
#define PackParamVec3(i) PtPackParamVec3(i)
#define PackParamCount() PtPackParamCount()
#endif

void PtPackBindGeometry(RtGeometry g) {
    s_PtPackGeom = g;
    s_PtPackGeomValid = true;
}

uint PtPackTexCount() {
    return s_PtPackTexCount;
}

float2 PtPackTexSize(uint i) {
    if (i >= s_PtPackTexCount) return float2(1.0, 1.0);
    uint w, h;
    gBindlessTex[NonUniformResourceIndex(s_PtPackTexBase + i)].GetDimensions(w, h);
    return float2((float)w, (float)h);
}

float4 PtPackSampleTexLevel(uint i, float2 uv, float lod) {
    if (i >= s_PtPackTexCount) return float4(1.0, 1.0, 1.0, 1.0);
    uint srvIndex = s_PtPackTexBase + i;
    bool clamp = ((s_PtPackClampMask >> i) & 1u) != 0;
    if (clamp) {
        return gBindlessTex[NonUniformResourceIndex(srvIndex)].SampleLevel(gLinear, uv, lod);
    } else {
        return gBindlessTex[NonUniformResourceIndex(srvIndex)].SampleLevel(gLinearWrap, uv, lod);
    }
}

float4 PtPackSampleTex(uint i, float2 uv) {
    return PtPackSampleTexLevel(i, uv, 0.0);
}

// Sekai sphere-slot / toon-slot textures of the hit geometry (set by PtPackBindGeometry). Explicit
// LOD 0, wrap addressing, material-morph factors applied; white when absent / no geometry.
bool PtPackHasSphereTex() { return s_PtPackGeomValid && (s_PtPackGeom.flags & MAT_HAS_SPHERE_TEX) != 0; }
float4 PtPackSampleSphereUv(float2 uv) {
    if (!PtPackHasSphereTex()) return float4(1, 1, 1, 1);
    RtGeometry g = s_PtPackGeom;
    float4 c = gBindlessTex[NonUniformResourceIndex(g.sphereSrv)].SampleLevel(gRtWrap, uv, 0);
    return ApplyTexFactor(c, g.sphereMul, g.sphereAdd);
}
bool PtPackHasToonMap() { return s_PtPackGeomValid && (s_PtPackGeom.flags & MAT_TOON_MAP) != 0; }
float4 PtPackSampleToonUv(float2 uv) {
    if (!PtPackHasToonMap()) return float4(1, 1, 1, 1);
    RtGeometry g = s_PtPackGeom;
    float4 c = gBindlessTex[NonUniformResourceIndex(g.toonSrv)].SampleLevel(gRtWrap, uv, 0);
    return ApplyTexFactor(c, g.toonMul, g.toonAdd);
}

RtPtPackRecord LoadPtPackRecord(uint packSrv) {
    ByteAddressBuffer buf = gBindlessBuf[NonUniformResourceIndex(packSrv)];
    RtPtPackRecord rec;
    uint4 v0 = buf.Load4(0);
    rec.materialClass = v0.x;
    rec.headValid = v0.y;
    rec.texBase = v0.z;
    rec.texInfo = v0.w;
    rec.headRight = asfloat(buf.Load4(16));
    rec.headUp = asfloat(buf.Load4(32));
    rec.headForward = asfloat(buf.Load4(48));
    rec.params[0] = asfloat(buf.Load4(64));
    rec.params[1] = asfloat(buf.Load4(80));
    rec.params[2] = asfloat(buf.Load4(96));
    rec.params[3] = asfloat(buf.Load4(112));
    rec.headPos = asfloat(buf.Load4(128));
    uint2 ext = buf.Load2(144);
    rec.extSlotBase = ext.x;
    rec.extSlotCount = ext.y;
    return rec;
}

// Composes the sun direct term from PtPackOut and geometry/lighting terms.
float3 PtPackComposeSunDirect(PtPackOut ptPackOut, float3 n, float sunVis, float flatVal) {
    float ndl = dot(n, -gLightDir);
    float2 edge = ptPackOut.terminator.y > ptPackOut.terminator.x ? ptPackOut.terminator : float2(-0.12, 0.22);
    float terminator = smoothstep(edge.x, edge.y, ndl + ptPackOut.shadowBias);
    float term = lerp(terminator * sunVis, lerp(1.0, sunVis, 0.8), flatVal);
    return lerp(ptPackOut.albedo * ptPackOut.shadowTint, ptPackOut.albedo, term) * ToonSunLevelAt(term) + ptPackOut.specular * sunVis;
}

// Composes the sun direct term with the pack's optional lighting controls (`lgt.flatIndirect`,
// `lgt.sunShadow`, `lgt.lit`; see pt_pack_api.hlsli). Used only by packs that define
// PT_PACK_HAS_LIGHTING; it is never called otherwise, so the legacy codegen is untouched.
float3 PtPackComposeSunDirect(PtPackOut ptPackOut, PtPackLighting lgt, float3 n, float sunVis, float flatVal) {
    float ndl = dot(n, -gLightDir);
    float2 edge = ptPackOut.terminator.y > ptPackOut.terminator.x ? ptPackOut.terminator : float2(-0.12, 0.22);
    float terminator = smoothstep(edge.x, edge.y, ndl + ptPackOut.shadowBias);
    float vis = lgt.sunShadow >= 1.0 ? sunVis : lerp(1.0, sunVis, lgt.sunShadow);   // sunShadow 1 = old (full traced visibility)
    float term = lerp(terminator * vis, lerp(1.0, sunVis, 0.8), flatVal);
    // a pack that supplies a direct lit value skips the terminator / shadowBias composition
    if (lgt.lit >= 0.0) term = lerp(lgt.lit * vis, lerp(1.0, sunVis, 0.8), flatVal);
    return lerp(ptPackOut.albedo * ptPackOut.shadowTint, ptPackOut.albedo, term) * ToonSunLevelAt(term) + ptPackOut.specular * vis;
}

float3 PtPackComposeSunDirect(PtPackOut ptPackOut, float3 n, float sunVis, bool flatSurface) {
    return PtPackComposeSunDirect(ptPackOut, n, sunVis, flatSurface ? 1.0 : 0.0);
}

#endif // PT_PACK_GLUE_HLSLI
