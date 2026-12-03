# App, theme, audio and MCP

`src/app`, `src/audio`, the MCP bridge and the widget registry. Index: [CLAUDE.md](../../CLAUDE.md).

- Theme: `ui::P()` is the live palette (light / dark, `ui::SetTheme`); never cache colours in statics. `App::ApplyTheme` (settings `theme`, `--theme auto|light|dark`) runs before the next ImGui frame and re-runs `ui::ApplyStyle`. Capture both: `--theme dark|light`.
- `app`: the `App` state machine, ImGui screens (`Ui*.cpp`) built on `UiKit` (tokens, fonts, widgets; see DESIGN.md), `ThumbnailCache` (rendered by
  `Renderer::RenderToImage` with default RenderSettings, never the user's effect stack / exposure / LUT), `Lighting` presets, `SceneLoader` (worker thread), benchmark, WinHTTP leaderboard.
- `audio`: miniaudio. The audio cursor is the master clock.
- MCP (docs/mcp.md): `tools/mmdx12_mcp.cpp` is the stdio MCP bridge; it forwards tool calls over the named pipe
  `\\.\pipe\mmdx12_mcp[_<pid>]` to `McpServer` (app/McpServer.*, worker thread), which queues them for the main thread:
  `App::PumpMcp` / `ExecuteMcp` (app/AppMcp.cpp) before ImGui::NewFrame. Tool schemas + timeouts live in app/McpTools.h
  (shared by both sides) as one JSON raw string per tool (`kMcpToolSchemas`): never write schemas as nested
  nlohmann::json initializer lists (at ~50 tools every including .cpp needed > 25 GB in MSVC and froze the machine;
  JSON text compiles in ~0.2 GB). Studio AI tools: `AppMcpAnalysis.cpp` (scene / motion / framing / beats),
  `AppMcpKeys.cpp` (bulk keys), `AppMcpCamera.cpp` (framing solver, shot lists), `AppMcpLight.cpp` (rigs, music cues),
  `AppMcpMotion.cpp` (layered motion edits); agent skills in `skills/` ship in the release zip. Navigation goes through `McpLeaveScreen` (the UI's own leave paths); multi-frame calls
  (loads, wait_frames, ui_input) resolve later from PumpMcp; `ui_input` / `studio_command` reuse `ExecuteUiCommand`
  (UiScript.cpp) with their own queue counted in `mcpFrame_`.
  Widget registry (`src/ui_probe/UiProbe.*`, compiled into the imgui target with `IMGUI_ENABLE_TEST_ENGINE`, on while the
  MCP server runs): imgui's test-engine hooks record every item of the last frame (rect, window, label = text before
  "##", id string); UiKit widgets report their id + visible text (`uiprobe::Info`), `CardItem(..., label)` names cards,
  drawn-only elements register with `uiprobe::Add` (timeline `##tlrow` / `##tlkey:<row>:<frame>`). MCP `ui_items` /
  `ui_click` match label or id (Korean source text also through `Tr()`, so one script serves every UI language) and skip
  clipped / covered items (`uiprobe::Covered`: topmost window under the centre). `screenshot` takes `path` / `region`.
  The website's user guide screenshots come from `MMDX12_Web/scripts/guide` (capture.py drives a packaged copy outside
  the repo, e.g. `E:\MMDX12`, per language; annotate.py -> public/guide/<lang>/*.webp). New UI: give clickable widgets
  stable ids so the guide script keeps working. Renders use `mcpOfflineOutput_`, never `options_.offline*`
  paths (those make a CLI job that quits). On by default (`mcp=` ini, lobby detail switch), headless runs need `--mcp`.
