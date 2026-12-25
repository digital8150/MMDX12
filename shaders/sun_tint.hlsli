// The colour of sunlight that came through glass, for the paths that read the sun's shadow map (raster frames, camera
// feeds, planar reflections, the raster haze). ShadowPass draws the transmissive casters of every cascade into one map
// (three tiles side by side) instead of the depth map: rgb = the product of what each sheet lets through (the shadow
// rays' rule, pbr_common.hlsli TransmissiveTintAt), a = the depth of the sheet nearest to the sun.
// Only a receiver behind that sheet is tinted; one between two sheets takes the colour of both (the map has one layer). gSunShadowParams.w = 1 + the map's SRV index, 0 = no glass in the frame.
#ifndef SUN_TINT_HLSLI
#define SUN_TINT_HLSLI

static const float kSunTintBias = 0.002;   // of the cascade's depth range: a pane does not tint its own surface

// uv = the cascade's shadow uv, z = the receiver's cascade depth, uvPerUnit = shadow uv per world unit,
// depthRange = the cascade's depth in world units, tanA = the sun disc's half angle, rot = the disk's turn. The blur
// counts only where the sun gets through (`depth`, the cascades): the wall around a window is not clear glass.
float3 SunGlassTint(Texture2D<float4> map, SamplerState smp, Texture2DArray<float> depth, SamplerComparisonState cmp, float2 uv, int c, float z, float uvPerUnit, float depthRange,
                    float tanA, float rot) {
    float w, h;
    map.GetDimensions(w, h);
    const float edge = 0.5 / h;
    // the sheet between the receiver and the sun (its distance sets how far the disc blurs the pattern)
    float zg = 1.0;
    [unroll] for (int k = 0; k < 6; ++k) {
        const float a = (k + 0.5) * 2.39996323 + rot;
        const float2 t = clamp(uv + float2(cos(a), sin(a)) * sqrt((k + 0.5) / 6.0) * min(tanA * 120.0 * uvPerUnit, 0.03), edge, 1.0 - edge);
        zg = min(zg, map.Load(int3((t.x + c) * h, t.y * h, 0)).a);
    }
    if (z - zg < kSunTintBias) return 1.0;
    const float radius = clamp((z - zg) * depthRange * tanA * uvPerUnit, edge, 0.03);
    float4 sum = 0.0;
    [unroll] for (int j = 0; j < 12; ++j) {
        const float a = (j + 0.5) * 2.39996323 + rot;
        const float2 t = clamp(uv + float2(cos(a), sin(a)) * sqrt((j + 0.5) / 12.0) * radius, edge, 1.0 - edge);
        const float3 tint = map.SampleLevel(smp, float2((t.x + c) / 3.0, t.y), 0).rgb;
        sum += float4(tint, 1.0) * (depth.SampleCmpLevelZero(cmp, float3(t, c), z - kSunTintBias) + 1e-3);
    }
    return sum.rgb / sum.a;
}

// The same for a point of the air (one filtered read: a froxel is wider than the pattern's blur).
float3 SunGlassTintAir(Texture2D<float4> map, SamplerState smp, float2 uv, int c, float z) {
    float w, h;
    map.GetDimensions(w, h);
    const float2 t = clamp(uv, 0.5 / h, 1.0 - 0.5 / h);
    const float4 s = map.SampleLevel(smp, float2((t.x + c) / 3.0, t.y), 0);
    return z - map.Load(int3((t.x + c) * h, t.y * h, 0)).a < kSunTintBias ? 1.0 : s.rgb;
}
#endif
