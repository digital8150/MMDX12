# Shader packs, world effects and stage-bundled packs

The MMDX effect ecosystem. Index: [CLAUDE.md](../../CLAUDE.md).

- Shader packs (an ecosystem: anyone can make one; docs + gallery on mmdx.codingbot.kr `/<lang>/docs/shader-packs/`, sources
  in the website repo; direction + decisions for the native effect ecosystem vs MME: docs/effect_ecosystem.md): opt-in per-character replacements of the scene pass's material shading. A pack = `pack.json`
  (metadata, localized names, authors, license, tags, `apiVersion`, material class rules, <= 16 float params; `"requires": ["params.ext"]` = <= 128 typed params float / int / bool /
  color / vec3 in collapsible `"groups"`, one float4 slot each: surface b6 (`GpuModel` ring), effect b4 (`PackEffectPass`
  ring), PT / GI `gPackExtSlots` t3 space1 via `RtPtPackRecord::extSlotBase`; values `key#0..2` per component; UI
  `App::DrawShaderPackParameters`) + `surface.hlsl`
  implementing `PackShade` (contract: `shaders/pack_api.hlsli`, `kPackApiVersion`) + optional `preview.png|jpg` (AFTER) and
  `preview_before.png|jpg` (same frame without the pack; index.json `previewBefore`); with both, the manager's detail panes
  draw a draggable split (`App::DrawPackCompare`, Drag mode, uiprobe id `compare:<id>`; cards scrub on hover). Built-in in
  `shaders/packs/<id>`, installed in `<exe>/shader_packs/<id>`; template `shaders/pack_template`; `tools/pack_check`.
  Registry `render/ShaderPack.*` (status per pack, hot reload `PollChanges`, install / uninstall / template); online gallery
  `app/ShaderPackStore.*` (index.json, SHA-256 checked zips); manager screen `app/UiShaders.cpp` (Screen::Shaders, top tab
  "이펙트" - the ecosystem is "MMDX 이펙트": 표면 셰이더 / 화면 효과 / 월드 이펙트 / 룩, "팩" = the distribution unit; `--screen shaders|shaders-online`; per-tab type filter + sort `shaderType=` / `shaderSort=` ini, index.json
  `type` / `updated`), shared picker `app/UiShaderPack.cpp`. Networking / zip / version helpers live
  in `core/NetUtil.*` (shared with the updater).
  `GpuModel::SetShaderPack` writes class / head bone / params into `MaterialConstants`; `ScenePass::PackPsos` compiles
  mmd.hlsl's `PSPack` with DXC (FXC cannot `#include` a macro: `MMDX_PACK` = the quoted surface path) on first use and
  falls back to the default PSOs on errors (`[E]` + toast). `surface.hlsl` runs in the lit raster / RT camera view; PT and offline GI use the pack's
  `pt_surface.hlsl` when it has one (see below), else the default; unlit / wire / ortho views always use the default. A negative normal-target reflectivity (`nt.z < 0`) = "no AO" (composite). Choice is saved per
  character (`characterShader=` ini) / per studio model (`.mmdxproj` "shader"); `--shader-pack <id|none>` overrides a run.
  Per-material overrides (`ShaderChoice::materials`, material name -> PackClass 0..5 or -1 = default shading; ini
  `characterShaderMaterial=<cls>|<character id>|<material>` (name last: names may hold '|'), `.mmdxproj` "shader"."materials"): `GpuModel::SetShaderPack`
  writes the class, or `kPackClassOff` (0xFF) = that material takes the no-pack path everywhere (raster PSO / edge,
  RT, PT, offline GI; pack code never sees 0xFF). UI: `App::DrawMaterialShaderList` (studio inspector "재질" popup,
  play bar shader popup, library shader tab via `LoadCharacterModelOnly`).
  API v6 (`kPackApiVersion` 6; apiVersion 1..5 packs still load): `PackSurface` / `PtPackIn` carry the PMX additional
  UV1/UV2 (zero without them, feature macro `PACK_API_ADDUV` / `PT_PACK_API_ADDUV`), the raw sphere-slot (`_H`) and
  toon-slot (`_S`) textures are exposed (`PackHasSphereTex` / `PackSampleSphereUv`, `PackHasToonMap` / `PackSampleToonUv`,
  PT mirrors; a real sphere texture bound = `MAT_HAS_SPHERE_TEX`), and `PackEdge` sees the vertex's uv2 (`PackEdgeUv2`).
  Online-gallery-only `project_sekai_toon` ("프로젝트 세카이 툰", sources in the website repo `shader-packs/`, not bundled;
  `tools/pack_previews.py` has its shot): the Project Sekai MME look (hard terminator with the `_H` shadow bias, the `_S`
  shadow colour, the skin ramp, the uv1 face SDF and uv2 masks) from the model's own data only; `asset/MmeHints` follows the
  model's own `.emd` / `.fx` references (same-stem .emd, else the folder's only .emd; never folder / file-name guesses) to
  find its face SDF and set a per-model default pack texture folder. Packs declare the model-data traits they fit in an
  optional pack.json `"suggest"` block (`additionalUvsMin` / `toonMapMaterialsMin`; `ShaderPack::Suggests`), evaluated
  generically over `ModelTraits` (`ComputeModelTraits`: additional UV count + non-ramp UV-mapped toon-slot materials;
  `GpuModel::Traits()`), checked over the whole library by `tools/pack_suggest_test` (self test + scan). The app only
  SUGGESTS such a pack: one toast per (pack id, character id) when a character with no saved shader choice matches the
  first suggesting installed pack (remembered as `characterShaderSuggested` ini lines), a "추천" tag in the pack pickers,
  and the choice is never set by the app. Users fill their library their own way: nothing may depend on its layout or names.
  API v2 (apiVersion 1 packs still load): a pack may declare `"textures"` in pack.json (at most 16:
  `{ "file": "textures/x.png", "address": "wrap"|"clamp", "srgb": true }`, png/jpg/jpeg, paths inside the pack), uploaded
  once per pack (DEFAULT heap, `ScenePass::EnsurePackTextures`) and shared by every model using it; sampled with
  `PackSampleTex` / `PackSampleTexLevel` / `PackTexSize` / `PackTexCount` (pack_api.hlsli, a fixed 16-SRV table at
  `t0, space5`, bound as root param 12). sRGB textures use `_SRGB` SRVs and sample as LINEAR values (no SrgbToLinear in
  the pack); `"srgb": false` returns stored values (data maps). Missing textures sample white (`[W]` per load; the
  manager shows the count). Game textures can't be redistributed: each pack gets a user "texture folder" (shader manager
  screen, picker + clear, saved as `packTextureFolder=<id>|<path>` ini lines, registry `TextureFolder`); lookup order:
  user folder (same relative path, then the same file name, then a file ending in `_<declared name>`, case-insensitive,
  shortest wins) → pack folder → white. The folder is per character too (`ShaderChoice::textureFolder`: ini
  `characterShaderTextures=<folder>|<character id>`, `.mmdxproj` "shader"."textureFolder", the "텍스처 폴더" row under the
  pack's sliders); it wins over the pack-level folder, and ScenePass keeps one texture set per (pack id, folder).
  Class rules can match the material's diffuse texture path (`"texture": [...]`), not only its names: game texture
  sets follow the texture sheet (hoyo_toon_v2 picks hair maps for anything on the hair sheet). A class rule may carry
  `"alphaKey": <0..1>` (colour-key cut-out: cut out pixels whose texture red is below the value, an additive-key
  sprite such as an MME eye highlight; applies in every render path; the first rule of a class wins). A pack with all textures missing
  still compiles and renders. `PACK_HAS_EDGE` + `PackEdge` in surface.hlsl wire the pack into the edge pass (per-material
  outline colour + width scale; `PSEdgePack` / a `VSEdge` width-scale build from `PackPsos`, root param 12 bound there
  too); otherwise the edge pass is unchanged. PT and offline GI draw the same pack outlines: PT through `ScenePass::DrawPtEdges`
  ([renderer.md](renderer.md), "PT outlines"), offline GI through `offline_edge_pack.hlsl` (`VSEdgeOfflinePack` / `PSEdgeOfflinePack`, mmd.hlsl included with
  `MMDX_NO_SHADOW_PASS` because its `ShadowCB` is b2; one DXC PSO per pack in `OfflineRenderer::Impl::PreparePackEdges`). `PACK_WEAPON` = 5 joins the material classes; built-in `hoyo_toon_v2` (issue #2) = Genshin light maps / ramps / face SDF
  from a user texture folder, v1 fallback per missing map; `tools/pack_check` validates
  textures (format / count / size / total ≤ 32 MB / bad paths; missing files are warnings) and literal
  `PackSampleTex(N)` indices against the declared count.
  `pt_surface.hlsl` (docs/shader_pt_api.md, phases 1-3): optional `PackEvaluate(PtPackIn)` hook for offline GI (`CSRender`, `OfflineRenderer`) and real-time PT (`CSPathTrace`, `PathTracePass`) with pack textures supported (`PtPackSampleTex*`, `render/PackTextures.*`); packs without it leave PT/GI untouched; shared variant cache `render/PtPackVariants.*`. `PtPackIn` also carries `headPos`/`headScale`; `PtPackOut::terminator` = N.L edges of the ramp (hi <= lo: engine default), `shadowBias` = smoothed-normal offset, and every field must be assigned (`pack_check` warns). Online-gallery-only `nimble_toon` (sources in the website repo `shader-packs/`; Eternal Return MMD models) = soft cel look (low-contrast coloured shadows, lifted dark-material shadow floor, skull-sphere face normals, soft hair gloss, wide environment rim, tinted outlines via `PackEdge`); `surface.hlsl` (raster / RT) and `pt_surface.hlsl` (PT / GI) share `nimble_core.hlsli`. `PtPackOut::flatFace` alone decides the
  flat-face path for pack surfaces (a material without toon, `MAT_FLAT`, no longer drops the pack's terminator in PT / GI). Opt-in `PT_PACK_HAS_LIGHTING` / `PackEvaluateLighting` (API macro `PT_PACK_API_LIGHTING`) splits that: `flatIndirect` gathers indirect flat without dropping the pack's terminator, `sunShadow` (0..1) weights the traced sun visibility in the direct term / specular, and `lit` (0..1, -1 = unused) replaces the terminator / shadowBias; packs without it keep the old behaviour exactly.
  Online-gallery-only `starrail_face` = Star Rail: game light maps, warm / cool ramps
  read with the Unity row flip `1 - (2 id + 1) / 16`, body-type `*_FaceMap_00` SDF in A + nose line in B; the "weapon"
  class = a model's second sheet; test texture sets in `library/gamerip/StarRailTextures/_sets`; hoyo_toon_v2 stays Genshin-only.
  API v3 effect packs (docs/shader_effect_api.md): `"type": "effect"`, `"stage": "post" | "pre-bloom"`, `effect.hlsl` implements
  `PackEffect(PackEffectInput)` (contract `shaders/effect_api.hlsli`, host `shaders/effect.hlsl`, DXC `ps_6_0` with `MMDX_PACK`).
  The user's ordered stack is `RenderSettings::packEffects` (`EffectStackEntry`; `AppSettings::effectStack`, ini `effect=`,
  CLI `--effect id[,id]|none`). `PackEffectPass` (`PassEffect.cpp`) is registered twice (pre-bloom after DoF, post after Post), runs
  its share with ping-pong targets created only while an entry is enabled (zero effects = no targets, identical frame), skips
  unlit / wire / quad views, and ends with a CopyResource into `hdrFinal` / `ldr`. Pack textures use the v2 table (`PackFxSampleTex`,
  t0 space5), frame inputs are t0..t3 space6, params 16 root constants at b2. UI: `App::DrawEffectStackEditor` (shader manager detail
  of an effect pack + the play bar's effect button); surface pickers list surface packs only. Templates `shaders/pack_template`
  (surface) / `pack_template_effect`; online-gallery-only examples chromatic_aberration, film_grain, crt_scanlines, auto_luminous (not bundled; sources in the website
  repo). Studio projects don't store the stack yet (app-level setting). API v4 effect state (docs/shader_effect_api.md): pack.json `"state": {"floats": N}` (<= 16, apiVersion 4) gives each stack entry a 4x1 RGBA32F ping-pong slot (`PackEffectPass::stateSlots_`, key = stack index + pack id) updated by `PackEffectState` in a pre-pass before `PackEffect` (`PackState(i)`, `PackEffectInput::dt`); state packs use their own root signature (`t0, space7`), packs without state keep the v3 PSO / defines. dt / reset / advance come from `FrameView::effectDt / effectStateReset / effectStateAdvance` and `OfflineJobDesc::effectDt / still / effectReset` (GI stills run the state pass 64x). Offline GI runs the stack too (`job.effects`, `OfflineRenderer::Impl::Finish`):
  pre-bloom entries run on the lit HDR before the bloom (`CSLitCompose`, the bloom then reads the effect output), post entries on the sRGB
  result (`PackEffectPass::RunOffline`). Their depth / normal come from the offline G-buffer (depth from `offline_effect.hlsl`, the normal in view
  space like the real-time normal target), motion is zero.
  API v5 (docs/shader_effect_api.md): pack.json `"passes"` (<= 8 `{entry, scale}`; `PSPackPass` with `PACK_PASS_ENTRY`,
  RGBA16F targets pooled by size in `PackEffectPass::passPool_`, read as `PackPassSample(n, uv)` from a t0..t7 space8 table
  that exists only in packs with passes) and the focus helpers (`PackFocusZ` / `PackFocusAperture` / `PackDofAperture` /
  `PackCocPx`, gP1 = FrameView focus + the DoF settings). `"replaces": ["dof"]` (`EffectStackReplacesDof`) skips DofPass and
  the GI thin lens while that entry is enabled. One entry's draws = `PackEffectPass::RunEntry` (shared by RunStack /
  RunOffline). Gallery examples on it: lens_dirt, lens_reflection, lens_flare, bokeh_dof, screen_ao (and
  chromatic_aberration 2.0.0, still v3). MMD scenes rarely hold HDR lights (a lit window is ~0.4 linear): the lens packs
  pick "lights" by luminance x local contrast, not a plain threshold.
- World effects (docs/shader_world_api.md, contract `render/WorldTypes.h`): `"type": "world"` packs (`world.hlsl`, a
  pack.json `"world"` block: particles / fields / heightfield surfaces) drawn by `WorldPass` (`render/PassWorld.cpp`):
  deterministic fixed-step GPU simulation toward `WorldInstance::time` (re-simulation on seeks: persistent fields from 0 on
  their own k / rate grid, the rest over the rewind window; per-frame upload chunks, persistent field descriptors).
  The particle steps end on one global grid (k * `step`, no partial steps) and drawing is interpolated between the last
  two grid steps (`gParticleParams.x` = a, respawns / teleports drawn at their position), so high-fps playback is smooth;
  surfaces in the scene MSAA targets (raster / RT; host-lit with sun shadow from the cascades + `PackHemiAmbient`), particles
  after the composite into `lit` (`WorldParticlesPass`, soft depth fade; never in SSR / SSAO), PT / offline GI through the
  outline layer. Characters interact through a collider track (feet / toes / wrists, plus head / upper body / shoulders /
  lower body for packs that require `world.body`, 30 Hz, no physics; play mode builds
  it once per scene and again 0.5 s after a character size change: `WORLD colliders ready` log line; built for the user's worlds and for a stage's bundled world
  packs, `StageHasWorldPacks`; an offline render waits for it). The studio rebuilds it 0.5 s after the last motion / cast /
  placement edit. The track's `version` hashes its samples, and `PassWorld` re-simulates only when it changes: a
  hash of the inputs once missed the placement, and a moved character's footprints stayed behind. Play mode: `AppSettings::worldStack` (`--world id|none`, the 화면 효과
  panel's 월드 이펙트 section, manager "월드에 추가"); studio: outliner 월드 entities with placement + keyable params
  (`RowKind::WorldParam`, saved in .mmdxproj). Surfaces also get the scene's spots / points + their soft / hard shadow
  maps (shared `shaders/shadow_common.hlsli`). Capabilities in `"requires"` (apiVersion stays 6): `world.camera`
  (`"space": "camera"` particles simulated in a world-fixed tile, drawn in a box around `PackWrapCentre` = the camera
  shifted 0.4 box ahead; `"wrap"` or `"wrapParam"` + `"wrapScale"` = a range param sizes the box; never re-anchor
  particles to the camera), `world.anchor` (fields centred on the performers' mean foot xz), `world.ground` (a top-down
  2048^2 depth map of stage + prop models, back faces culled, read conservatively 3x3 by `PackGround[Height]`;
  `"extent": "camera"` surfaces = 3 nested LOD grids around the camera, `"ground": true` = height above the ground,
  clipped where there is none), `world.overlay` (premultiplied over the lit scene, negative slope bias, normal / velocity
  untouched; keep it ~2 cm above the ground; PT / offline GI draw it into the outline layer, which is composited by its
  alpha, so those PSOs accumulate coverage and the PT one writes velocity: `psoDrawLayerOverlay`; in
  offline GI its ambient is `world.hlsl` `OverlayTracedAmbient`: `icFinal` + sky SH x 32 rays, since the cache leaves
  first-hit sky and emitters out; `WorldPass::OfflineCache` passes the SRVs through `offlineParams.yzw`), `world.body` (body colliders: head r 0.9, upper body 2 / upper body r 1.2,
  left / right shoulder / arm r 0.7, lower body r 1.3, flag `kColliderBody = 8`; packs without it see only the old
  feet / hands colliders in the old order), `inputs.audio` (the `pack_inputs.hlsli` audio helpers incl.
  `PackAudioBeatCount`, from the scene constants; screen packs get the same through the pass constants gP1 / gP2;
  `NeedsAudioInputs` also counts world entries, stage packs and stage audio drivers), `world.lights` (the scene's sun + punctual direct lighting and shadows through
  `PackSunLight` / `PackPunctualLight` / `PackDirectDiffuse` / `PackDirectThin`: shadow maps in raster, one TLAS ray per
  light in RT / PT / offline GI; non-lights packs keep the old bindings and zero cost). Built-in `shaders/packs/snow` 2.0 ("눈"): snow in the camera box, cover on
  every upward ground surface, performer-anchored footprints, landing particles that thin out on trodden snow. No world
  gizmo / transform keys yet. Zero cost without worlds. `PackBillboardRight()` / `PackBillboardUp()` (no capability) = the camera axes particle quads
  are expanded along (`drawn pos + (uv - 0.5) * size * axes`, uv.y up).
- Stage-bundled packs (S6, docs/stage_format.md `packs`): a stage folder may bundle packs of three roles, registered by
  `RegisterStagePacks` (play-mode scene load, studio add / open) as `stage:<stage id>/<pack folder>` through
  `ShaderPackRegistry::RegisterStagePack` (`PackSource::Stage`, the installed `LoadPackFolder` parser, one `[W]` and the
  stage keeps loading on a broken pack). They never appear in the manager / pickers / gallery and are never hot
  reloaded (`Packs()` / `Scan()` stay installed-only; `Find()` sees both, `stagePacks_` is the separate list).
  `surface` = the first entry whose `materials` globs hit a part's materials (`ResolveStageSurfacePack` computes the
  `StageSurfacePack` once: pack id + `kMaterialPackOff` for every material it does not claim); every frame
  `ApplyStageSurfacePack` calls `GpuModel::SetShaderPack` with the entry's current params (a stage part takes surface
  packs only, `GpuModel::SetShaderPack` drops other types for `ModelRole::Stage`; `ShaderPack::ClassifyStage` = the
  pack's own class rules, else its FIRST rule's class, else Body, so unclaimed stage materials never fall back to a
  bare Body class). Raster, RT, PT and offline GI draw that pack: a part's record reaches
  `render/PtPackVariants.*` and `RayTracing.cpp` (`TakesPtPack` = a model with a pack id that has
  `pt_surface.hlsl`; characters and stage parts alike), so `PackEvaluate` shades a stage material exactly like a
  character's, and the pack owns the surface (the engine's ambient-only stage term is skipped; its head frame is zeros
  because a part has no head bone).
  `world` = `AppendStageWorldPacks` appends one `WorldInstance` per entry after the user's
  `worldStack` (play) / the project's world entities (studio) at its socket (the socket node bone's world matrix x the
  explicit offset, resolved after the parts are posed; uid = `kStageWorldUidBase` + the entry index, so nothing is an
  editable outliner entity). `screen` = a bundled `"type": "screen"` pack: `StageScreens` renders it into the screen's
  own RGBA8 render-target texture with a fullscreen PSO (DXC `ps_6_0`, host `shaders/stage_screen.hlsl`, contract
  `shaders/screen_api.hlsli` / docs/shader_screen_api.md: `float4 PackScreen(PackScreenInput)` with uv, size, the song /
  timeline seconds, the pack params as 16 root constants at b2 and the v2 texture table) once per frame before the scene
  passes, so PT / offline GI / camera feeds read this frame's content and an offline render is exact. A screen is driven
  by either `screens[].source == "program"` (`file` = the pack folder) or a `packs[]` entry with `role: "screen"` +
  `screen` = its id (the `packs[]` entry wins; both go through `ResolveStageScreens`, which also replays
  `packs.<index>.params.<key>` targets into `ScreenView::params`). `params` of a manifest entry are the initial values;
  `packs.<index>.params.<key>` binding targets override them per frame for all three roles. Zero cost without entries:
  no registry entries, no PSOs, no render targets, identical frames. Fixture: `tools/stagegen/stagegen.py --only
  pack_test` (one pack of each role; the surface pack's `surface.hlsl` and `pt_surface.hlsl` draw the same tint in
  raster / RT and PT / offline GI; `tools/stage_check` + `pack_check --compile` pass on it).
