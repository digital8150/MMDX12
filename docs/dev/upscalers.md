# Render path flags, upscalers and DLSS

`--render`, DLSS SR / RR / Frame Generation. Index: [CLAUDE.md](../../CLAUDE.md).

- Render path / upscaler from the CLI: `--render raster|rt|pt`, `--rtao-rays <n>` (1..64), `--rtgi off|low|medium|high` (traced GI of the rt path, RT videos too: any level = on), `--studio-renderer raster|rt|pt|gi` (studio viewport: lit single view), `--upscaler none|dlss|fsr|xess`, `--upscale-quality native|quality|balanced|performance|ultra`,
  `--dlss-model auto|cnn|transformer|transformer2`, `--dlss-rr 0|1` (DLSS Ray Reconstruction on the RayTraced / PathTraced
  paths with DLSS; it replaces the RT AO / reflection filtering and the PT denoiser, and runs instead of TAA),
  `--offline-dlss off|dlaa|rr`: real-time RT / PT **video** renders only (`VideoRenderConfig::dlss`, dialog section
  "노이즈 제거", ini `videoDlss`): `dlaa` = DLSS native AA over the built-in denoiser, `rr` = Ray Reconstruction at the video
  size (one pass per frame instead of `ptSteadyPasses`, so ~2.7x faster than the built-in denoiser at 1080p "고품질" on the
  test scene; the first frame and the frame after a camera cut run `kVideoRrWarmupPasses` so the reset RR history
  converges; RT + DLSS runs the same jump-cut test as PT, built-in RT does not). `App::EffectiveVideoDlss` drops it to 0 for raster / GI, transparent export, or no DLSS / RR. DLAA / RR run
  `UpscalePass` in every pass of a frame (RR: the warm-up passes accumulate in its history, `cameraCut` is false after pass 1).
  `--frame-gen off|2|3|4` (DLSS Frame Generation; 3x / 4x need RTX 50). `--upscaler`, `--upscale-quality` and
  `--frame-gen` also set the studio viewport's own choices for the run (quality -> 100 / 67 / 50 %).
  DLSS is raw NGX 310.9.16 (no Streamline): SR + RR in `render/UpscalerDlss.cpp` (model = render preset hint: CNN E,
  transformer K, transformer 2nd gen M / L for Ultra Performance), FG in `render/DlssFrameGen.*`, one shared NGX init
  (`render/NgxShared.*`). RR guides: PT writes them from the tracer; RT draws them in `ScenePass::DrawGuides`
  (`PSGuides`) only while RR runs. The two albedo guides alpha-blend by coverage (translucent face overlays written opaque
  became the face albedo: dark "panda eyes"); the normal guide stays opaque (w = RR's packed roughness).
  FG: hudless = the scene before ImGui, back buffer after; `Dx12Context::EndFrameFrameGen` presents generated frame(s)
  then the held real frame. Play scenes and the studio while it plays (`studioFrameGen`; the frames
  cover the viewport only: `FrameGenRegion` crops the inputs, `FrameGenWindowPart` puts the outputs into the window): off in the lobby, offline renders, benchmarks, headless and
  `--capture` runs. DLSS 5 (neural rendering) has no public SDK yet (2026-10).
