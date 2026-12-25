// The radiance of one reflection hit, shared by rtreflect.hlsl (compute) and mmd.hlsl's RT glass branch.
// Requires rt_common.hlsli and pbr_common.hlsli before it. The includer defines REFLECT_LIGHTS (the light buffer),
// REFLECT_LIGHT_T (its element type) and optionally REFLECT_MAX_LIGHTS (default 256 = Renderer::kMaxPunctualLights) and
// REFLECT_HDR_EMISSIVE (a hit's PBR emissive is not clamped to 1).
#ifndef REFLECT_HIT_HLSLI
#define REFLECT_HIT_HLSLI

#ifndef REFLECT_LIGHTS
#error "reflect_hit.hlsli: define REFLECT_LIGHTS (and REFLECT_LIGHT_T) before including"
#endif
#ifndef REFLECT_MAX_LIGHTS
#define REFLECT_MAX_LIGHTS 256u
#endif

// Punctual-light irradiance at a reflection hit (colour * shadow * attenuation * diffuse term), summed over the
// frame's lights (every light: a light out of range or outside its cone is skipped before any shadow ray). The
// caller multiplies by the hit's linear albedo.
// `lambert`: plain N.L (a stage surface under traced GI, mmd.hlsl StagePunctualSoft) instead of the toon step.
float3 ReflectPunctualLights(const RtSurface s, bool lambert) {
    float3 sum = 0;
    const uint n = min((uint)gNumLights, REFLECT_MAX_LIGHTS);
    [loop] for (uint i = 0; i < n; ++i) {
        REFLECT_LIGHT_T l = REFLECT_LIGHTS[i];
        if (l.affectDiffuse <= 0.0) continue;
        float dist;
        float3 ld;
        float atten;
        if (l.isArea > 0.5) {
            // the shadow ray goes to the light's centre: a mirror reflection has no temporal accumulation to hide noise
            float3 d = l.pos - s.pos;
            dist = length(d);
            ld = d / max(dist, 1e-4);
            const AreaLightGrid a = AreaGrid(s.pos, l.pos, l.dir, l.areaWidth, l.areaHeight);
            atten = 0.0;
            [loop] for (int p = 0; p < a.n.x * a.n.y; ++p) {
                float3 pd;
                const float w = AreaGridPoint(a, p, s.pos, l.invRange, l.falloff, pd);
                const float c = dot(s.normal, pd);
                atten += w * (lambert ? saturate(c) : smoothstep(-0.05, 0.25, c));
            }
        } else {
            float3 d = l.pos - s.pos;
            dist = length(d);
            ld = d / max(dist, 1e-4);
            atten = PunctualFalloff(dist, l.invRange, l.falloff);
            if (l.cosOuter > -1.0) atten *= smoothstep(l.cosOuter, l.cosInner, dot(-ld, l.dir));
        }
        if (atten <= 0.0) continue;

        const float ndp = dot(s.normal, ld);
        const float diff = l.isArea > 0.5 ? 1.0 : lambert ? saturate(ndp) : smoothstep(-0.05, 0.25, ndp);
        float3 shadowFactor = 1.0;
        // the direct path's shadow condition (mmd.hlsl SpotShadow / PointShadowRt): a light without a shadow slice
        // lights its surfaces unshadowed there, so its reflection must not trace one either
        const bool shadowed = l.shadowType > 0.5 && (l.cosOuter > -1.0 ? l.shadowSlice >= 0.0 : l.pointShadowSlice >= 0.0);
        if (shadowed) {
            const float rawVis = Luminance(saturate(TraceShadowRayTinted(OffsetRayOrigin(s.pos, s.faceNormal), ld,
                                                                        max(dist - 0.05, 0.0), RT_MASK_CHARACTER)));
            shadowFactor = ShadowTransmission(rawVis, l.shadowDensity, l.shadowColor);
        }
        sum += l.color * shadowFactor * atten * diff;
    }
    return sum;
}

// Radiance of one reflection hit: the MMD material model (texture / PBR albedo / emissive, the sun with its traced
// shadow, the hemisphere) plus the punctual lights. `R` is the direction of the ray that hit it.
// `gi` = the traced diffuse light at the hit (rtgi.hlsl); negative = none, the sky / ground fill.
float3 ReflectHitRadiance(RtHit hit, float3 R, float3 gi) {
    RtGeometry g = LoadGeometry(hit.instanceId, hit.geometryIndex);
    RtSurface s = FetchSurface(g, hit.prim, hit.bary);
    if (dot(s.faceNormal, R) > 0) s.faceNormal = -s.faceNormal;
    if (dot(s.normal, s.faceNormal) < 0) s.normal = -s.normal;

    float4 tex = SampleBaseTexture(g, s.uv, 1.0 + log2(1.0 + hit.t / 20.0));
    // A hit with a PBR record takes its PBR albedo (and emissive) instead of the PMX texture (no full PBR at hits).
    // tex.rgb stays gamma-space: the reflect shading below decodes it like MaterialAlbedo/MaterialLit expect.
    float3 pbrEmissive = 0;
    float3 recordAlbedo = -1.0;   // linear: PbrAlbedo already holds the base colour, MaterialAlbedo would multiply it again
    if (g.pbrIndex != 0xFFFFFFFFu) {
        GpuPbrMaterial pm = PbrLoadMaterial((int)g.pbrSrv, g.pbrIndex);
        recordAlbedo = saturate(PbrAlbedo(pm, s.uv, g.diffuse.rgb));
        tex.rgb = LinearToSrgb(recordAlbedo);
#ifdef REFLECT_HDR_EMISSIVE
        pbrEmissive = PbrEmissive(pm, s.uv);   // a full-resolution reflection keeps an HDR emitter's strength
#else
        pbrEmissive = saturate(PbrEmissive(pm, s.uv));
#endif
    }
    float3 L = -gLightDir;
    float ndl = dot(s.normal, L);
    float3 sh = 1.0;
    if ((g.flags & MAT_RECEIVE) && gCascadeSplits.w > 0.5 && ndl > 0 && gSunShadowParams.x > 0.5)
        sh = saturate(TraceShadowRayTinted(OffsetRayOrigin(s.pos, s.faceNormal), L, 2000.0, 0xFFu));

    float3 shTrans = ShadowTransmissionRgb(sh, gSunShadowParams.z, gSunShadowColor.rgb);
    float3 lightTerm = shTrans * smoothstep(-0.1, 0.2, ndl);
    float3 lit = MaterialLit(g, tex.rgb);
    float3 c = lerp(lit * 0.62, lit, lightTerm);
    float3 albedoLin = recordAlbedo.x >= 0.0 ? recordAlbedo : SrgbToLinear(saturate(MaterialAlbedo(g, tex.rgb)));
    const float3 toonSun = (g.flags & MAT_STAGE) ? (float3)gSunIntensity : ToonSunLevelAt(lightTerm);
    if (gi.x >= 0.0 && (g.flags & MAT_SCREEN) == 0u) {
        // the same light the surface has when it is seen directly (mmd.hlsl GiStageDirect / AmbientFill)
        if (g.flags & MAT_STAGE)
            return SrgbToLinear(saturate(g.ambient * tex.rgb)) * StageGlowLevel() * 0.5 + pbrEmissive +
                   albedoLin * (SrgbToLinear(gLightColor) * (3.0 * gSunIntensity * saturate(ndl)) * shTrans + gi +
                                ReflectPunctualLights(s, true));
        return SrgbToLinear(saturate(c)) * toonSun + pbrEmissive +
               albedoLin * (gi * 0.6 + ReflectPunctualLights(s, false));   // 0.6 = mmd.hlsl kGiToon
    }
    float3 hemi = lerp(gGroundColor, gSkyZenith, saturate(s.normal.y * 0.5 + 0.5)) * gSunIntensity;
    if (gAutoLumParams.z > 0.5 && (g.flags & MAT_STAGE) && (g.flags & MAT_SCREEN) == 0u)   // environment.shade: "physical"
        return SrgbToLinear(saturate(g.ambient * tex.rgb)) * StageGlowLevel() * 0.5 + pbrEmissive +
               albedoLin * (SrgbToLinear(gLightColor) * (3.0 * gSunIntensity * saturate(ndl)) * shTrans +
                            hemi * gHemiStrength + ReflectPunctualLights(s, true));
    return SrgbToLinear(saturate(c)) * toonSun + albedoLin * hemi * gHemiStrength + pbrEmissive +
           albedoLin * ReflectPunctualLights(s, false);
}

#endif
