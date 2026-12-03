# AGENTS.md

MMDX12: a Windows Direct3D 12 MikuMikuDance client (C++20). The project guide is [CLAUDE.md](CLAUDE.md): read it
first; it applies to every agent. It is a short index: the detail is in `docs/dev/`, read only for the area your task
touches.

## Running MMDX12.exe from the CLI
Before the first launch, read [docs/dev/cli.md](docs/dev/cli.md) ("Running MMDX12.exe from the CLI") and follow it
literally. In short:
- Launch only through `tools/run_capture.py`, never `MMDX12.exe` directly.
- A scene capture needs `--character <s> --song <s> --autoplay`.
- One window at a time, and tell the user before a batch.
- Never delete `<build>/bin/cache/library_result.json`.
- Read `[E]` / `[W]` in `<build>/bin/mmdx12.log` after every run.
