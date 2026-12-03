# Assets, animation and physics

`src/core`, `src/asset`, `src/anim`. Index: [CLAUDE.md](../../CLAUDE.md).

- `core`: logging, text encodings (Shift-JIS/UTF-16/UTF-8).
- `anim`: BoundMotion disables unkeyed IK targets when their links have FK-only rotation keys; explicit IK states win.
- `asset`: MVD import via LoadVmd magic sniffing (layer 0 only; `tools/mvd_test`); PMX/VMD parsers, image loading (stb with a WIC fallback, also from memory; a side over D3D12's 16384 texture limit is box-filtered down to it, `kMaxImageDimension`), `AssetLibrary`, `ModelImport`.
  - DDS (M5a / S11): `DdsLoader` decodes level 0 of a 2D DDS to RGBA8 (`LoadDdsLevel0`, the fallback path; of the
    block formats only BC1..BC3 / DXT1/3/5) and, for
    BC1/BC2/BC3/BC4/BC5/BC6H/BC7 (DX10 formats and the DXT1/DXT3/DXT5/ATI1/ATI2/BC4U/BC5U FourCCs),
    `LoadDdsCompressed` keeps the file's blocks and all its mips in a `CompressedImage` instead. `IsDdsCube` /
    `LoadDdsCube` handle `DDSCAPS2_CUBEMAP` files (six faces, +X -X +Y -Y +Z -Z) both as RGBA8 faces and compressed;
    `Dx12Context::UploadBatch::CreateTextureCompressed` / `CreateTextureCube` upload them as they are (no CPU decode,
    SRV format = the BC format; the model path uploads UNORM because the shaders apply `SrgbToLinear` themselves).
    `LoadImageWithCompressed` returns both forms from one file read: the model texture paths take the blocks and keep
    the RGBA8 copy only for the CPU checks (alpha test / toon ramp / thumbnails). BC7 and BC4/5/6H have no RGBA8
    decoder, so such a file's RGBA8 copy is empty and the GPU uses the blocks alone. glTF `MSFT_texture_dds` swaps a
    texture's image for the DDS one. Every model logs one `TEXTURES` line (count / RGBA8 / BCn / all-RGBA8 / saved);
    `tools/asset_probe --full` prints the same totals for the library and `tools/dds_test` checks the formats, mips,
    cube round trip and scans `library/`.
  - Unit songs: same-length dances in one song folder are the song's `SongAsset::parts` (byte-identical renamed copies
    merge, labels from the file names; `danceVmd` stays the primary part), ordered left to right on stage and with
    `centerPart` = the part closest to the group's middle in most samples (from `VmdProbe::stageX`, the sampled
    センター + 全ての親 X). Cameras: every candidate in `SongAsset::cameraVmds`; the default prefers plain MMD cameras over
    plugin ones ("Camera for FOVMOD", MME/MMM; "normal" wins); the lobby's song header offers the others when there are
    several (`songCamera=` ini, `App::SongAsChosen` applies it to every load). Play / Enter / the lobby video render go
    through `App::StartLobbyLoad`: >= 2 parts open the formation modal (`app/UiFormation.cpp`: slots, center, auto
    formation by part-label tokens, saved per song by dance file as `songFormationPart=` / `songFormationCenter=` ini lines); the cast loads into
    `ScenePackage::character` (the center: focus, spotlights, F framing) + `extraCharacters`, posed every frame as
    `SceneRuntime::extras` (the render benchmark's extras stay posed once).
  - `AssetLibrary` precedence: app overrides (`library_overrides.json` next to the exe, right-click on a card) > `mmdx.json`
    sidecars > folder names (characters/models, stages, songs/motions, several languages) > content. Several songs in one
    folder are split only when it also holds several audio files or cameras; audio/cameras are matched by length + file name.
    New installs get `assets/library_template` (characters/ stages/ songs/) copied into an empty library.
    Scan I/O: size / mtime come from the walk's `directory_entry` (no per-file stat calls). On a seek-penalty volume
    (`core/StorageInfo` `PathIncursSeekPenalty`, HDD) a `SequentialPrefetch` thread reads the to-probe files in path
    order while the probes still parse in parallel behind it; SSDs / unknown keep the plain parallel probes.
    `MMDX12_SCAN_IO=seq|par` forces a mode; the log's `library scan: storage ...` line says which ran.
  - `RestPose` (asset/RestPose.h): `LoadModelFile` turns a native PMX/PMD *character* whose upper arms rest above 20 deg below horizontal
    (T-pose: the Project Sekai rips; every other library model measures 28..43 deg) down to MMD's 38 deg A-pose, because VMD rotations
    are relative to the rest pose. Rotates the 腕 subtree (+ IK bones chasing it) about the shoulder: bone positions, vertices (linear
    blend by the chain's weight share), vertex morphs, rigid bodies, joints (follow body B), tail / fixed / local axes. VMD and bone
    morph data stay valid (MMD bone frames are world-aligned). Stages / props / glTF-FBX imports (own `ToMmdArmPose`) are untouched.
  - `ModelImport`: `LoadModelFile(path, role)` reads PMX natively and converts glTF/GLB/VRM (cgltf) and FBX/OBJ (ufbx) into a
    `PmxModel` via `ImpScene` (ImportScene.h). Characters: humanoid map (VRM table or name dictionary) -> MMD bone names,
    synthesised センター/グルーブ + leg IK, arms re-posed to 38 deg (MMD A-pose), morph aliases (あいうえお, まばたき); no physics.
    Stages: baked, one root bone, moved onto their main floor when nothing is under the origin (`ModelRole::Prop`: baked,
    not moved — studio props). Embedded textures live in
    `PmxModel::embeddedTextures`. Test assets: `captures/testlib` (messy layout) and `captures/assets_dl` (three.js/Khronos/VRM samples).
- `anim`: `ModelInstance` (bones, append, IK, morphs) and `Motion` (VMD Bezier evaluation, camera).
  - `PhysicsWorld` (Bullet, `Physics.cpp` only) runs between the before- and after-physics bones in `UpdatePose(dt)`.
    Only the character enables it. `App::UpdateScene` derives dt from the motion clock and resets the bodies on seeks/loops.
    `SetGravity` (m/s^2 along a direction; the world runs x 10) and `SetWind` set the environment (default 9.8 down,
    no wind); `Reset` settles the bodies in both (gusts held) and sets the wind's gust clock (`ResetPhysics(windClock)`).
