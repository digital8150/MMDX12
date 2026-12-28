# Stages and materials

PBR material data, MMDX stages, gallery, screens, mirrors, draw cost, gobos. Index: [CLAUDE.md](../../CLAUDE.md).

- PBR material data (2.0.0): per-character material source (기본 / Ray-MMD, saved as `characterMaterial=` ini lines and
  `.mmdxproj` "material"), `--material-source default|ray` overrides it for a run, and
  `--pbr-debug none|albedo|normal|roughness|metalness|ao|emissive|model` shows one channel (`asset/PbrMaterial`,
  `shaders/pbr_common.hlsli`). Imported glTF/GLB/VRM/FBX models fill the same block from their PBR maps
  (asset/ModelImport `ImportedPbr`, `BuildImportedPbrModelData`); VRM / MToon / KHR_materials_unlit stay NPR (no record).
  S2a adds the glTF material extensions to the record (transmission / ior / volume, HDR emissive strength, clearcoat,
  specular / sheen stored only, KHR_texture_transform) and imports KHR_lights_punctual as `ImportedLight`s
  (`asset/StageLights`, a stage's `"gltfLights": true`). S2b (`shaders/dielectric.hlsli`, `RtGeom_Transmissive`):
  transmission > 0 is a mesh dielectric — raster / RT blend with `alpha = 1 - transmission * (1 - Fresnel)` and report
  the Fresnel as reflectivity, RT / PT / GI refract (thin straight through, a volume with Snell + Beer-Lambert, rough
  interfaces GGX-perturbed; `PtPbrTransmit` takes the shading normal for smooth thin glass and the face normal for a
  volume), and shadow rays through it return a tint (`TraceShadowRayTinted`) instead of stopping.
  On the RayTraced path the scene PS traces the glass's reflection itself (`GlassReflection` in mmd.hlsl,
  `shaders/reflect_hit.hlsli` shared with rtreflect.hlsl, `SceneConstants::autoLumParams.y`); raster glass shows the S10
  planar reflection when it is flat (`MirrorPlane::glass`, Fresnel-weighted, ranks at 1/4 of a mirror; curved glass:
  sky only).
  A rule's `"depthWrite": false` (`GpuModel::Material::stageNoDepth`, set by `SetPbrOverrides`) takes a glass shell out
  of every depth (scene PSOs `psoNd*`, feeds, RR guides, the outline layers of PT and offline GI), so characters, world
  overlays, fog and DoF see the scene inside it. Not the .emd `noDepthWrite`: that one also leaves the BLAS.
  Coloured glass: the tint is per channel everywhere a sun ray is traced (`ShadowTransmissionRgb` in common.hlsli:
  mmd.hlsl `ShadowVis` is float3 under RT_SHADOWS, PT, GI, the froxel / offline haze, world packs' `PackSunLight`); a
  surface pack still gets one number (`shadow` / `sunVis`). A fully clear or fully blocked ray gives the old result, so
  scenes without glass do not change. The view through raster / RT glass is coloured by a multiply draw right before the
  lit one (`ScenePass::DrawGlassTint`, `PSGlassTint`; PSOs built on the first glass drawn). Raster: transmissive
  materials are not in the cascades; `ShadowPass::DrawSunTint` draws them into the sun tint map instead
  (`shaders/sun_tint.hlsli`), which colours the sun behind glass. Limits: the map keeps one colour and the nearest depth, so
  a receiver between two sheets also takes the farther sheet's colour, and without SM 6.0 the sun passes glass uncoloured.
- MMDX stages (docs/stage_format.md, `asset/StageManifest.h`): a folder with a `stage.json`. Play mode loads its parts
  through `LoadScenePackage` and the studio through `LoadStudioStage` / `LoadStudioPackage` /
  `LoadStudioProjectPackage` (manifest order, not the library's flat part list); the manifest's `materials` rules are
  applied on the loader thread (`asset/StageMaterials`), and `app/StageRuntime` evaluates the stage every frame at the
  song time: `lights.*` targets feed `BuildSceneLighting` (play mode's lighting picker "스테이지 조명", the scene default
  when the stage has lights) and `materials.*` targets go through `GpuModel::SetPbrOverrides`. Installed stages live in
  `<exe>/stages/<id>/` with the id prefix `stages:`; the lobby saves the variant as `stageVariant=<id>|<stage id>` and
  `--stage-variant <id>` overrides one run (`studioaddlib stage <substr>` works for them, `studiostate` logs
  `stageVariant=`). In the studio an MMDX stage is ONE entity (`studio::StudioStage`: the parts still load as models,
  `StudioModel::stageUid`) whose variant, param base values, keyed params (`RowKind::StageParam`, category "스테이지") and
  imported cue tracks are saved in the project ("stages", since format version 4) and never in the installed stage; its rig
  lights are scene lights tagged with the stage and are replayed every frame (editor and offline), the fields a binding
  drives are read-only in the light inspector. Script: `studiostageparam` / `studiostagekey` / `studiostagecues`,
  `studiostate` logs one `STUDIOSTAGE` line per stage.
  L0 `drivers` (stage.json) modulate float / int / colour params from `audio.beat|bar|onset|energy|section` or `time`
  (shapes pulse / saw / sine / triangle / square / ramp, blend set / add / mul, optional `amount` param), applied last in
  `EvaluateStage` (after overrides); the app passes `StageSignals` (`App::StageAudioSignals`: the beat analysis at the
  frame's audio time, `audioValid` false = audio drivers skipped). Bindings take an optional `gain` param (`out * g`).
- Stage gallery (S12, docs/stage_format.md "Distribution"): `app/StageStore.*` (the shader-pack store's rules: index
  sources, SHA-256, revoked, `minEngine`) fetches `stages/index.json`, downloads a stage zip **resumably**
  (`net::DownloadToFileResumable`, `<exe>/cache/stage_downloads/<id>-<version>.zip.part`, `Range: bytes=` + 206 / 200 /
  416 handling) and installs it into `<exe>/stages/<id>/` through `InstallStageZip` (extract into
  `<exe>/stages/.incoming/`, one `stage.json` with `"format": "mmdx-stage"` and the index's id, rename into place; an
  update keeps the old folder until the new one is in, restores it on failure). `Screen::Gallery` + `app/UiGallery.cpp`
  (top nav "갤러리", card grid + detail pane, `--screen gallery`, `--gallery-index <url|path>` for one run; online stages
  only so far) uninstalls by deleting the folder (refused while a scene / the studio uses it) and calls
  `StartRevalidation()` after every install / update / uninstall so the lobby's stage list updates without a restart.
  `tools/stage_store_test` covers the index parse, the install core and the resume decision seam.
- Stage screens (S5, docs/stage_format.md "screens"): `render/StageScreens.*` owns one texture per screen (owned by the
  Renderer, updated before the scene passes) and binds it to the materials the screen claims through
  `GpuModel::BindMaterialTexture`, marked `MatFlag_Screen` (the texture is the emission; raster / RT / PT / offline GI
  read it via `ScreenEmission` in `shaders/common.hlsli`). Sources: `none` (black), `image` (decoded once),
  `video` (`render/VideoTexture.*`, one decoder per video screen, exact frames offline), `camera` (the scene
  re-rendered from that camera into the screen before the main scene: raster lit, own constant-buffer / light slots,
  no TAA / upscaler / DoF / volumetrics / effects / MME / packs, at most 960x540, two feeds per frame round robin) and
  `program` (S6: a bundled screen pack, `screen.hlsl` -> `PackScreen`, drawn into the screen texture once per frame by
  its own fullscreen PSO — see [shader-packs.md](shader-packs.md)). The app fills `FrameView::screens` (`ScreenView` per screen per
  part) from `app/StageRuntime` (play) / `StudioStageScreens` (studio, `camera` may be `uid:<n>` = an S4 studio camera);
  the studio's stage panel writes per-screen overrides into the project (`"screens"`, version 6) and the ui-script
  command `studioscreen <stage index> <screen id> <none|image|video|camera> [file|camera]` sets one (`studiostate` logs
  one `STUDIOSCREEN` line per screen). S8b makes each screen an area light in raster / RT (`Renderer::UpdateScreenLights`,
  `shaders/screen_light.hlsli`: one rectangle per screen material fitted at load, axes oriented by the material's uv;
  diffuse colour = the screen texture's average from `shaders/screen_light_avg.hlsl` (one 16x16 group per light into a
  raw buffer, `screenLightParams.z`), one-sided polygon irradiance (sign oriented by the axes' handedness) + a
  representative-point specular that samples the texture, at most 16 per frame; off with
  `RenderSettings::screenLights` / ini `screenLights=0` / `--screen-lights 0`; PT / offline GI keep S8a's NEE).
- Planar mirrors (S10, docs/stage_format.md "Planar mirrors"): a stage material rule's `"mirror": true` sets
  `MatFlag_Mirror` (`render/ShaderInterop.h`, `shaders/common.hlsli` / `rt_common.hlsli`). `GpuModel::Create` fits one
  plane per mirror material once from its rest-pose vertices (area-weighted centroid + area-weighted vertex normals,
  coplanar within 1 % of the material's extent; otherwise the material shows its tint only) and exposes it through
  `GpuModel::MirrorPlanes()` (model space; the frame's root transform makes it world space). Raster only,
  `Renderer::UpdateMirrors` (called from `RecordScene` after the S5 feeds, so a mirror sees this frame's screens) keeps
  the at most two largest planes that face the eye and touch the view frustum, `EnsureMirrorTargets` creates the
  RGBA16F reflection targets at half the render resolution on the first mirror frame (released in `Shutdown`, recreated
  on resize), and `RenderMirror` draws the scene from the reflected camera (own constant-buffer / light slots,
  `SceneConstants::clipPlane` discards geometry behind the mirror, `mirrorParams.x = 0` so mirrors inside it show their
  tint). The scene PS samples the reflection in `MirrorReflection` (`shaders/pbr_common.hlsli`) by the pixel's own world
  position projected through `mirrorViewProj[slot]`, tinted by the base colour and blurred by the roughness. RT / PT /
  offline GI reflect a mirror hit as a delta event (tint weight, cone lobe when rough; `prevBsdfValid = false`); quad /
  ortho views, feeds and `RenderToImage` show the tint only. No mirror material = no textures, no extra render, identical
  frame.
- Live feed refresh (`StageScreens::FeedViewer`, filled in `Renderer::UpdateStageScreens`): a feed is due by its `fps`
  on `sceneTime`; out of view (`GpuModel::MaterialInView`) it drops to `kLightOnlyFeedFps` while the screen lights read
  its texture or another feed's screen is in view (that feed's camera may show it; not tested exactly), or stops. `FrameView::videoExact` draws the feeds every frame (still at most `kMaxFeedsPerFrame`): a held
  picture would depend on the frames before it and break stills and team segments.
- Feed shadows: feeds run before the passes, so the frame's first feed draws `ShadowPass` itself (`feedShadows_`; the
  frame's own run is skipped). Reading the maps of the frame before was wrong on the first frame of a still or segment.
  The sun cascades and the glass tint are drawn for a feed on every path; `BeginOffline` creates the maps (a CLI still
  has no real-time frame before it) and fills the frame slot's lights. Spot shadows are missing in a PT feed and point
  shadows in RT / PT feeds: those paths draw no such maps.
- Offline GI denoiser and screens: the albedo guide of a screen is its picture, mixed with the haze by a fixed
  transmittance quadrature (`offline_gi.hlsl` `ScreenGuide`). With guide 0 the denoiser wiped fine detail out of the
  picture, and samples scattered in the haze (`volumetricFull`) left bright single pixels. `--offline-debug raw|albedo`
  shows which side a grain comes from. Other very dark materials in haze still mix the random guide.
- Stage draw cost (neon_plaza 45 -> 21 ms, RTX 4070 Ti): screens with the same camera + size are one feed (`StageScreens`:
  it renders once, the others `CopyResource`; `kMaxFeedsPerFrame` counts distinct cameras). A static stage (one bone, no
  vertex morph, >= 50k triangles) sorts its opaque materials' triangles by xz cell at load (`BuildDrawCells`,
  `STAGECELLS` log line; blending materials and material morph targets keep their order) and `GpuModel::DrawMaterial` draws only the cells inside a
  `CullFrustum` (sun cascades x / y planes, camera / feed / mirror views all six), since a baked stage's material spans
  the whole set and a whole-material test culls nothing. The raster camera view has a depth pre-pass
  (`ScenePass::DrawDepthPrepass`: `GpuModel::DepthPrepassMaterial`, no PS, DSV only; models with a surface pack or MME
  and materials with a bound screen / video texture skip it), which is why VSMain's clip position is `precise` (the two PSOs must rasterise the same depth).
- Spot gobos (S7b, docs/stage_format.md "`gobo`"): a spot may carry a projected stencil (`SceneLight::gobo` = a file
  path + `goboRotation` / `goboScale` / `goboSpin` / `goboFocus`; a stage light's path is relative to the stage folder and
  `app/StageRuntime` resolves it). `GpuLight` stays 112 B: the per-light gobo data is a second raw buffer
  (`GpuGobo`: texture SrvHeap index, rotation radians incl. spin x `FrameView::sceneTime`, uv scale, focus mip bias),
  uploaded per constant-buffer slot exactly like the light CDF (`Renderer::FillGoboTable`) and pointed at by
  `SceneConstants::goboParams.x` (-1 = no gobo in the frame: no fetch, the old image). Textures are decoded once per path
  (`asset/ImageLoader.h`, full mip chain) into the shared bindless `SrvHeap` and cached in `Renderer::gobos_`; a broken
  file is one `[W]` and the light shines without it. `shaders/gobo.hlsli` is the one projection helper (spot frame, uv =
  local.xy / local.z / tan(outer half angle) / scale, rotated, + 0.5; outside [0,1] = 0; the sample multiplies the
  light's rgb), used by the raster scene loops (`mmd.hlsl`), `pathtrace.hlsl`, `offline_gi.hlsl` (surfaces, skin, medium
  NEE) and the volumetric froxel injector / offline march (`volumetric_froxel.hlsl`, `offline_volumetric.hlsl`, the
  `VOL_GOBO` branch of `volumetric_common.hlsli`, +1 mip to keep the haze quiet). World packs (`world.hlsl` `WorldPunctualLight`,
  behind the surface lighting and the `world.lights` API) read it through the bindless tables both world graphics root
  signatures carry (space7 / space8). Fixture: stagegen `gobo_test`, two world patches over the floor pools. Out of
  scope: the legacy per-pixel march.
