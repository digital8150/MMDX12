# Team Render (팀 렌더)

Several PCs render disjoint frame ranges ("segments") of one video, and the coordinating PC joins them into one MP4.
Index: [CLAUDE.md](../../CLAUDE.md). UI copy: [ui-copy.md](ui-copy.md).

## Roles and flow
- **Server** (`server/team-render/`, Node 22, deployed behind nginx at `<site>/api/team/v1`): teams, a content-addressed
  blob store (SHA-256), jobs, segment leases. It never parses job manifests or renders anything.
- **Coordinator** = the PC that starts the render (lobby render dialog or studio render dialog, "팀 렌더" on).
  1. Loads the scene as for a normal video render.
  2. **Bakes physics** over the job's whole frame range on the CPU (same pose path, same frame times, same reset at the
     first frame as a single-PC render) into physics tracks. The bake owns the models while it runs: the frame loop
     neither updates nor draws the scene (it would step physics between bake frames), and the bake gets ~80 ms a frame.
  3. **Collects the scene's inputs** (see "Render inputs"), hashes them (path+size+mtime hash cache), then
     **preflights**: lays the job out as a worker would and renders its first frame in an isolated
     `--team-segment` child (phase "Verifying"), so a job that would fail on a worker fails here, before any upload.
     Then asks the server which blobs the team lacks and uploads only those.
  3b. **Asks the host**: phase `Confirming` shows how many files / bytes this render sends to the server and how
     many it already holds; no file content leaves the PC before "보내고 렌더" (to count what the team lacks, the
     files' SHA-256 hashes are sent to the server before that). `--team-render` and MCP `team_render` skip it
     (their flag / `accept_notice` is the consent).
  - Render-here is refused at the start while this PC's worker belongs to another team.
  - Shader packs the scene does not use are dropped from the file access log too (a registry rescan records every
    pack), and the settings snapshot keeps only the scene's per-character / per-stage entries and used packs.
  4. Uploads the manifest + physics tracks + settings snapshot, creates the job with its segment list.
  5. Downloads finished segments as they arrive, then **merges**: decodes the segments in order and encodes the final
     MP4 with the song's audio (one encode: no seams from different hardware encoders).
- **One window per PC.** Segment and check renders run in a `--team-segment` child whose window stays hidden. The
  app that started it (worker, or host rendering its share) shows the child's `progress.json` / `preview.png` in its
  render screen (`DrawTeamWorkerOverlay`), and while the child runs it neither updates nor draws its own scene or
  screen, evicts its models' static GPU memory (`App::TeamSuspendScene`, `ID3D12Device::Evict`, made resident again
  when the child ends) and draws its UI a few times a second.
- **Worker** = a PC in "팀 렌더 워커" mode, joined with the team code. It polls `claim`, downloads the job's blobs into
  its local blob cache, materializes a job folder, and runs a **child process**
  `MMDX12.exe --team-segment <jobdir>\segment.json` that renders one segment and exits. The worker heartbeats while
  the child runs, uploads the segment MP4 and reports `complete`. The coordinator may also run a worker for itself.
  `MMDX12.exe --team-join <code>` joins as a worker at startup (render nodes; the flag counts as accepting the data
  notice).
  `--team-render` starts a team render of the CLI scene (`--project`, or `--character/--song --autoplay`) and quits
  when it ends. MCP: `team_status`, `team_setup`, `team_join`, `team_leave`, `team_render`, `team_cancel`
  (`src/app/AppMcpTeam.cpp`, docs/mcp.md).

## Determinism rules (why segments join without a seam)
1. Same app build: a job carries `appVersion` = the **build id** (`team::BuildId()`, `src/team/TeamBuildId.h`):
   `MMDX12_VERSION + "+" + 12 hex` over `MMDX12_SOURCE_ID` (generated at build time by `tools/source_id.py`: the
   git-listed files under `src/`, `shaders/`, `external/`, `cmake/` and `CMakeLists.txt`, line endings ignored) and
   the runtime shader files under `<exe>/shaders`. The server only gives a job's segments to workers that joined with
   the same id, and the child refuses a manifest with another one. Two builds of the same version from different
   commits, or a locally edited runtime shader, no longer pass as equal. The build mirrors `shaders/` into
   `<exe>/shaders` (`tools/mirror_dir.py`): a plain copy kept files later commits deleted, and those changed the id.
2. Physics is never simulated on a worker. `ModelInstance` replays the coordinator's recorded `PhysicsWorld` results
   per frame (the `BoneResult` list Bullet produced), so hair/skirts are identical across segment boundaries.
   Tracks (`anim/PhysicsTrack.cpp`, version 2) store a model whose bone list is the same every frame and whose
   matrices are rigid as quantized poses (quaternion in 1/8192 steps, translation in 1/1024 units: under 0.1 mm) with
   second-order prediction, zigzag varints and XPRESS-Huffman (Windows Compression API, `Cabinet.lib`); anything else
   goes exact. Every PC replays the same decoded values. 5 models x 2:22 at 60 fps: 361 MB raw, 36 MB packed; finer
   steps barely change it (the rest is the motion itself), and LZMS saved 4% at 35x the time. Version 1 still reads.
   `team_test --repack <track.bin>` reports size, time and the worst error of a track.
3. Same inputs: identical files (by hash), the coordinator's settings snapshot (`mmdx12.ini` text, applied read-only in
   the child), the same scene description and `VideoRenderConfig`.
4. Every per-frame random sequence of a video render (TAA jitter / temporal index, path tracer and offline GI seeds,
   gust clocks) is keyed to the **absolute video frame index** of the job, never to a process-local frame counter.
5. Temporal state: a segment renders `preroll` frames before its first frame and discards them, so TAA / path-tracer
   history / eye adaptation / DLSS reach the same steady state they have in a single-PC render. The first preroll
   frame is treated exactly like frame 0 of a normal render (camera cut, effect state reset). Segment 0 has no
   preroll. Preroll per renderer: raster 8, rt 8 (32 with RTGI), pt 32, GI 0 (GI frames are independent) unless the code shows a
   longer temporal memory.
6. Workers without a capability the job needs (DXR for rt/pt/gi, DLSS for a DLSS video option) never claim it.
7. World packs: particles are the only state carried between frames. A segment child sets `SetWorldResimOrigin(job
   start)` and steps the world packs through every job frame before its own (`App::WarmTeamWorlds`,
   `FrameView::worldsOnly`; offline GI has its own `WorldPass`, `SimulateOfflineWorlds`), with each frame's camera,
   lights, params and stage pose, after the collider track is ready. A frame that redraws the ground map ends the
   batch (the draw reads the pose buffers). Physics chunks are therefore loaded from frame 0. About 18,000 frames
   (a segment 5 minutes in) take a few seconds with the snow pack on a static stage.
8. The child never writes the app's caches: `SetLibraryCachesWritable(false)` (library_result.json, probes.json,
   fx_probes.json) and the settings snapshot is read-only.
Different GPU models can still round differently; that is accepted.

Verified (2026-12-12, `--team-export-job` + two `--team-segment` children vs one whole-range child, raster 4K, 12 s,
snow world pack): segment 0 is bit-identical to the reference; segment 1 matches in models, physics, lighting and snow
cover (PSNR 48-74 dB, encoder noise). Known gap: a few falling snow flakes still differ after the seam (about 0.02 % of
pixels), so world particle re-simulation is not yet exactly equal to continuous stepping.

## Server API (`/api/team/v1`, JSON unless noted)
Auth: `Authorization: Bearer <token>`. Owner token (from team creation) can do everything for its team; a worker
token can claim / heartbeat / complete / fail, read the team's blobs and upload blobs. Errors: `{ "error": "<code>" }`
with 400/401/403/404/409/413/429/507.

| Method, path | Who | Body -> response |
|---|---|---|
| `POST /teams` | anyone (rate limited 10/h/IP) | `{name?}` -> `{teamId, joinCode, ownerToken}` |
| `POST /teams/join` | anyone (20 tries/10 min/IP) | `{joinCode, name, appVersion, gpu, caps:{dxr,dlss}}` -> `{teamId, workerId, workerToken}` |
| `GET /teams/:t` | owner | `{teamId, name, joinCode, workers:[{workerId,name,gpu,caps,appVersion,lastSeen,state,jobId,segment,progress}], jobs:[{jobId,state,createdAt}]}` |
| `POST /teams/:t/rotate-code` | owner | -> `{joinCode}` (old code stops working; joined workers stay) |
| `DELETE /teams/:t/workers/:w` | owner | removes a worker (its token stops working; its lease is released) |
| `DELETE /teams/:t` | owner | deletes the team, its jobs and its blob memberships |
| `POST /teams/:t/blobs/missing` | owner, worker | `{hashes:[sha...]}` (<= 5000) -> `{missing:[sha...]}`; present ones get their access time refreshed |
| `PUT /teams/:t/blobs/:sha` | owner, worker | raw body, `Content-Length` required, <= 8 GiB; server verifies SHA-256 -> 201 (stored) / 200 (already a member); 400 `hash_mismatch` |
| `PUT /teams/:t/blobs/:sha/parts?offset=&total=` | owner, worker | raw part (<= 64 MiB) appended to a resumable upload of a `total`-byte blob -> 202 `{have}`; 409 `{error:"offset", have}` when `offset` is not the bytes held (resume from `have`); on the last part the server verifies SHA-256 and answers 201 / 200 like the whole-blob PUT. Unfinished uploads are swept after a day. The app sends blobs above 8 MiB this way (proxies end requests at about 100 s), and retries every blob request with backoff |
| `GET /teams/:t/blobs/:sha` | owner, worker | raw bytes, `Range` supported (206), 404 when not a member of this team |
| `POST /teams/:t/jobs` | owner | `{manifest:sha, appVersion, requires:{dxr,dlss}, segments:[{index,start,end,preroll}]}` (manifest must be a member blob) -> `{jobId}` |
| `GET /teams/:t/jobs/:j` | owner | `{jobId,state,segments:[{index,start,end,preroll,state,workerId,progress,attempts,error,result:{sha,size,frames,renderSeconds}}]}` |
| `POST /teams/:t/jobs/:j/cancel` | owner | job -> cancelled; open leases answer 409 on their next heartbeat |
| `DELETE /teams/:t/jobs/:j` | owner | removes the job; its result blobs leave the team |
| `POST /teams/:t/claim` | worker | `{}` -> 200 `{jobId, manifest, appVersion, leaseId, segment:{index,start,end,preroll}}` or 204 |
| `POST /teams/:t/jobs/:j/segments/:i/heartbeat` | worker | `{leaseId, progress}` -> 200, 409 `lease_lost` / `cancelled` |
| `POST /teams/:t/jobs/:j/segments/:i/complete` | worker | `{leaseId, result:{sha,size,frames,renderSeconds}}` (result blob uploaded first) -> 200 |
| `POST /teams/:t/jobs/:j/segments/:i/fail` | worker | `{leaseId, error}` -> 200 |

Job states `queued -> running -> done | failed | cancelled`; segment states `pending -> leased -> done | failed`.
Claim order: lowest pending index first. A lease lasts 90 s and is renewed by heartbeats (a worker also counts as
seen on every claim poll). An expired lease returns the segment to `pending`. A failed segment is retried (preferring a
different worker) up to 3 attempts, then the job fails. Segment result blobs are marked as results.

**Retention ("30일 캐시")**: a blob's team membership and the stored file live until 30 days after its last access
(missing-check hit, PUT, GET, referenced by a new job). Result blobs: 3 days after last access, or when their job is
deleted. Teams idle 30 days are deleted. Finished jobs are deleted 7 days after finishing. Hourly sweep. Quota 50 GiB
of member blobs per team (507 `quota`), and PUT is refused while the disk has < 20 GiB free (507 `disk_full`).
Tokens are 32 random bytes (base64url), stored only as SHA-256. Join codes: 12 Crockford base32 chars shown as
`XXXX-XXXX-XXXX`.

## Job manifest (blob, JSON, written by the coordinator, read by workers)
```
{ "format": 1, "appVersion": "3.5.0", "kind": "lobby" | "studio",
  "files": [ { "path": "library/model/a/b.pmx", "sha": "...", "size": 123 } ],   // job-relative, forward slashes
  "settings": "<sha of the mmdx12.ini snapshot text>",
  "scene": { ... },             // lobby: library ids + formation + options; studio: "project": "<job-relative path>"
  "video": { VideoRenderConfig fields, "width", "height", "intermediateMbps" },
  "startSeconds": 12.0, "fps": 60, "frameCount": 5400,
  "physics": [ { "start": 0, "end": 600, "sha": "..." } ],     // tracks cover [0, frameCount) in chunks
  "wholeDirs": [ "content/shader_packs/snow", ... ],  // folders sent whole (a file absent in one was absent here too)
  "absent": [ "library/.../missing.png", ... ],       // job paths the coordinator's scene probed and did not find
  "packs": { "<pack id>": "ready" | "compiled" | "compileError" | ... },   // the packs the scene uses
  "components": { "dxcompiler.dll": "<sha>", "nvngx_dlssd.dll": "<sha>" },   // runtime DLLs that shape frames
  "resolved": { "characters": {...}, "song": {...}, "stage": {...} } }      // lobby: what the library ids resolved to
```
Job-relative roots: `library/` (the coordinator's library root), `content/` (the app's user content root: installed
shader packs, stages, ... ; never `shaders/`, `assets/`, `cache/` or binaries, which come with the app), `ext/<n>/`
(any other folder; studio projects are rewritten to point there), `scene/` (the studio snapshot: the project and
the motions it was saved with, from a temp folder of the coordinator; `App::TeamJobPath`). The original `.mmdxproj` and
the companion files the snapshot replaces are left out, so a project's motions travel once.

## Render inputs (what a job must carry, and how a gap fails)
A worker renders only from the job, so anything that changes a frame must be in it or be part of the build. The
access log alone is not enough: it misses state this PC loaded before the scene did and keeps in memory (a shader pack
compiled at startup is never read again), and probes that found nothing leave no read. The coordinator therefore
collects three sources:
1. `FileAccessLog::Since(mark)`: every file the scene read since it began loading. Loaders record at their open sites,
   **also on in-memory cache hits** (Ray-MMD `ParseFxCached` replays the files of the cached parse, the MME controller
   lookup records its cached file) and **on probe misses** (`PmxModel::ResolveTexturePath` records the path it looked
   for). A new cache or resolver must do the same.
2. Every path the scene and the settings name: studio project fields (`TeamDescribeScene`; a path that cannot be mapped
   into the job fails the render instead of being kept as a local path) and every absolute path in the ini snapshot
   (`AppSettings::SnapshotForTeam`, which fails on an unmappable one instead of dropping the line). Named folders go
   whole.
3. State kept across scenes: the shader packs the scene uses, whole: every entry of its effect and world stacks (studio:
   the whole timeline), its models' surface packs, and the bundled packs of its loaded stages (a stage wires all of
   them). Installed packs the scene does not use stay home; `packs` lists only the sent ones, and the child compares
   only those. Also the selected color LUT. LUTs are listed from
   `ContentDir()/luts` and the library, never the exe folder, so the child sees the job's copy.
Outside the job, by design: the build (code, `<exe>/shaders`, `assets/`: covered by the build id) and runtime DLLs
(`components`: DXC, and the DLSS DLL the video uses, compared by hash in the child).

The child fails the segment when:
- the build id or a component hash differs (before loading anything);
- a pack in `packs` comes out differently (a pack that loaded on the coordinator is invalid, missing or does not compile
  here), checked before loading the scene and again at the end;
- lobby: the library scan of the job's copy resolves the scene's ids to other files than `resolved` (another camera,
  audio, stage motion ... picked from neighbouring files);
- a file was read from outside the job root and the app's own folders, or probed inside the root and absent while it
  is neither in `absent` nor under a `wholeDirs` folder (the coordinator had it and did not send it). Checked right
  after the scene loads (before the first frame) and again at the end for what the render itself read.

## Local layout (worker and coordinator)
- `<exe>/cache/team/blobs/<sha[0:2]>/<sha>`: local blob cache, 30 days since last use, size-capped (LRU).
- `<exe>/cache/team/jobs/<jobId>/`: materialized job (`root/` with hard links into the blob cache, copies when a
  hard link fails), `segment.json`, `segment_result.json`, `out/segment_<index>.mp4`. Deleted when the segment is done.

## Segment render (`--team-segment <segment.json>`)
`segment.json`: `{ manifest, root, settings, start, end, preroll, output, resultFile }` (`settings` = the ini snapshot file the worker wrote from the manifest's `settings` blob). The child applies the settings snapshot
without ever writing `mmdx12.ini`, uses `root/library` as the library and `root/content` as the content root, loads
the scene, replays the physics tracks, renders frames `[start - preroll, end)`, encodes `[start, end)` (no audio,
H.264 at `intermediateMbps`), writes `resultFile` `{ ok, frames, renderSeconds, error, missingFiles[] }` and quits.
A file the scene opens that is not in the manifest is reported in `missingFiles` and fails the segment.
The child logs to `<exe>/mmdx12.segment.log` (not `mmdx12.log`: the coordinator's preflight child and a worker's
children share the exe folder with the app that started them).

## Screens (`src/app/UiTeam.cpp`)
- The data notice comes first, before a PC sends or receives anything. It lists what is sent, where, who can read it,
  the 30-day retention and the user's responsibility for model / motion / music terms. Acceptance is stored as
  `teamNotice=<kTeamNoticeVersion>`; bump `kTeamNoticeVersion` (`app/TeamSession.h`) when the notice text changes.
- Coordinator: the video render dialog's header button `##vidteam` opens `##teamdialog` with the dialog's range and
  settings. Idle shows the team code (`##teamcopy`, `##teamrotate`), the workers, `##teamhere`, `##teamstart`. While
  running it shows the phase, a progress bar, a segment strip and the workers; `##teamabort` cancels. Done offers
  `##teamreveal`.
- Worker: the lobby top bar button `##teamjoin` ("팀 렌더 참여", labelled; "팀 렌더 참여 중" with a border while active) or the host dialog's `##teamtojoin` ("다른 팀에 참여", closes the host dialog) opens `##teamjoindialog`: the code field
  `##teamcode` and `##teamjoinstart`, then the worker status and `##teamjoinstop`. Closing the dialog keeps the worker
  running.
- The screens only read `TeamRenderStatus` / `TeamWorkerStatus` (`app/TeamSession.h`) and call the `App::Team*` entry
  points; all network and file work runs on the coordinator / worker threads.
