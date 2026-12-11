#pragma once
// The folder that holds user-installed content (shader / effect / world / screen packs, the stage store's
// stages/, ...). Normally the executable's folder; a Team Render segment child points it at the job's
// materialized content root (docs/dev/team-render.md). App files (shaders/, assets/, cache/, SDK DLLs, the
// ini, the updater) keep using ExecutableDir().
#include <filesystem>

namespace mmdx {

std::filesystem::path ContentDir();
// Empty = back to the default (ExecutableDir()). Set once at startup, before anything reads ContentDir().
void SetContentDirOverride(const std::filesystem::path& dir);

} // namespace mmdx
