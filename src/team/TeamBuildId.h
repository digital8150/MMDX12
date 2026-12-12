#pragma once
// Team Render build identity (docs/dev/team-render.md "Build identity"): "<MMDX12_VERSION>+<12 hex>".
// The hash covers MMDX12_SOURCE_ID (every source that builds into the app or is compiled by it at run time:
// tools/source_id.py, the same on every PC that builds the same tree) and the shader copy next to the exe (a local
// edit there changes what this PC renders). Workers and jobs match on this string, never on the version alone: two
// dev builds of one version can differ in any line of code.
#include <string>

namespace mmdx::team {

// Computed once per process (the shader folder hash takes a few milliseconds); thread-safe.
const std::string& BuildId();

} // namespace mmdx::team
