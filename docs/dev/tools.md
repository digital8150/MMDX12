# Test and helper tools

What each program under `tools/` checks or does. Index: [CLAUDE.md](../../CLAUDE.md).

- `asset_probe <library> [--full]`: scan, classify (prints notes on skipped/guessed files), and load everything
- `anim_probe <pmx> <vmd> [cam.vmd]`: IK convergence, CPU skinning bounds, NaN scan, physics scan (explosions, cost)
- `render_smoke`: renders a cube with no assets
- `vmd_roundtrip <file|dir> [--vpd-selftest]`: VMD load -> save -> load comparison (SaveVmd), VPD self test
- `pmm_probe <file.pmm> [--no-fuzz] [--fuzz-rounds N]`: PMM (MMD project) dump (models / per-track key counts /
  camera / accessories / audio / MME controllers) + a fuzz self test (truncate at every 1 KiB, random byte flips)
- `rest_pose_test [model|dir...]`: T-pose -> A-pose self test (synthetic model: bones, weights, morphs, bodies, joints), then the arm angle of every PMX/PMD found
- `restpose_retarget_test`: studio arm rest-pose correction (T-pose motion on an A-pose rig: FK exactness, un-keyed arms, detection, real library files)
- `studio_edit_test`: Studio key-edit core (move/insert/delete frames, undo byte budget, 100k-key timings)
- `studio_gizmo_test` / `studio_pose_test`: gizmo projection/hit/drag math and bone overlay; mirror names/poses, VPD pose ops
- `studio_project_test`: .mmdxproj save/load round trip, VMD naming/cleanup, atomic writes, prop offset matrix
- `pbr_tex_probe <pmx> [--dump <dir>] [--verbose]`: PBR (Ray-MMD) map decode per material: paths, channel, mip-0 size, loops, UV scale/flip
- `gltf_pbr_test`: imported PBR records (`captures/assets_dl` BoomBox.glb maps / channels, Seed-san.vrm = no records; SKIP when absent; `tools/testdata/ext_test.glb` = the S2a glTF extensions + lights)
- `spot_shadow_pick_test`: the spot shadow budget (reach test, score, hysteresis)
- `stage_material_test`: stage material rules on PBR records (emissive colour / strength-only rules, `ext.emissiveOwn`)
- `image_limit_test`: images over 16384 px decode fitted to the D3D12 texture limit (that axis only, area average), smaller ones byte for byte (CI)
- `studio_focus_test`: DoF focus track evaluation, automatic focus (score, hysteresis, rack), focus keys in projects
- `mmdx12_mcp [--pipe <name>] [--pid <pid>] [--launch] [--timeout <ms>]`: Model Context Protocol stdio bridge
- `mcp_smoke.py [--handshake-only] [--scenario]`: MCP test client (protocol handshake & end-to-end scenario)
- `pack_previews.py [--only ids] [--out-dir d] [--bump]`: re-shoots every public pack's before/after preview over the pipe
  (shot table in the script; scene-only `screenshot`, `set_render_settings shader_texture_folder`; writes the website
  repo's `shader-packs/<id>/` and the built-in packs, contact sheet in `captures/pack_previews`)
- `media_kit.py [--exe e] [--out dir] [--scene name] [--only v,...] [--size W H] [--clips] [--dry-run]`: regenerates the
  README / promo A/B media (classic MMD / raster / RT / PT / offline GI of one pinned frame, composed into `compare_2x2`,
  `compare_strip`, `compare_split` (classic | `--split-right`, default raster) + JPEG q90) in `captures/media_kit`;
  strictly sequential, backs up/restores `mmdx12.ini`. Captures use `--capture-scene 1` (the rendered scene only, no
  play bar / stats overlay; works for any `--capture` in a scene) and `--classic` (vanilla-MMD look for one run).
- `make_update.py <stage> --version X --out d [--base-url u]`: delta-update manifest + content-addressed objects (+ .gz)
  for the smart updater (feed `manifest` / `manifestSha256`); `sign_feed.py`: prints a key's modulus, makes a test key, signs
  for the E2E tests; `update_e2e.py`: updater E2E (delta, corrupt-object fallback, a lying server);
  `components_e2e.py`: headless optional-component (app/Components.h) fetch E2E - the lite zip's upscaler DLLs / CJK fonts,
  fetched from the installed version's manifest via `--component <id> --download-component`, and a lying server
- `mcp_pipe.py` / `mcp_x.py`: talk to a running app's pipe without the bridge (`python tools/mcp_x.py "click 플레이" "wait 30" "shot out.png" "items 셰이더"`)
- `run_capture.py`: the only supported way to launch `MMDX12.exe` (pre-flight refusals + log watchdog + report;
  see "Running MMDX12.exe from the CLI")
