# Build details

Build system, header dependencies, shader compilation, startup, SDKs, debugging. Index: [CLAUDE.md](../../CLAUDE.md).

- `build.cmd [dir] [--target X]` sets up the VS 18 environment and builds with CMake + Ninja (RelWithDebInfo).
  The default dir is `build`; the output is `build\bin\MMDX12.exe`. CMake and Ninja come from pip (`%USERPROFILE%\miniconda3\Scripts`).
  From bash: `cmd //c "F:\\repos\\MMDX12\\build.cmd build"` (the drive letter changed F: -> D: -> F: on 2026-10-23; a build dir configured
  on the old path fails with "CMakeCache.txt directory ... is different": delete its CMakeCache.txt + CMakeFiles).
- The source lists are globbed (`CONFIGURE_DEPENDS`). If a new `.cpp` is not picked up, delete the build dir.
- Header dependencies come from cl's localized `/showIncludes` prefix stored at configure time; a dir configured from a
  UTF-8 console stored it in the wrong code page (no deps: header edits rebuilt nothing, stale-layout crashes).
  build.cmd detects that and reconfigures once.
- Shaders are compiled at runtime from `build/bin/shaders` (the `copy_shaders` target keeps them in sync).
  Raster shaders use FXC (`*_5_1`), except the lit / floor scene PSOs (mmd.hlsl VSMain/PSMain, VSFloor/PSFloor): DXC
  `*_6_0` on SM 6.0 devices because FXC needs ~5.5 min for PSMain since the PBR branch (FXC stays their fallback; a PSO
  never mixes DXBC and DXIL). Slow cold compiles (> 1 s) log a `shader compile` line. Ray-query shaders use DXC (`*_6_5`, `-HV 2018` because common.hlsli uses vector ternaries that HLSL 2021 rejects). `dxcompiler.dll`/`dxil.dll` are copied from the Windows SDK.
- Startup: `Renderer::Initialize` creates the passes' pipelines on one thread per logical processor, at most one per
  pass (one DXC compiler per thread, `DescriptorHeap` Allocate / Free locked; `STARTUP renderer passes` log line), and
  leaves the offline GI renderer to a background thread (`STARTUP offline renderer (background)`). `OfflineSupported`
  counts it as available meanwhile, `OfflineReady` says it is done: a pending GI job and the studio's GI viewport wait
  for that, `BeginOffline` and `Shutdown` block on it (`EnsureOffline`). Re-creating the pipelines for another MSAA
  count (`Render`) stays serial: a pass may then release resources through the context (`WaitForGpu`, `DeferRelease`).
- Upscaler runtime DLLs are git-ignored: run `tools/fetch_sdks.ps1` once (DLSS 310.9.16, XeSS 3.0.2, FidelityFX 2.3.0), then rebuild. Missing DLLs only disable that upscaler. The script checks their SHA-256 (a new SDK version updates its list).
- No debugger is installed (no cdb). For crashes, use the dbghelp `CrashFilter` in `tools/render_smoke.cpp`.
- `rpc.h` not found / `LNK1104 mfplat.lib` from bash: the shell exported a variable named `CD`. It overrides cmd's `%CD%`
  and `VsDevCmd.bat` then finds no Windows SDK. Unset it; nothing is wrong with the SDK.
