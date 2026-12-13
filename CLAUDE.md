# CLAUDE.md

MMDX12: a Windows Direct3D 12 MikuMikuDance client (C++20). See README.md for features and CLI.

## How to use this file (lazy loading)
This file is loaded into every session, so it is only an index plus the rules that apply to any task. The detail lives
in `docs/dev/` and is read **only when the task touches that area**:
- Before working in an area, read its file from the table below (`Grep` it for the symbol first when you only need one
  fact). Do not read files whose area the task does not touch.
- New notes go into the topic file, not here. This file changes only for a new row / keyword or a rule that every task
  needs. Never pull a topic file in with an `@` import: that loads it into every session again.
- `progress.md` is the session log (newest entry at the END, hundreds of KB: never read it whole). Read it only when
  continuing earlier work: `grep -n "^## " progress.md | tail -3`, then read from that line.

## Index
| When the task touches | Read |
|---|---|
| Running `MMDX12.exe`: captures, A/B comparisons, benchmarks, offline renders from the CLI | [docs/dev/cli.md](docs/dev/cli.md) |
| `--ui-script` commands (scripted UI input, `studio*` script commands) | [docs/dev/ui-script.md](docs/dev/ui-script.md) |
| Test / probe programs and helper scripts in `tools/` | [docs/dev/tools.md](docs/dev/tools.md) |
| Build failures, header deps, shader compilation (FXC / DXC), startup, SDK DLLs, crash debugging | [docs/dev/build.md](docs/dev/build.md) |
| Releases, nightly, updater, feed signing, `.github/workflows` | [docs/dev/release.md](docs/dev/release.md) |
| `--render`, upscalers, DLSS SR / Ray Reconstruction / Frame Generation | [docs/dev/upscalers.md](docs/dev/upscalers.md) |
| PBR material data, `stage.json`, stage gallery, stage screens, mirrors, stage draw cost, gobos | [docs/dev/stages.md](docs/dev/stages.md) |
| `src/render` core: passes, `GpuModel`, `RtScene`, path tracer, offline GI, resolution, device loss | [docs/dev/renderer.md](docs/dev/renderer.md) |
| Punctual lights, shadows, clustering, emissive NEE, volumetrics / fog, sky, clouds, AutoLuminous, bloom, LUTs | [docs/dev/lighting.md](docs/dev/lighting.md) |
| `src/core`, `src/asset`, `src/anim`: library scan, loaders, DDS, model import, motion, physics | [docs/dev/assets-anim.md](docs/dev/assets-anim.md) |
| `src/studio`, `app/UiStudio*`: timeline, pose editing, cameras, focus, projects, VMD / PMM | [docs/dev/studio.md](docs/dev/studio.md) |
| Shader / effect / world / screen packs, `pack.json`, pack APIs, stage-bundled packs | [docs/dev/shader-packs.md](docs/dev/shader-packs.md) |
| MME (`.fx`), Ray-MMD controllers, the global MME switches | [docs/dev/mme.md](docs/dev/mme.md) |
| `src/app` screens, theme, audio, MCP tools (`McpTools.h`, `AppMcp*`), UI widget ids | [docs/dev/app.md](docs/dev/app.md) |
| Team Render: distributed segment renders, team server (`server/team-render`), physics tracks, `--team-segment` | [docs/dev/team-render.md](docs/dev/team-render.md) |
| Any new screen or UI text (Korean copy, tone, what to show / cut, terms) | [docs/dev/ui-copy.md](docs/dev/ui-copy.md) |

User-facing specs (public contracts) are next to them: `docs/stage_format.md`, `docs/shader_*_api.md`, `docs/mcp.md`,
`docs/mme/`. UI design tokens: `DESIGN.md`.

## Build
- `build.cmd [dir] [--target X]` sets up the VS 18 environment and builds with CMake + Ninja (RelWithDebInfo). The
  default dir is `build`; the output is `build\bin\MMDX12.exe`. CMake and Ninja come from pip.
  From bash: `cmd //c "<repo>\\build.cmd build"`. After the repo moved, delete the dir's `CMakeCache.txt` + `CMakeFiles`.
- Source lists are globbed (`CONFIGURE_DEPENDS`). If a new `.cpp` is not picked up, delete the build dir.
- Shaders compile at runtime from `build/bin/shaders`; their errors appear only in `build/bin/mmdx12.log`.
- Check in `build_dev` when `build/` is locked by a running render.

## Launching the app (hard rules; read docs/dev/cli.md before the first launch)
- Agents and workers launch `MMDX12.exe` only through `tools/run_capture.py`.
- A scene capture needs `--character <s> --song <s> --autoplay`; without `--autoplay` the app waits in the lobby.
- Every run opens a visible window: one at a time, and tell the user before a batch.
- Never delete `<build>/bin/cache/library_result.json`.
- Grep `[E]` / `[W]` in `<build>/bin/mmdx12.log` after every run.

## Conventions / pitfalls
- Headers are the module contracts. Keep `App.h`, `Renderer.h` etc. authoritative when extending.
- Coordinates: native MMD space (left-handed, +Y up), which equals D3D. Never flip axes.
- Math is DirectXMath row-vector (`v * M`). HLSL uses `pack_matrix(row_major)` + `mul(v, M)`.
  - FXC ignores `pack_matrix` for StructuredBuffer elements. Wrap the type in a struct with `row_major` (see `BoneMatrix` in mmd.hlsl).
- Quaternions: `XMQuaternionMultiply(a, b)` means "a, then b" (it equals glm `b * a`).
- VMD interpolation byte layouts are documented in `src/asset/VmdMotion.h`.
  Some camera VMDs use distance 0 (the target is the eye position). `CameraMotion::ToView` handles this.
- Per-frame GPU buffers must live in the UPLOAD heap and stay persistently mapped. `UploadBatch` is for DEFAULT-heap static data only.
- `asset/ModelImport.h` and `render/GpuModel.h` both declare `mmdx::ModelRole`: never include both in one .cpp.
- UI text is Korean. Fonts are Pretendard + Phosphor icons (assets/fonts, copied to bin by `copy_assets`), with YuGoth/msyh merged for JP/CN. Pretendard's Private Use Area is excluded so Phosphor glyphs win.
- Every Korean UI string goes through `Tr("...")` (or `TrKey("...")` when a table of labels reaches `Tr` through a variable) and needs En / Ja / Zh entries; the build runs `tools/i18n_check.py` (missing keys, duplicates, printf mismatches fail it); Ja / Zh fall back to English for a missing key.
- New clickable widgets get stable ids (MCP and the website guide scripts find them; docs/dev/app.md).
- MCP tool schemas are JSON raw strings, never nested `nlohmann::json` initializer lists (MSVC memory blow-up; docs/dev/app.md).
- Runtime shader compile errors only appear in `build/bin/mmdx12.log` as `[E]` lines (warnings `[W]`); a failed optional pipeline silently falls back, so grep the log after every capture. `line` is a reserved word in HLSL (DXC rejects it as a variable name).
- Shaders under `build/bin/shaders` compile at runtime, so a shader can be debugged by editing that copy and rerunning (restore it afterwards).
- `library/` (MMD assets, about 1.4 GB) and `captures/` are git-ignored test data. Never modify `library/`.
- `external/` is vendored third-party code (imgui, stb, miniaudio, DirectX-Headers, nlohmann json, Bullet 3.25 subset, cgltf 1.15, ufbx 0.23.1). Don't edit it. imgui is the `docking` branch (same version number as master 1.93 WIP).
  - miniaudio's implementation lives in `core/AudioProbe.cpp` (the scanner measures audio lengths).
  - Bullet is built per file, not from its `*All.cpp` unity files (`btVector3.cpp` defines `BT_USE_SSE_IN_API`, which breaks later files).

## Private notes
- Server and asset-source details are indexed in `CLAUDE.local.md` (git-ignored). Never commit server paths, hostnames or local user paths.

## Session close ("세션 마무리")
1. Commit everything so the working tree is clean.
2. Append a dated summary of the session to progress.md, and include it in the commit.
