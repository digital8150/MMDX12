# Running and verifying from the CLI

Read "Running MMDX12.exe from the CLI" before every launch. Index: [CLAUDE.md](../../CLAUDE.md).

- Visual verification without a human: render a frame headlessly, then Read the PNG. First read "Running MMDX12.exe from the CLI" below.
  - Play scene: `MMDX12.exe --character <s> --stage <s|none> --song <s> --autoplay --seek <sec> --frames N --capture out.png`
    Unit formation: `--formation <spec>` (one entry per part in part order, each a character name substring or `-` for empty; optional `*` suffix marks the center; skips the modal).
  - Menu screens: `--screen select|bench --frames N --capture ui.png`
  - Offline GI still/video: `--autoplay --seek <sec> --offline-still out.png` (or `--offline-video out.mp4 --offline-range a b`);
    add `--offline-size 960 540 --offline-spp 256` for quick checks. The app quits by itself when done.
    Video format: `--offline-fps 30 --offline-bitrate 20 --offline-quality 0..3` (default: the saved lobby dialog settings, `AppSettings::video`).
    Lobby path (select screen -> load -> render -> back to select): `--character c --song s --screen video --offline-video out.mp4 --offline-range a b`.
    `--screen video` alone opens the lobby's render dialog for a capture.
    Video DLSS (real-time RT / PT): `--offline-dlss off|dlaa|rr` (see upscalers.md).
    Video renderer: `--offline-renderer raster|rt|pt|gi` (the real-time ones render frame by frame at the video size via `Renderer::Render` +
    `ReadFinalImage`; PT accumulates several passes per frame). Video frames are pipelined: the real-time renderers
    queue each frame's final image into a 3-slot readback ring inside the frame's command list
    (`Renderer::QueueFinalReadback` / `PollFinalReadback`, one fence value per slot; a full ring falls back to the
    blocking `ReadFinalImage`), and `AsyncVideoSink` (app/VideoEncoder.h) encodes on a worker thread (queue of 4 =
    back-pressure; the alpha PNG sequence too). The window shows the exact encoded image every 5th frame
    (`Renderer::SetOfflinePreviewImage`, "미리보기 · 프레임 N / M"), not the live viewport. The render dialog measures its time estimate by itself: a headless sample render behind the UI (`--screen video` shows it; log `VIDEO PROBE`,
    results in `videoProbe=` ini lines). `--offline-probe` runs the same measurement from a play scene.
    The dialog's effects are `VideoRenderConfig` (bloom, convolution bloom, volumetric, DoF for every renderer: GI's thin lens
    follows `OfflineJobDesc::dof` / `dofAperture`, the render benchmark keeps the defaults); stills use the effects chosen at
    scene entry (`AppSettings`). In the studio the render dialog has no effect switches: studio videos and stills take the
    studio effects panel's settings (`ActiveVideoConfig` copies them; the real-time video path keeps the panel's shadows / SSAO / SSR
    instead of forcing them on). Check `build_dev` builds when `build/` is locked by a running render.
  - Studio: `--character <s> [--stage <s>] [--song <s>] --screen studio --seek <sec> --frames N --capture out.png`.
    `--screen studio` without `--character` opens a new empty project; `--project <file.mmdxproj>` opens a project.
    Studio render (quits when done): `--project p.mmdxproj --offline-video out.mp4 [--offline-range a b]` (timeline
    seconds; default: the timeline range, else the whole project; motion camera; project audio + offset) or
    `--offline-still out.png [--seek s]` (GI, the view the viewport shows). `--offline-renderer/-size/-fps/-spp` apply.
  - High-DPI captures: `--ui-scale 1.5` replaces the monitor's DPI scale (1080p window + 1.5 = a 150 % laptop screen).
  - `--frames N` counts frames only inside a scene or with `--screen`; a run with neither never quits.
  - Benchmark: `--benchmark dx12-raster-fhd --bench-frames 600 --frames 100000` (result goes to `build/bin/mmdx12.log` as a `BENCHMARK` line)
  - GI render benchmark: `--benchmark dx12-gi-render` (quits by itself; ~41 s). Quick check: add `--bench-spp 64 --offline-size 960 540`.
    Add `--frames 100000 --capture out.png` to capture the result screen.
  - Each run opens a visible window: never launch app runs in parallel or in batches without telling the user.
- The play bar auto-hides while playing with no mouse movement, so captures usually don't show it.

## Running MMDX12.exe from the CLI (read this before EVERY launch)
Agents keep misusing the CLI and then blaming the app. These rules are verified (2026-10-12); follow them literally.
- **No `--autoplay` = no scene.** `--character/--song` only preselect cards in the lobby. Without `--autoplay` (or when
  either name does not resolve) the app sits in the lobby, and `--frames` never counts there (it counts only inside a
  scene or with `--screen`), so the run never quits. Every scene capture needs `--character <s> --song <s> --autoplay`.
- **Always wrap a run in a timeout and read `<build>/bin/mmdx12.log` afterwards** (overwritten every run;
  `mmdx12.previous.log` keeps the one before); `tools/run_capture.py` does both for you (it is the only way to launch).
  Scene reached = `motion bound` + `STARTUP first frame` lines; neither =
  it never left the lobby (bad `--character/--song`, multi-part song without `--formation`, or a cold library scan in a
  fresh build dir: the first run of a build dir rescans the library, ~25 s). Grep `[E]`/`[W]` after every capture;
  unknown arguments are only a `[W] unknown command line argument` line, never an error.
- **Never delete `<build>/bin/cache/library_result.json`** to force a rescan (a worker did, 2026-10-27, and every
  capture was then refused). A scan cancelled by the app quitting is never saved, so a short `--frames` run cannot
  rebuild it: run `python tools/run_capture.py --timeout 300 -- --screen select --frames 30000` once, which also
  picks up new `<exe>/stages` folders.
- **Name matching** = case-insensitive substring of the library id (the relative path, e.g.
  `model/Sekai Model Pack v4/LeoNeed/Ichika/01_9001.pmx`) or the display name; the FIRST match wins, so use a
  distinctive fragment (`01_9001`, `LeoNeed/Ichika`). `--stage none` = no stage. Songs with >= 2 dance parts open the
  formation modal (except in the studio, which loads its own models): pass `--formation` (see below) or pick a
  one-part song. Ids: `build/bin/cache/library_result.json`.
- **Same frame across runs (A/B comparisons): `--seek <sec> --paused --no-physics`.**
  `--seek` alone keeps playing: the capture happens `--frames` frames later in wall-clock time, so two identical runs
  differ (measured: 113k of 518k pixels). `--paused` holds the scene at the seek time (residual 1.2k px = physics
  settling); adding `--no-physics` makes depth, velocity and the lit scene match between runs, but not always the final
  image: the half-res SSR / SSAO passes fall into two states per run (neon_plaza: 15.5k px, max 25 levels, sparse X marks
  in the floor reflection, cause not found; spot pick, camera, bones, constants, bytecode, frame index and uv all ruled
  out, 2026-11-07), so diff against both states before calling a difference real. Use `--frames 60` or more so TAA
  converges. `--seek`, `--autoplay` and `--paused` are one-shot: consumed when the scene loads.
- **Settings come from `<build dir>/bin/mmdx12.ini`, one per build dir**, and they differ (window size, lighting preset,
  DoF, effect stack, shader packs per character). An A/B between two build dirs must either copy the same ini into both
  (back it up and restore it) or pin everything on the command line: `--width W --height H --render raster|rt|pt
  --upscaler none --lighting <n> --dof 0|1 --effect none --shader-pack none|<id>` (+ `--camera tx,ty,tz,yawDeg,pitchDeg,dist`
  for a fixed free camera; it implies `--free-camera`). A HEAD baseline = `git stash`, build another dir, `git stash pop`.
- **One window at a time.** Every run opens a visible window: never launch runs in parallel, tell the user before a
  batch. A running exe locks its build dir (`LNK1168`): when a worker is building in `build/`, run another build dir.
- **Agents and workers launch the app ONLY through `tools/run_capture.py`** (never `MMDX12.exe` directly, never
  `timeout ...`): it refuses argument lists that cannot reach a scene or cannot quit by themselves (one window at a
  time, a real `--character/--song/--stage` from `<exe dir>/cache/library_result.json`, `--formation` for multi-part
  songs, a quit condition), defaults `--width 1600 --height 900`, kills the process tree on a missing `STARTUP first
  frame` / `motion bound` / an unknown-argument line / `--timeout`, and prints the exit reason, elapsed time, the
  `[E]`/`[W]` lines and the capture path + size. Exit 0 = quit by itself, target reached, capture present; 2 = refused.
  `python tools/run_capture.py --selftest` checks the pre-flight logic without launching.
  - Play capture: `python tools/run_capture.py --character 01_9001 --stage none --song Evergreen --autoplay --seek 20 --paused --no-physics --frames 60 --effect none --shader-pack none --capture out.png`
  - Studio ui-script capture (scripts use absolute pixel coordinates: pin the window size the script was authored for,
    e.g. 1920 x 1080 overrides the 1600 x 900 default):
    `python tools/run_capture.py --exe build_dev/bin/MMDX12.exe --character 01_9001 --screen studio --width 1920 --height 1080 --ui-script captures/studio/m2_a.txt --frames 120 --capture captures/out.png`
  - Wrapper options go before the app's own arguments (`--exe`, `--timeout`, `--first-frame-timeout`,
    `--allow-gui` for a deliberate interactive run, `--allow-library`); `--` is optional.
- Canonical A/B capture (run once per build, then diff the PNGs):
  `python tools/run_capture.py --exe <build>/bin/MMDX12.exe --character 01_9001 --stage none --song Evergreen --autoplay --seek 20 --paused --no-physics --frames 60 --effect none --shader-pack none --capture out.png`

## Noise debug views
Three diagnostic switches (never persisted to `mmdx12.ini`) expose render-noise views in the path tracer and offline GI renderer:
- `--pt-debug <none|raw|history|nan>`: selects what `PathTracePass` writes into the colour target — `raw` shows this frame's noisy radiance (`light x albedo`) with no temporal or a-trous filtering; `history` shows temporal history length as a heat map (blue = restarted, red = `ptHistoryMax`); `nan` shows the denoised image dimmed to grey with magenta where a channel is NaN, infinite, or negative. These views show the built-in denoiser's buffers, so while one is on the path tracer bypasses DLSS Ray Reconstruction (`--dlss-rr 1`) and denoises with the built-in filter.
- `--offline-debug <none|raw|samples|error|albedo|normal>`: selects the offline GI debug view written by `CSFinalize` (every view except `raw` skips bloom, outlines, vignette, and the effect stack) — `raw` outputs the accumulated radiance without `CSDenoise` through the normal bloom and grading; `samples` shows the samples each pixel took as a heat map (blue = `minSamples`, red = `maxSamples`); `error` shows each pixel's standard error over the job's threshold (blue = 0, green = at the threshold, red = 4x); `albedo` shows the mean primary albedo the denoiser demodulates with; `normal` shows the world-space guide normal of sample 0 (`* 0.5 + 0.5`; black = no guide / sky).
- `--light-debug <all|sun,punctual,emissive,sky>`: names the light classes that stay on in the path tracer and offline GI renderer (comma-separated, no spaces; `all` keeps everything on). Switched-off classes no longer light surfaces or the participating medium (next-event estimation and bounce hits), while directly visible emitters such as LED walls and the sky remain visible.
- Heat-map captures (`--pt-debug history`, `--offline-debug samples`, `--offline-debug error`) should add `--effect none --bloom-intensity 0 --dof 0` so the post chain does not recolour them.
