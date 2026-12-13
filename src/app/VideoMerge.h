#pragma once
// Sequential frame-exact merger for Team Render segments (docs/dev/team-render.md).
// Decodes each segment MP4 in order via Media Foundation IMFSourceReader and encodes once into the
// final MP4 with audio through VideoEncoder. Runs on a worker thread (no GPU, no ImGui).
#include "app/VideoEncoder.h"
#include <atomic>
#include <filesystem>
#include <string>
#include <vector>

namespace mmdx {

bool MergeVideoSegments(const std::vector<std::filesystem::path>& segments, const std::filesystem::path& output,
                        const VideoEncoder::Desc& desc, int expectedFrames, std::atomic<float>* progress,
                        std::atomic<bool>* cancel, std::string& error);

}  // namespace mmdx
