# Lighting, volumetrics, sky and bloom

Punctual lights, clustering, emissive NEE, haze, Physical Sky, AutoLuminous, bloom, LUTs. Index: [CLAUDE.md](../../CLAUDE.md).

Punctual lights (S7a): `Renderer::kMaxPunctualLights` = 256 lights in the upload (`LightParams::punctual`, one
`GpuLight` of 112 B per light per constant-buffer slot), `SceneConstants::numLights` stays the count every shader
loops over. Spot shadow maps keep `kSpotShadowSlices` = 16 slices: `Renderer::PickSpotShadowSlices` scores the
casting spots by power x falloff at the caster x cone position x how visible the caster is, and keeps last frame's pick unless
a newcomer scores 1.5x more (hysteresis, slice kept while the light stays), so the 16 most important spots cast and
the rest are unshadowed in raster / RT. The vector is uploaded into `SceneConstants::spotViewProj` and through
`PassContext::spotSlices` to `ShadowPass` / `FillGpuLights`. Point shadows keep their budget (`PointShadowCount`,
face size halves when the map no longer fits). A slice holds characters and props only, so `render/SpotShadowPick.*`
(`tools/spot_shadow_pick_test`) gives a slice only to a spot whose cone and range reach a caster (`LightReachesSphere`
against `GpuModel::LiveBoundingSphere`, from the bones of the last `UpdateSkinning`; such a map would be empty, so the
image is the same) and `ShadowPass::DrawSlice` skips the models outside the light's volume (spots and points). The PT / offline GI light pick uses a power CDF
(`Renderer::FillLightCdf`: intensity x luminance(colour) x range^2, x the spot cone proxy) uploaded as raw floats and
bound through the bindless buffer table (`SceneConstants::lightCdfParams` = heap index + count); `shaders/light_pick.hlsli`
(`LightCdfPick`) samples it. The CDF is blind to where the shading point is, so it is only the fallback: up to 64
lights both renderers score every light at the point (unshadowed contribution) and draw one in proportion. Offline GI
uses its all-lights estimator there (`kGiAllLights` = 64 in `PunctualLighting`: the diffuse NEE to one scored light,
with a 10 % share drawn uniformly over the area lights, which are scored at their centre only, so one partly above
the point's horizon keeps a positive probability;
the specular lobe of every light) and takes 4 CDF samples per shading point above that; the glints (`GlassGlint`,
`FresnelGlint`) follow the same threshold (every light up to 64, 4 CDF picks above) and the skin translucency always
takes one CDF pick. PT (`PunctualPickScore`, `kPtScoredLights` = 64 in pathtrace.hlsl) draws one
scored light per vertex with a 10 % defensive share from the CDF (`LightCdfPdfOf`), and falls back to the plain CDF
pick above 64 lights. Measured on arena_round (50 spots, 2026-12-03, 1080p, one shot): with the CDF pick PT lost more
than half of the characters' light to the firefly clamp (dress mean 104 against raster 224; the scored pick gives 228)
and the pixel-scale noise there was 42 % of the mean (now 2.3 %), for +4.5 ms GPU per frame; offline GI left 5.6 % of
the pixels unconverged at 2048 spp (now 0.7 %). Noise debug views: docs/dev/cli.md. The volumetric march considers at
most `kVolMaxLights` = 64 lights. Clustered culling (Forward+, S7c): above `kClusterMinLights` = 16 lights the raster /
RT scene pixel shaders no longer loop over every light: `PassLightCull` (`PassLightCull.cpp`, `shaders/light_cull.hlsl`)
runs right before `ScenePass`, one thread group per froxel of a fixed 16 x 9 x 24 grid over the main camera (screen
tiles x exponential view-depth slices between nearZ and min(farZ, 1000), `ClusterSliceParams`), and tests every
light's range sphere (spots also reject the box outside their cone) against the froxel's view-space AABB; the
survivors land in the frame slot's raw `Renderer::lightClusterBuf_` block, ascending, up to `kClusterMaxLights` = 64
per cluster (a fuller cluster stores 0xFFFF and its fragments loop over every light). The scene shaders read their
fragment's list through `shaders/light_cluster.hlsli` (`LightListFor` from the world position; a fragment past the
grid's farthest slice, depth > min(farZ, 1000), is outside the culled range and keeps the full loop) via the same
bindless buffer table as the CDF (`SceneConstants::lightClusterParams` = heap index + packed grid + log-slice scale /
bias).
The order is preserved, so the image is bit-identical to the full loop; `world.hlsl`'s world-surface lights keep the
full loop, and camera feeds / quad extra views / ortho / `RenderToImage` / offline set the index to -1 (their camera
is not the grid's). No root-signature change; nothing runs at <= 16 lights (`LIGHTS ... clusters=0`).
Emissive-triangle NEE (S8a, `shaders/emissive_nee.hlsli`): every RtScene geometry whose material emits (S5 screen,
AutoLuminous, a PBR record's emissive; `GpuModel::EmitEstimate` x the rest-pose `TriAreas`) puts its triangles into a
pick table (`Renderer::BuildEmissiveTable`, at most `kEmissiveTriMax` = 262144 entries, heaviest materials kept;
rebuilt only when the geometry list or an estimate changes, one `EMISSIVE tris= emitterGeometries=` line): a
`GpuEmissiveTri` list, a normalised CDF and a per-geometry base table, raw SRVs per constant-buffer slot in the
bindless buffer table (`SceneConstants::emissiveParams`, x = -1 = no emitters: no NEE, no MIS, the old image); offline GI
uploads its own copy per image (`OfflineRenderer::EmissiveSrv`). PT (`CSPathTrace`) and offline GI (camera / bounce
vertices and the cache's gather paths) add ONE emitter sample per shading point on top of the punctual NEE, weighted
against the BSDF continuation with the power heuristic; the emission a BSDF-sampled ray finds takes the matching
weight (`EmissionAt` is the one emission function of both sides). Both halves must estimate the same integral: the
light sample's BSDF is what the continuation realises (a record's full diffuse x AO and VNDF GGX lobe
`PbrSpecCosine`, the plain surface's (1 - pSpec) diffuse and pSpec cone), its visibility is `EmissiveVisible`
(TraceClosest with the path's stochastic alpha: non-casting geometry and glass block, as they block the path, which
crosses glass as a delta event whose emitter hits keep weight 1), and cut-out emitter texels carry their coverage.
Camera hits, delta events, medium scattering events and back faces keep weight 1; the last vertex takes the light
sample whole. In offline GI the camera vertex that reads the irradiance cache light-samples the emitters with the
diffuse lobe unweighted (`EmissiveLighting` mode 1) and the gather paths leave out the table emitter they hit first.
Measured on arena_live (2026-10-26): NEE on vs off agree within 0.2 % at 2048-4096 spp in every crop.
The pick is resampled (`EmissiveSampleResampled`, `EMISSIVE_CANDIDATES` set by the including shader): that many table
samples, one kept in proportion to its geometric term at the shading point (cos x cos / d^2). The table alone knows
area x emission, so with thousands of emitter triangles (arena_round: 8,620, an audience of glow sticks) almost every
pick was far away or back-facing and the light arrived as rare large samples the firefly clamp cut: offline GI lost
46 % of the emissive light in a shaded region and left blue speckle there. `EmissiveSample::weight` is what the
estimate multiplies by; `pdf` (and `EmissiveHitPdf`) is candidates x the table pdf, the density both MIS halves
compare. Offline GI uses 8 candidates, PT 1 (= the plain pick: 4 measured no gain at one path per pixel, +3 ms).
Measured on arena_round (2026-12-04, 1080p, emissive only, no clamp, no adaptive stop): 1 vs 8 candidates agree within
1.4 % in every crop; shipping settings reach 98-99 % of that (was 54 % in the shade), true noise there 5.4 % -> 3.0 %,
the still 59 s -> 69 s.
Volumetric haze (S9, `shaders/volumetric_common.hlsli` shared by `volumetric.hlsl` and `offline_volumetric.hlsl`):
every light scales its own in-scattering by `LightValues::volumetric` (`GpuLight::_pad` / `VolLight::volumetric`) and
uses `SceneLight::volumetricG` as its Henyey-Greenstein `g` (`_pad2` / `VolLight::aniso`; absent = the fog's own).
`RenderSettings::volumetricAnisotropy` (-1 = the built-in sun 0.55 / punctual 0.3) is the fog's `g`, set by a stage's
`environment.fog.anisotropy`. Local `LightKind::FogVolume` lights become `LightParams::fogVolumes` -> `GpuFogVolume`
(StructuredBuffer, root SRV t4 space1 = `PassContext::fogVolumes`) and add a tinted extinction inside their box /
ellipsoid (density = a multiple of the base sigma0). The frame's medium (sigma0 / falloff / tint / radius) is
`LightParams::volumetric*`, filled from a stage's `environment.fog`; the haze sphere (`VolumetricMediumRadius`:
180 or the stage's `radius`, grown to hold every fog volume) is marched up to `VolumetricMaxDistance` (400, or far
enough to cross the sphere from a distant eye). g = -1 means unset everywhere (negative g is valid backscatter).
A fog stage turns the haze on for its play scene only (`App::stageFogVolumetric_`, never saved in the ini).
S9c in-path media (`OfflineJobDesc::volumetricFull`, the default; ini `volumetricFull=` / `videoVolumetricFull=`,
`--offline-volumetric single|full`, the render dialogs' "정밀 안개 계산"): the offline GI paths compute the same medium
themselves (`shaders/medium_common.hlsli`: grey extinction, scattering albedo = the tint, HG phase, delta tracking
against a per-segment majorant, ratio tracking / closed form for shadow rays, `kMediumMaxEvents` 32 then transmittance
only). Every segment of every path (camera, bounces, prepass gather paths) travels through it, at each scattering event
sun + one punctual NEE (phase weighted, times the light's `volumetric` share and the medium transmittance) and the path
continues along the HG phase, so bounce light, emissive surfaces, the sky and the fog itself light the fog and the fog
dims the light reaching the surfaces. `GpuMedium` (t5 space1, one element) carries the medium; `mode` 0 = off (the image
is the pre-S9c one, no tracking loop entered). Full skips the single-scatter pass (no double counting); raster / RT / PT
keep it. A pixel whose first interaction is in the medium writes the medium albedo and the view direction as its guides.
Defaults (no volumes, share 1, g unset, eye within 220 of the origin) reproduce the pre-S9 image.
The sun's in-scattering is NOT an event's NEE any more (`MediumSunSegment`): three stratified samples along the camera's
segment (a bounce segment one time in four). In a thin haze an event is rare and carried the whole forward lobe, above the
per-sample clamp `kFirefly`, so shafts lost light and came out as noise. Other lights: `MediumPunctualSegment`.
Under a roof (`environment.shade: "physical"`, `gAutoLumParams.z > 0.5`) GI matches the real-time view: the sun's disc in the
air is the real one (`GiShaftCos`), the phase takes the froxel pass's three octaves (`MediumPhase`), spots its boost of 6,
and the outline / particle layer takes the single-scatter haze (`volLayerOnly`, `HazeLayer`): it is rasterised over the
finished image and turned black in front of a shaft. In every path a stage material's MMD ambient glow stays at a sun of 1
there (`StageGlowLevel`, common.hlsli): scaled by a sun of 6 it lit every wall from nowhere and buried the shafts.
When comparing GI images between runs, set `volumetric` explicitly: a session keeps the last `set_render_settings`.
Real-time haze modes (S9d): `RenderSettings::volumetricMode` 0 (default) = a froxel grid, 1 = the per-pixel march
above (ini `volumetricMode=`, CLI `--volumetric-mode froxel|march`, kept for A/B). The grid is 160 x 90 screen tiles
x 64 exponential view-depth slices between nearZ and the march's own `VolumetricMaxDistance` (RGBA16F `Texture3D`s,
created on the first froxel frame in `VolumetricPass::EnsureFroxelTargets`, one `FROXEL grid=... MB=` line; nothing
is allocated while volumetrics are off). `volumetric_froxel.hlsl` runs three compute passes: `CSFroxelLight` (one
thread per froxel, centre jittered along z by an R2 sequence; medium = `VolMediumAt` of `volumetric_common.hlsli`
so the march and the grid share sigma / tint / fog volumes; in-scattering = the isotropic sky term, the sun
(raster: cascaded shadow map, RT / PT: `TraceShadowRay` against the TLAS -- `VOL_RT_SHADOWS`) and the froxel's S7c
cluster list from `light_cluster.hlsli` (all lights, capped at `kVolMaxLights`, when clustering is off), each scaled
by the light's `volumetric` share with HG phase; writes sigma_s x L, extinction), `CSFroxelTemporal` (blend with last
frame's grid reprojected through `prevViewProjNoJitter`, current weight 0.1, rejected outside the previous frustum /
on a camera cut or a frame gap, ping-pong), `CSFroxelIntegrate` (one thread per x,y column: front-to-back
`L += T S (1 - exp(-sigma dz)) / sigma`, `T *= exp(-sigma dz)`, storing the prefix of every slice).
`volumetric_froxel_apply.hlsl` samples that grid trilinearly at the pixel's own view depth and blends
`lit * T + L` (Blend::Transmittance), so the O(1) per-pixel cost does not follow the march length.
Spot beams are NOT in the grid (its 160 x 90 tiles drew thin beams as staircases): `volumetric_beams.hlsl` marches
every spot's cone per pixel at the full render resolution (`IntegrateVolume` with `VOL_SPOTS_ONLY`: spot shadow maps on
every path, gobos, the multiple-scatter phase via `VOL_PUNCTUAL_PHASE`), temporal blend 0.15, added on top as
`lit + L` (`VolumetricPass::ExecuteBeams`; `gP3.x` bit 1 tells `CSFroxelLight` to skip spots). ~1 ms on arena_live.
`RenderSettings::volumetricMultiScatter` (default on, ini `volumetricMultiScatter=`, CLI `--volumetric-ms 0|1`) adds
the three Wrenninge 2015 octaves in the injector (a = b = c = 0.5: energy a^n, phase g c^n; the stored extinction
stays the medium's own, since a and b coincide); off = single scattering exactly.
Physical Sky light (S9b-1, `LightKind::Sky`, "sky"): a stage / studio light of kind `sky` replaces the hand-set sky
gradient with Preetham 1999's clear sky (the Perez distribution in Yxy). `render/PhysicalSky.{h,cpp}` evaluates the
model on the CPU: the sun's direction from `skyTimeOfDay` (sunrise 6:00, sunset 18:00, peaking at
`skyMaxElevationDeg`) and `skyNorthDeg`, the 5 Perez coefficients of Y / x / y for `skyTurbidity`, the zenith Yxy
divided by F(0, thetaS), the night floor and the sun's Rayleigh + Mie transmittance. `BuildSceneLighting` puts those
into `LightParams::sky` (also writing `skyZenith` / `skyHorizon` / `groundColor`, so the hemisphere fill, the floor
and the haze follow the sky) and the sun's direction / colour; `FillSceneConstants` copies them into the eight
appended `SceneConstants::sky*` float4s. `SkyColor` (common.hlsli) branches on `gSkyParams.x` to
`shaders/physical_sky.hlsli`; every path (raster, RT, PT, offline GI) calls `SkyColor`, so all of them change with no
call-site edits. The model's chromaticity y gets + 0.012 on both sides (Preetham sits magenta of the daylight locus:
a mauve noon horizon), and the sky-owned sun's colour peaks at MMD's default 0.6 in gamma space. A Sun light in the scene keeps its own direction and intensity (the sky only recolours it); with no
Sun light the sky light owns the sun (and its shadows). No Sky light = `gSkyParams = 0` = the frame byte for byte
the one before S9b-1.
Stage / project data: the values live in the light's `values` (keyable, so their key frames carry them too):
`skyTimeOfDay` (default 12), `skyNorthDeg` (0), `skyTurbidity` (3, 1.7..10), `skyHaze` (0.2, 0..1),
`skyGround` (a ground albedo, 0.35 grey), `skyIntensity` (1), `skySunIntensity` (1), `skyMaxElevationDeg` (60). Their
binding targets are `lights.<name>.sky.timeOfDay|northDeg|turbidity|haze|ground|intensity|sunIntensity` (the same
nested one-level split as the S7b gobo's). Cloudless sky only: image skies / IBL are S9b-2..S9b-4.
Sky as a light (S9b-2): `render/SkyEnv.h`'s `SkyEnvBuilder` turns the Physical Sky into a `shaders/sky_env.hlsl`
environment buffer (one per renderer, one for the offline renderer; `kSkyEnvFloats` = 8296 floats): an
equirectangular 128x64 grid of `f = (luminance(SkyColor(dir)) + 1e-4) sin(theta)` with its row / marginal CDFs and
total, plus the 9 order-2 SH radiance coefficients. Four compute passes (lum, row prefix, marginal prefix, SH
integration) run every frame a sky is on, in `RecordScene` right after `UpdateScreenLights` (and once per offline
image, in `OfflineRenderer::Begin`), with `UAV` barriers between them; `SceneConstants::skyEnvParams.x` is the SRV
heap index (-1 = no sky environment: nothing built, bound or evaluated, the frame is byte for byte the old one).
* Raster / RT: `Hemisphere(n)` (mmd.hlsl) returns `SkyShIrradiance(n) / PI` while `SkyEnvOn()`: the sky's real
  Lambertian irradiance instead of the two-colour hemisphere (no `gSunIntensity` factor, `SkyColor` already has it).
* PT / offline GI: `shaders/sky_env.hlsli` samples the CDF (`SkyEnvSample` / `SkyEnvPdf`) for one sky light sample
  per shading point exactly like S8a's emissive NEE (same MIS: `MisWeightLight` against `PathBsdfPdf`, weight 1 at the
  last vertex), and a BSDF-sampled ray that escapes is weighted by `MisWeightBsdf(prevPdfBsdf, SkyEnvPdf(dir))`.
  Offline GI mirrors each side in `SkyLighting` (the `EmissiveLighting` copy), in the prepass gather paths and at
  the camera path's escape; its first gather segment is left out, as the emissive table hits are there.
Image skies (S9b-3): a Sky light's `skyMap` (stage-relative or absolute; `skyMapEncoding` auto / linear / srgb /
rgbt, `skyMapMirror`, keyable `skyMapRotationDeg` / `skyMapIntensity`, targets `lights.<name>.sky.mapRotation` /
`.mapIntensity`) replaces the Preetham model. `lights.<name>.sky.map` (3.6.0) binds the file to an enum param (`""` = no
image): `ApplyStageLightField` writes the stage-relative path, `StageSkyImages` lists the options at stage load and
`Renderer::PrepareSkyMap` decodes and uploads them on background threads (two at a time, the starting image first);
`EnsureSkyMap` waits for a prepared image that is not ready, so a rendered frame never depends on the decode time. `render/SkyMap.{h,cpp}` decodes it on the CPU into a linear RGBA16F
equirect (.hdr via `stbi_loadf`, PNG / JPG sRGB, RGBA8 DDS: Ray-MMD RGBT when any alpha != 255 (`DecodeRGBT`, range
1024), a DDS cube map converted with the D3D face table, max width 4096; EXR and BC6H / BC7 are not supported: one
`[W]`, the procedural sky stays), uploaded once per path (`Renderer::EnsureSkyMap`, `UploadBatch::CreateTextureRaw`,
one `SKYMAP` log line). `skyParams.x = 2` + `skyMapParams` / `skyMapSize`; `common.hlsli` only declares
`float3 SkyMapRadiance(float3)` and each SkyColor user defines it after its bindless table through
`shaders/sky_map.hlsli` (mmd / pathtrace / offline_gi / rtreflect / sky_env; composite.hlsl, which has no bindless
table, uses the gradient of the map's CPU averages). Mapping: u = atan2(x, z) / 2pi + 0.5 + rotation, v = acos(y) / pi
(Ray-MMD's IBL_QUALITY > 1 convention; mirror flips u). S9b-2 then lights from the image (SH ambient, PT / GI NEE). The
sky light's own sun stays (time of day); with `skySunIntensity` 0 it casts no shadow, and raster / RT then get the
image's light as ambient only (no directional shadow from the image's sun; PT / GI find it through the NEE).
The offline background override (`gBgOverride.w > 0.5`) disables the build, since that escaped radiance is not sky.
Clouds (S9b-4): a procedural layer on the S9b-1 sky (`shaders/physical_sky.hlsli` CloudHash / CloudNoise / CloudFbm /
CloudDensity / `PhysicalSkyClouds`, called from `SkyColor` between the glow and `* gSunIntensity`). Values (keyable,
defaults in brackets): `cloudCoverage` [0] 0..1, `cloudOpacity` [1], `cloudSoftness` [0.25] 0.02..1, `cloudHeightKm`
[2] 0.3..12, `cloudScaleKm` [1.5] 0.2..20, `cloudWindDeg` [0] -360..360, `cloudWindSpeed` [10] 0..100 m/s; targets
`lights.<name>.sky.cloudCoverage|cloudOpacity|cloudSoftness|cloudHeight|cloudScale|cloudWindDeg|cloudWindSpeed`.
`SceneConstants::cloudParams` = (coverage, opacity, softness, heightKm), `cloudParams2` = (scaleKm, wind offset km x / z
from `FillSceneConstants` at `view.sceneTime`); both stay 0 unless the procedural sky draws (never on an image sky), so
coverage 0 is byte-identical to the frames before S9b-4. The layer is sampled on the ground plane at the ray's height
(`dir.xz / dir.y * height` + wind), lit by the sun's colour (Henyey-Greenstein forward lobe + a self-shadow step 0.3 km
toward the sun) and by the sky / ground ambient; the CPU dims the sky-owned sun colour by `1 - 0.6 * coverage * opacity`.
Every path reads `SkyColor`, so raster / RT / PT / offline GI all show the clouds and (through S9b-2) light from them.
Limit: no cloud shadows on the ground.
AutoLuminous (そぼろ convention, native): `GpuModel::Create` flags a non-PBR material with black specular and
specular power >= 100 as `MatFlag_AutoLuminous` (cleared for pack-shaded materials); `AutoLumEmission`
(common.hlsli) adds diffuse x texture x (power - 100) / 10 x 4 as HDR after lighting in the raster / RT PS, PT and
offline GI (emitters light their surroundings there). Switch `RenderSettings::autoLuminous` (ini `autoLuminous=`,
`--auto-luminous 0|1`, lobby + studio effects toggles) -> `SceneConstants::autoLumParams.x`; off = identical frame.
Translucent stage pixels (alpha < 0.98, `MAT_STAGE`, not S2b glass) write nt.z = -1 (no AO / no SSR): SSAO no
longer greys sheer curtains. Character / prop pixels keep their reflectivity (`NormalTag` in mmd.hlsl): the normal
target is alpha-blended, so a faint face overlay (blush) took the face's AO away in the overlay's whole footprint.
PBR pixels with environment specular write nt.z = -(2 + W) (`kReflTagPbrBase`, helpers `ReflTag*` in common.hlsli),
W = the split-sum DFG weight x AO, faded out above perceptual roughness 0.3..0.65. The PS already added W x sky, so
RT reflections return alpha 0 on a miss and 1 on a hit, and the composite adds W x (hit - SkyColor(R)) instead of
lerping (a wet road reflected only the sky before: hits weighed luminance(f0) x (1 - rough), ~0.04).
Bloom look (`RenderSettings::bloomLook`, `BloomLook` in RenderTypes.h; ini `bloom*=`, `--bloom-kernel/-blend/-depth-mask/
-intensity/-threshold/-radius`, MCP `set_render_settings bloom_*`, UI `App::DrawBloomControls`): mip chain levels
weighted falloff^j (radius) and normalised (`RenderTargets::bloomScale`); bloom alpha = luminance x linear depth through
every level, so post.hlsl's depth mask knows the sources' depth; energy-conserving blend subtracts the scattered share
(`bloom_common.hlsli`) before adding the bloom. Convolution bloom = `render/BloomFft.*` (shared with the offline
renderer): procedural per-channel kernel (core + Moffat glow + power-law spikes, dispersion = channel scale),
(R,G) and (B,A) as two FFT runs, each channel normalised by its own sum, spectrum rebuilt only when the kernel changes.
Colour LUTs (`ColorLut.h`) are 32³ strips uploaded with `Renderer::SetColorLut`; PostPass applies them after the sRGB encode.
- Area lights in raster / RT (`AreaGrid` / `AreaGridPoint`, shaders/common.hlsli): a midpoint grid over the rectangle, spaced by half the distance
  to it (1 point far away, up to 12 along a strip next to a wall), so diffuse, specular and reflection hits match the path tracers' area samples;
  RTGI draws a random point. The shadow still comes from the light's own shadow sample. World packs keep the centre point (`WorldPunctualLight`).
