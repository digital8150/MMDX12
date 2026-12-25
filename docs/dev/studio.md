# Studio editor

`src/studio`, `src/app/UiStudio*.cpp`, projects, VMD / PMM. Index: [CLAUDE.md](../../CLAUDE.md).

- `studio` (+ `app/UiStudio*.cpp`): the Studio editor (Screen::Studio). `StudioDoc` holds the models with name-keyed editable
  motions (`MotionData`, StudioMotion.h, converted to VmdMotion and re-bound with `BoundMotion::Bind` after edits), the camera
  track, `CommandStack` undo (edits are `TrackEditCommand` track snapshots / `MotionSwapCommand`) and the editor state.
  `UiTimeline`/`UiBezier` are data-agnostic widgets. The viewport is the renderer drawing into `RenderSettings::viewport*`.
  Compatibility with MMD goes through standard files: VMD (`SaveVmd`) and VPD (`asset/VpdFile.h`). PMM
  (MMD `.pmm` projects, "Polygon Movie maker 0002") is import-only (`asset/PmmLoader.{h,cpp}`, `tools/pmm_probe`):
  opening one (open dialog / `--project x.pmm` / recent / drop) builds a NEW unsaved studio project — models resolved
  by absolute path, then relative to the PMM folder, then by file name in the library; each model's PMM motion is
  split into a temporary VMD and re-read (VMD semantics), camera / light / self-shadow come from the PMM tracks, MME
  effect controllers (`MapMmeControllers`) are recognised and mapped onto native settings instead of becoming props,
  remaining accessories become props with an accessory key track. We never WRITE PMM (undocumented binary).
  - VMD bone interpolation: bytes 2/3 are MMD physics flags; Z/rotation x1 are bytes 17/18 (`GetBoneCurve`/`SetBoneCurve`).
  - Pose editing (`app/UiStudioPose.cpp`, `studio/Gizmo.*`, `studio/StudioPose.*`): viewport edits go to the model's
    `PoseLayer` (bone/morph overrides valid at one frame, applied after `BoundMotion::Evaluate`, so drags never re-bind).
    Leaving the frame discards it as an undoable `PoseEditCommand`; Register (I, Ctrl+I all bones) writes keys +
    clears the layer in one `CompositeCommand`. Bone values are VMD-local (parent frame); the gizmo converts world deltas
    with the parent's world rotation. Bones listed in two display frames select keys through `CanonicalRow`.
  - Arm rest-pose correction (`studio/RestPoseRetarget.*`, `app/UiStudioRestPose.cpp`): T-pose-authored VMDs (game rips)
    on an MMD A-pose model. Detection = the median angle of the 腕 keys (0 = horizontal, 90 = down) >= 78 deg over >= 8
    keys; the retarget rotates 腕 by R (A rest -> the source arm direction) and each subtree bone by R x key x R^-1 (with
    translations rotated by R^-1). The VMD import asks "보정하고 불러오기 / 그대로 불러오기" before the merge; the model
    menu's "팔 레스트 포즈 보정…" runs it on the whole motion. Studio-only (play mode is untouched).
  - Camera/light/self-shadow (`app/UiStudioCamera.cpp`): `StudioDoc::camera` holds the camera, light (`LightKf`, linear) and
    self-shadow (`ShadowKf`, stepped, VMD distance = 0.1 - UI*1e-5) tracks as timeline rows `RowKind::Camera/Light/Shadow`.
    The lighting source is `StudioDoc::lighting` (`studio/LightRig.h`, a 3-way choice saved in the project, timeline rows
    `RowKind::Spot` key the rig's spots): VMD track (the camera VMD's light keys override the preset's key light, empty
    falls back), Preset (the project's own preset choice + a key-light override) or Custom (the concert spot rig, undoable
    add/delete, auto swing / follow centre / head / manual aim modes, warm front fill). `BuildStudioLighting` (app/Lighting.cpp)
    resolves the rig into `FrameView::light` for the studio (viewport, offline stills/videos). Play mode and the lobby keep
    the global preset (App.cpp `BuildFrameView`); the benchmark stays Studio/ deterministic. In the studio the shadow track
    sets `FrameView::shadowsOff`/`shadowDistance`; play mode ignores VMD light/shadow unless `settings_.motionLighting`.
    Perspective-off keys render as a 3 degree lens from far away.
  - Camera entities (S4, `studio/StudioDoc.*` + `app/UiStudioCameras.cpp`): `StudioDoc::camera` stays the MAIN camera
    (uid 0; it keeps the light / self-shadow / focus tracks and its own VMD) and `StudioDoc::cameras` holds the extra
    ones (`StudioCamera`: uid >= 1 from `nextCameraUid`, name, camera-keys-only `MotionData`, visible, stageUid of the
    stage.json camera it came from). `selectedCameraUid` says which camera the camera row / inspector / possession edit
    (`CameraTrack(uid)`, `SelectedCameraTrack()`); the outliner's 장면 group lists "메인 카메라" + every extra one (eye,
    rename, delete, "새 카메라" from the current view, "스테이지 카메라" = one static-key camera per stage.json camera).
    The main camera alone is the output: the viewport's camera view, play-through, offline stills and videos all use
    `cameraEval` (MMD compatible; a hard cut is a 1-frame key pair in the main track, there is no switch track). The
    extra cameras feed the stage screens only (`uid:<n>` screen sources). Possessing one is an editing view: the
    viewport shows and moves it (`StudioShownCameraEval`), leaving hands the view to the free camera, and renders drop
    possession first. They are also placed with the viewport's view ("현재 뷰를 키로 등록", `StudioViewportCameraKey`)
    or their eye / target handles in the free view, and their inspector / timeline show their camera keys only (the
    light / self-shadow / focus tracks are the main camera's). Evaluators: one `CameraMotion` per camera rebuilt in
    `RefreshCameraEvals` from `cameraVersion`. Undo: camera keys through `TrackState::cameraUid` (the same track
    snapshots), add / remove / rename / eye through `CamerasCommand` (whole list). Extra cameras are invisible to the
    render (their `visible` is an overlay flag). VMD export writes the selected camera's keys. Saved in the project as
    "cameras" since format version 5 (current: `kProjectFormatVersion`, 6), one VMD per extra camera
    ("<stem> - camera <name>.vmd"). Script: `studiocamadd / studiocamselect /
    studiocamimport / studiocamview`; `studiostate` logs `STUDIOCAM` (uid, name, keys, visible, stageUid).
  - DoF focus (`studio/StudioFocus.*`, `app/UiStudioFocus.cpp`): the camera target's `RowKind::Focus` row = `MotionData::focus`
    (`FocusKf`, stepped segments: Auto / Target model uid + bone / Manual distance linear to a following Manual key; per-key
    aperture scale (linear, 0 = sharp) and `transition` frames = a smoothstep rack in 1/z). Saved in the project's editor
    "focus" array (targets as 1 + model index), never in VMD. No keys = `AutoFocus`: visible characters scored by on-screen
    height^1.5 x visible share x head centrality, 0.7 hysteresis, 0.35 s rack, snaps on camera cuts / time jumps (stateful:
    the viewport and renders share `studioAutoFocus_`). `StudioComputeFocus` writes `FrameView::focusDistance` and
    `apertureScale` (DofPass and the GI lens multiply it in). Play mode runs its own `AutoFocus` (`playAutoFocus_`, reset
    per scene) over every performer, falling back to the center performer's head; the benchmarks keep the fixed head focus.
  - Projects (`studio/StudioProject.*`, `app/UiStudioProject.cpp`): `.mmdxproj` is UTF-8 JSON (format version, relative
    paths) next to standard VMDs (`<stem> - <model>.vmd`, `<stem> - camera.vmd`); every file is written tmp + rename.
    Dirty = `history.Version()` or `projectVersion` (add/remove/rename/visibility/audio) changed since the save. Autosave
    every 60 s on a worker thread to `<exe>/recovery/` (also on window close with unsaved work, not in `--frames`/script
    runs); the select screen offers it at the next start; saving or leaving the studio deletes it.
  - Gravity and wind (`studio/PhysicsEnv.h`, `StudioDoc::physicsEnv`): the transport's physics popup (the caret left of
    the atom icon) edits them, one undo step per gesture (`PhysicsEnvCommand`, which re-seeds the bodies); saved as the
    project's "physicsWorld" (absent = MMD's 9.8 down, no wind; the format version is unchanged). `StudioUpdateModel`
    applies them every frame (viewport and renders), the bake through `BakeOptions::env`; play mode keeps the defaults.
    Every studio reset starts the gust clock at the timeline time (the bake at its preroll's first frame), so the gusts
    of the viewport, a render and a bake line up.
  - Screen effects (`render/ScreenLook.h`): `ScreenLook` = everything that changes what a frame looks like (edges, exposure,
    AO, SSR, RTGI, AutoLuminous, bloom, DoF, haze, LUT). `AppSettings` inherits play mode's; `StudioDoc::look` is the
    project's, saved as "look" (absent in older files, no version bump). **Read effects through `App::Look()`**, never
    `settings_.<effect>`: it returns the project's while the studio is open, so the viewport, stills, videos and Team
    Render cannot differ and studio edits never reach play mode. The effects panel edits it (one `LookCommand` undo step per
    switch / drag, `StudioCommitLookEdit`); PMM import and a fog stage's rig write it; `DrawStudio` re-applies after undo / MCP.
    A project without a saved look starts from `StudioStartLook` (play mode's choices with shadows, AO, SSR and RTGI
    on). CLI effect flags win for the run (`ApplyRunLook`)
    and are not saved (`WithoutRunLook`: list a new look field there too). A new look field also needs the GI path: `MakeJobDesc` ->
    `OfflineJobDesc` (exposure, LUT, outlines, bloom strength / threshold go through `CSFinalize`; the bloom's radius, energy blend
    and depth mask have no GI counterpart). Shadows are always on: the self-shadow track is their switch.
  - Viewport quality: the play graphics preset (`--quality`) never reaches the studio; `ApplyRenderSettings` pins 4x+ MSAA,
    4096 shadow maps, 8+ RTAO rays and 4+ PT bounces. Unlit / Wireframe are the fast views. The `##vpspeed` pill
    (`DrawStudioViewportSpeed`, ini `studioResolution` / `studioUpscaler` / `studioFrameGen`, script `studioviewport`) sets
    the viewport's resolution (50 / 67 / 100 %, the upscaler's input when one is on: Performance / Quality / native AA; the GI
    preview scales too) and frame generation while playing. None of it reaches an output. The render dialog opens
    on the viewport's renderer (`StudioRenderVideo`; the lobby's choice returns with `LeaveStudio`) and warns on another.
  - Models are added inside the studio on worker threads (`StudioJob`, `LoadStudioModel/Stage/Song`), uploaded in
    `StudioPollJobs`. `StudioModel::uid` is stable; removal waits for the GPU and clears the undo history (commands hold
    model indices). Replacing a model's file (outliner menu "모델 바꾸기", the "+" popup in replace mode: `StudioJob::replaceUid`,
    `App::StudioReplaceModel`) keeps uid, motion keys (re-canonicalised by name), placement, prop links, shader and the
    pose layer (remapped by name); it also clears the undo history (pose edits hold bone indices). Kinds: character, stage (static BLAS), prop (GPU role Character so its BLAS follows it): the prop's
    root = `PropOffsetMatrix(attach) * parent bone world * parent scale`, set with `ModelInstance::SetRootTransform`
    after the other models are posed (props parent to characters/stages only).
  - Rendering (`app/UiStudioRender.cpp`): the top bar's render menu opens the lobby's video dialog (`DrawVideoRenderDialog`
    is studio-aware: range section, no sample-render probe) or starts a GI still. `OfflineJob::studio` routes the offline
    job through `StudioPoseForRender` / `BuildStudioFrameView` (`OfflinePose`/`OfflineView` in UiOffline.cpp); the
    viewport rect is cleared for the render and `StudioRestoreAfterRender` puts time, camera mode and physics back.
    Videos skip unregistered pose edits. Audio: `VideoEncoder::Desc::audioStartSeconds` = start - audioOffset (negative:
    leading silence). Shortcut overlay: `DrawStudioHelp` (? / F1); `StudioModal()` blocks the studio's shortcuts.
  - UI restraint (the competitor-comparison pass, 2026-10): new actions go into existing places, not new toolbars.
    Timeline right click = key menu (`DrawStudioKeyMenu`: add / copy / cut / paste here / mirrored paste
    `StudioPaste(curves, mirrored)` / curves / delete); transport: volume icon + popover, one-frame steppers around
    the frame field; screen effects are a dock tab next to the properties (`###studio_effects`,
    `DrawStudioEffectsPanel`; the top-bar sparkle focuses it); camera-target rows carry a type tint
    (`TimelineRow::tint`); drag fields type on a plain click (`io.ConfigDragClickToInputText`).
  - Panels (`App::DrawStudio`): ImGui docking (the vendored imgui is the docking branch). A fixed ribbon window
    (`app/UiStudioRibbon.cpp`: a 44 px header row — back, project, tabs 홈 · 애니메이션 · 카메라 · 조명 · 렌더 · 보기,
    undo / redo, theme, help, save — over a 76 px tool row of grouped buttons per tab; Ctrl+F1 or the caret folds the
    tool row, `studioRibbonTab` / `studioRibbonCollapsed` in the ini), a transparent
    dock-space host and one dockable window per panel (`###studio_outliner/inspector/timeline/viewport`); each panel function
    still draws in screen coordinates and gets its window's content rect. The viewport window is transparent and its content
    rect is `RenderSettings::viewport*`. Default arrangement = `BuildDefaultStudioDock` (DockBuilder); the layout persists in
    `mmdx12_layout.ini` next to the exe, except in scripted / `--frames` runs (default layout every time; tab bars add ~32 px
    to the panels, so old `--ui-script` coordinates shifted). Panels float / dock inside the main window only (no OS-level
    viewports: one swap chain).
  - Editing model: auto-key (`StudioDoc::autoKey`, transport bar button): a finished pose / morph / camera edit keys itself at the
    playhead (`StudioSetPose` -> `StudioRegisterPose(…, layerBefore)`; camera fields live in `DrawStudioCameraKeyFields(live)`).
    Camera possession (`StudioPossess`, C4D style): viewport navigation edits the motion camera key (`StudioWriteCamera`, one
    undo step per gesture via `StudioNavEditTick`); without it the free view shows eye / target handles
    (`StudioViewportCameraHandles`). Characters have a world placement (`StudioModel::place`, a `PropAttach` used as
    translation / rotationDeg / scale; applied as root transform + display scale in `StudioUpdateModel`).
  - Viewports: `StudioViewportNavigate` (RMB look + WASDQE fly, Alt+LMB orbit, MMB pan, F focus, numpad views). Shading
    (`ViewShading`: Lit / Unlit / Wireframe, raster only) and the quad view (`StudioDoc::viewLayout`): the renderer draws
    `FrameView::extraViews` (orthographic top / front / left, `ExtraView`) as extra viewports of the same target inside
    `ScenePass::Execute`, each with its own SceneConstants (`PassContext::extraSceneConstants`); quad forces flat shading, no
    TAA / upscaler. `ViewProj::ortho` makes the overlays / gizmos work in those views; the active view is the one under the
    mouse (`studioActiveView_`).
