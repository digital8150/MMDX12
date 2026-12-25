# Scripted UI input (`--ui-script`)

Command reference; launch rules are in [cli.md](cli.md). Index: [CLAUDE.md](../../CLAUDE.md).

- Scripted UI input: `--ui-script file.txt` (lines `<frame> <command> [args]`: move/down/up/click/dblclick/wheel/key,
  `capture <png>`, `text <chars>`, `mod ctrl|shift down|up`, `studiostate` logs a `STUDIOSTATE` line,
  `mmeglobal 0|1` / `rayglobal 0|1` set the saved MME / Ray-MMD switches, `mmeworkflow auto|manual` the workflow,
  and `mmestate` logs a `MMESTATE` line (switch, Ray-MMD switch, workflow, per loaded model: id, resolved MME mode, resolved material ray 0|1),
  `fxpanel <open|close> [effects|shader|mme]` opens / closes the play-mode 화면 효과 side panel on a tab,
  `videorange <all|start end>` sets the lobby video render dialog's range (timecodes or seconds),
  `rendershutdown 0|1` / `rendershutdownanswer <cancel|now>` drive "완료 후 시스템 종료" (automated runs: a 3 s countdown and a `SYSTEM SHUTDOWN dry run` log line, never a real shutdown),
  `studioexport`/`studioimport <vmd>` and `studiovpdexport`/`studiovpdimport <vpd>` skip the file dialogs; pose editing:
  `studiobone <name>` clicks that bone's joint, `studiogizmo <x|y|z|yz|zx|xy|rx|ry|rz> <dx> <dy> [steps]` drags a gizmo
  part; arm rest-pose correction is `studiorestpose <deg> [both|left|right]` (selected model, one undo step) and
  `studiorestposeanswer <accept|keep> [deg]` (presses the import modal's button); a VMD import onto a model / camera that already has keys of the file's kinds asks "병합 / 비우고 불러오기 / 취소" first
  (`app/UiStudioImport.cpp`; replace clears the model's bone / morph / IK / visibility keys, or only the camera tracks the
  file brings; more VMDs arriving meanwhile queue behind it) and `studioimportanswer <merge|replace|cancel>` presses its
  buttons (`studiostate` logs `STUDIOIMPORT`); `studiostate` also logs `STUDIOPOSE`, `STUDIOPROJ` (including `aspect=`) and one `STUDIOMODEL` line per model). Projects/models
  without dialogs: `studionew`, `studiosave`/`studioopen <file>`, `studioautosave`, `studioadd <character|stage|prop> <file>`,
  `studioaddlib <character|stage> <substr>`, `studiosong <substr>`, `studioaudio <file|none> [offset]`, `studioaudiolock 0|1` (the audio position lock: the lane's lock button / the audio menu switch, saved as the project's `"audio"."locked"`; `STUDIOPROJ` logs `audioLocked=`),
  `studiobgvideo <file|none>`, `studiobgvideoopt <offsetSeconds> <asBackground 0|1>`,
  `studioselect`/`studioremove <index>`, `studioreplace <index> <file>` / `studioreplacelib <index> <substr>` (swap a model's file), `studiorename <text>`, `studiomaterial <default|ray> [emd path]` (PBR material source of the selected model), `studioattach <parent|-1> <bone|-> tx ty tz rx ry rz s`,
  `studioaspect <w:h>` (frame aspect preset, e.g. `9:16`, `16:9`, `2.39:1`), `studiorenderer <raster|rt|pt|gi>` (viewport renderer),
  `studioviewport <50|67|100> [none|dlss|fsr|xess] [off|2|3|4]` (viewport resolution, upscaler, frame generation; `studiostate` logs a
  `STUDIOLOOK` line: the project's effects | what the renderer runs),
  `studioautokey 0|1` (the auto-key switch: default off, remembered as ini `studioAutoKey=`, scripted runs start off),
  `studioribbon <home|anim|camera|light|render|view>` / `studioribbon collapse 0|1` (ribbon tab / fold;
  `studiostate` logs a `STUDIORIBBON tab=<id> collapsed=<0|1>` line),
  `studiogravity <acceleration> [x y z]` / `studiowind <strength> [gust frequency jitter [x z]]` (the physics popup's
  undoable edits; `studiostate` logs a `STUDIOPHYSICS` line).
  Drag and drop: `drop <file>[|<file>...]` injects a drop path list (models → characters/props, `.vmd`/`.vpd` onto
  the selected / single new model, audio, `.mmdxproj`; `|` separates paths so they may contain spaces).
  Focus: `studiofocus <frame> <auto|target|manual> [model index|distance] [aperture] [transition] [head|upper|center]`
  upserts a focus key (`studiostate` logs a `STUDIOFOCUS` line: distance, aperture, subject).
  Lighting rig: `studiolight <vmd|preset|custom> [presetIndex] [spotCount] [keyOverride 0|1]` sets the studio's
  lighting source (+ demo spots / key override; `studiostate` logs them), `studiokeyspot <spotIndex> [frame]` keys
  that spot's values through the ordinary undoable insert.
  Effect stack: `studioeffect <add <pack id>|remove <index>|enable <index> 0|1>`, `studioeffectkey <index> <param key> <frame> <value> [stepped]` (`studiostate` logs `STUDIOEFFECT`).
  World entities: `studioworld <add <pack id>|remove <index>|enable <index> 0|1|place <index> tx ty tz rx ry rz s>`, `studioworldkey <index> <param key> <frame> <value> [stepped]` (`studiostate` logs `STUDIOWORLD`).
  While a script runs, real mouse/keyboard input is ignored.
  Frames count like `--frames`. Use it to click through editor features headlessly (examples: `captures/studio/t*.txt`).
