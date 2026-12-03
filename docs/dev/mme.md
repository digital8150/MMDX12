# MME compatibility layer

`asset/Mme*`, `render/Mme*`; design docs are in `docs/mme/`. Index: [CLAUDE.md](../../CLAUDE.md).

- MME (docs/mme/mme_design.md; compatibility list docs/mme/compat_list.md): own .fx parser / preprocessor / IR in
  `asset/Mme*`, FXC SM5 wrappers `render/MmeCompiler` (object mode = host MRT), `render/MmeRuntime` (instances per
  (file, objectMode), targets, samplers, constant ring), `MmeScriptVM`, `MmeSemantics` (CONTROLOBJECT: missing object =
  bool false / items 0), passes `PassMme` (post chain), `PassMmeOffscreen` (DefaultEffect lists, MMD self-shadow),
  scene-pass object draws, PT / offline GI MME layer. Per-model choice None / Auto / File (characters None, stages Auto),
  post stack `mmeEffect=`, effect objects (`.x` + same-stem `.fx`, `--mme-object`). In the Auto workflow play scenes
  auto-load a required CONTROLOBJECT controller when its file exists (`asset/MmeAssign.cpp` `FindMmeControllerFile`,
  Ray-MMD files refused by `IsRayMmdControllerFile`; they are CONTROLOBJECT-visible but never drawn). Ray-MMD material files stay with the
  native PBR (Auto skips them; adding ray.x asks first). App-level controls: global MME switch `AppSettings::mmeEnabled`
  (ini `mmeEnabled=`, `--mme-global 0|1`; off = no MME object effect / no post stack / no effect objects, everywhere)
  and the separate global Ray-MMD material-source switch `AppSettings::rayMmdEnabled` (ini `rayMmdEnabled=`,
  `--ray-global 0|1`; off = every model's material source resolves to Default), plus workflow `AppSettings::mmeWorkflow`
  (ini `mmeWorkflow=manual|auto`, `--mme-workflow`; Auto "완전 자동" = every model always gets the automatic choices, ignoring the saved per-model ones,
  no suggestion toasts). `App::ResolveMmeChoice` / `ResolveMaterialChoice` centralise this (CLI `--mme-auto` /
  `--stage-mme` / `--mme-model` / `--material-source` still win; `--mme-global 0` wins over every MME choice,
  `--ray-global 0` over every material choice); the MME tab
  (app/UiMme.cpp, `--screen mme`) and the play-mode "화면 효과" side panel's MME · Ray-MMD tab (app/UiPlayPanel.cpp, a
  draft: nothing applies until 적용; the same panel's 효과 / 셰이더 tabs apply live, and its effect block is shared
  with the lobby's 세부 tab as `App::DrawScreenEffectControls`) edit the per-model choices, the post stack and the
  global switch. Compat harness: `python -I tools/mme/mme_compat_run.py
  [--only ranks] [--no-static] [--sheet-only]` over `captures/mme_lib` (git-ignored downloads: never execute anything
  there). Song packages: bundled stage + stage motion, audio versions, `bg.avi` / overlay video layers (`PassVideo`).
