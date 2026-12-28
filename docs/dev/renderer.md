# Renderer core

Passes, GpuModel, ray tracing, resolution, device loss, offline GI renderer. Index: [CLAUDE.md](../../CLAUDE.md).

- `render`: `Dx12Context` (device, frames, descriptors, `UploadBatch`, PNG capture) and `Renderer`.
  - The renderer runs an ordered `IRenderPass` list (see `Passes.h`): Shadow → Scene → Resolve → PathTrace → SSAO → SSR → Composite → Volumetric → TAA → Upscale → DoF → Bloom → Post → Backdrop → Present. `PassContext::path` decides which passes work (RayTraced: ray-query sun shadows in the scene PS, RTAO, RT reflections; PathTraced: compute path tracer + temporal/à-trous denoiser writing the G-buffer). Passes own their targets via `OnResize`; inputs are bound through per-frame `TransientDescriptors`.
    PT outlines: in PT mode `ScenePass::DrawPtEdges` rasterises a depth pre-pass (`PSDepthAlpha`) + the edges (default or the
    pack's) into the cleared MSAA scene targets with the tracer's jittered camera (`RenderTargets::ptEdges`), and
    `PathTracePass` composites that layer over the denoised colour (`pt_edge.hlsl`, outline velocity where it covers), as the
    offline GI renderer composites its outline layer.
    Offline video with the real-time PT renderer (`RenderSettings::ptAccumAlbedo`, `FrameView::ptFirstPass/ptStaticPass/ptPassIndex`,
    `RecordRealtimeVideoFrame`): the temporal pass only averages demodulated light (`light = radiance / albedo of sample 0`), so a
    primary hit that flips between passes (stochastic transparency: hair over skin, glass) or sits on a silhouette showed one pass's
    albedo (binary dither, stair steps) however many passes ran. Now `CSTemporalAlbedo` also accumulates the radiance R = light x albedo
    with the light's weights and hands the remodulation `R_acc / L_acc` (averaging the albedo itself is biased: light is correlated with
    it), later passes of one video frame accumulate in place (no depth / normal rejection), and the outline layer is averaged per frame
    (`edgeAcc_`). Per-quality history limits / carry live in `kVideoRealtimeQualities`. Real-time PT does not use any of it (TAA does).
    Measure pass effects with a seed pair (same settings, different `pc.frame` seed) on a static region; a "converged" reference
    carries bias. Scratch runs must not copy the user's `mmdx12.ini` (its effect stack changes brightness per pass).
    Pass implementations live in `Passes.cpp` and `Pass*.cpp` (shared helpers in `PassCommon.h`). Volumetric and the FFT bloom are `ComputePipeline` (cs_6_5) and silently disable themselves without DXR-class hardware.
  - `GpuModel` keeps a 3-frame ring of bone/morph buffers so the previous pose (motion vectors) stays valid.
  - Per-model GPU caches key by `GpuModel::Uid()` (process-unique), never the pointer: a freed model's address is
    reused by the next scene's model (stale MME SRV tables = GPU page fault / TDR). A model leaving the drawn set
    (menu / loading frames included) gets `Renderer::ForgetModel(uid)`. A cached descriptor of a recreatable texture
    needs a generation (e.g. `SetObjectShadowMap(tex, gen)`), not a pointer compare.
  - Device loss: `Dx12Context::DeviceLost()` (Present / ResizeBuffers / GetDeviceRemovedReason); DRED is on, the first
    detection logs the reason + breadcrumbs + page-fault allocation names; the app shows a message box and quits.
  - Never leave a `RayQuery` loop early (`return` / `break` inside `while (q.Proceed())`): on AMD (Radeon iGPU, driver
    32.0.21045) `return 0` in `TraceShadowRayTinted` removed the device (0x887A0006, page fault at an unowned address) on
    the first RT frames of every stage; NVIDIA ran it. The result of a shader change there needs a run on AMD
    (`MMDX12_ADAPTER=AMD`): the same test moved to just behind the loop hung as well.
  - `GpuModel` handles GPU skinning. `RtScene` (RayTracing.h) skins every model into world-space `RtVertex` buffers with a compute shader and builds BLAS (characters every frame, stages once) + TLAS; shaders read geometry bindlessly (`rt_common.hlsli`, `RtGeometry` table, unbounded tables over the whole SRV heap, root signature 1.0 so descriptors stay volatile).
  - Render resolution (`targets.width/height`) vs output resolution (`outWidth/outHeight`): the upscaler (DLSS/FSR/XeSS behind `IUpscaler`) runs after TAA/composite; bloom, post, backdrop and present work at output size. Jitter uses the FSR convention (`jitterPx`), motion vectors are uv(cur) − uv(prev) so SDK MV scale is −renderSize.
- `OfflineRenderer` (render/OfflineRenderer.h) is independent of `RenderSettings`: `Renderer::BeginOffline` builds the TLAS,
  then `Renderer::RenderOffline` replaces `Render` each frame (GPU-time-budgeted iterations, preview present) until Done.
  Motion blur: each iteration re-skins the character at its shutter time (`RtScene::Build(..., time)`) from the models'
  previous ring entry (the shutter-open pose; for videos the App re-uploads the previous video frame's pose there) and
  interpolates the camera (`SceneConstants::prevInvView`, offline_common.hlsli).
  GI: the prepass builds a screen-space irradiance cache (6 adaptive levels, 512 gather paths per sample, smoothed);
  `CSRender` takes indirect diffuse at camera hits from it via `IcLookup` (projects the hit into the frame camera,
  so lens/shutter samples work) and falls back to brute force where it has no matching surface.
  Measured (2026-10-23, 1080p): the cache is NOT the bottleneck (brute force `--offline-prepass 0` = +43 % time, same
  image). `CSPrepassLevel` runs one 32-lane group per cache sample (the gather paths split over the lanes); video frames
  skip the cache-lit dot display (`job.still` only). The sampling tail dispatches only the 8x8 tiles still sampling
  (`CSActiveTiles` -> tile list u7 / t5, count in its last row) once <= half the pixels are active. Stop rule
  (`StatsConverged` / `NeighbourSampling`): a pixel stops on its own statistics (minSamples, standard error under the
  threshold) only while the pixels within `kStopRadius` = 2 pass theirs too (CSRender probes 4 random ones per
  dispatch, the tile list tests the whole ring), so the active set can grow a little (the tile dispatch bound has
  slack). A safeguard against a pixel that drew none of a region's rare samples: on arena_round it measured within
  noise (3.80 % -> 3.68 %, same render time); the speckle there was the light pick (docs/dev/lighting.md). When
  judging noise, difference two renders: a high-pass of one image mostly measures texture and edges. Each image logs one
  `OFFLINE TIMING` line (wall / GPU per phase, time at 256..max spp). Studio viewport "GI 미리보기" (`--studio-renderer gi`,
  transport bar dropdown, `App::RecordStudioGiViewport`) runs the same renderer at the viewport size: restart key =
  camera, time, history / project version, light, job settings, pose hash; half resolution on changes, full after 0.3 s.
  Note `--autoplay` and `--seek` are consumed after loading (App.cpp), so CLI triggers must not depend on them.

## RTGI (real-time traced GI, RayTraced path)
`RtgiPass` (`src/render/PassRtgi.cpp`, `shaders/rtgi.hlsl`, `shaders/rtgi_denoise.hlsl`), on when `RenderSettings::rtgiPaths`
> 0 (setting `rtgi`: 1 / 2 / 4 paths per half-res pixel; RT videos `VideoRenderConfig::rtgi` with
`kVideoRealtimeQualities[].rtgiPaths`). Off = the frame is what it was before the feature.
- It runs BEFORE the scene pass and finds its own primary surfaces with an unjittered ray (through glass, and on through
  up to 3 mirrors), so the scene PS reads a finished result (`SceneConstants::rtgiParams`, `gRtgi`: x = result SRV or -1,
  y = normal SRV, zw = size). Result = mean incoming radiance (irradiance / PI), a = view z.
- Paths: cosine directions, 2 bounces with the light samples of pathtrace.hlsl (sun + one reservoir-picked punctual light,
  emissive table, sky), then last frame's result where the vertex is on screen (`LastFrameGi`) = the further bounces.
- Denoiser: a slow and a fast history; `CSSettle` pulls the slow one into the range the fast one spans, so a changing stage
  light is followed within a few frames; 5 a-trous steps. A frame without history traces `rtgiCutPaths` instead and seeds
  the history length with it. Noise is keyed to the temporal index (Team Render segments repeat it; preroll 32).
- A mirror pixel holds the light of the surface SEEN IN the mirror; the denoiser gets that surface's mirror image (position,
  normal, motion). `CSReflectMirror` reads it back (`MirrorGi`); the half-res reflections use the screen's value at the hit or
  the reflecting pixel's own (`GiAtHit`).
- Composition in mmd.hlsl (`RT_SHADOWS` only): `GiBegin` upsamples; `AmbientFill` replaces the sky / ground fill (characters x
  `kGiToon`, offline GI's `kToonIndirect`); stage surfaces switch from the MMD shading to the path tracer's direct light
  (`GiStageDirect`, `StagePunctualSoft`, one GGX highlight). SSAO / RTAO are skipped (the traced light has its occlusion).
  Shader packs get it through `Hemisphere(n)`; world packs keep `PackHemiAmbient`.
- Direct light on PBR records in PT and offline GI: a record's lobes carry their own energy, `pSpec` only picks the
  continuation. Light samples therefore add the full diffuse x AO and the full GGX lobe (`directDiffuse`, `DirectDiffuse`);
  only plain surfaces split by (1 - pSpec) / pSpec. `PbrSpecularGGX` does not contain N.L.
- `MMDX12_PASS_TIMES=<n>` logs the GPU time of every pass each n frames (`PASS TIMES ms total=...`, `PassTimer.h`).
- Cost (RTX 3060 Laptop, 1600x900, GPU ms of the RTGI pass at low / medium / high): glass garden prototype 5.8 / 10.5 / 19.1;
  medium: closed test room 4.8, mirror_room 6.5, arena_round 11.4 (SSAO, about 1.2-1.4 ms, is saved).
