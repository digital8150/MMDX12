#include "anim/PhysicsTrack.h"
#include <cstdint>
#include <cstring>

namespace mmdx {

namespace {

constexpr char kMagic[4] = {'M', 'M', 'P', 'T'};
constexpr uint32_t kVersion = 1;
constexpr size_t kHeaderBytes = 4 + 4 + 4 + 4 + 4;  // magic, version, start, end, modelCount
constexpr size_t kResultBytes = 4 + 1 + 16 * 4;     // int32 bone, uint8 mode2, 16 float32
constexpr int32_t kMaxFrames = 10'000'000;
constexpr uint32_t kMaxModels = 4096;
constexpr uint32_t kMaxResultsPerFrame = 65536;

template <typename T>
void AppendPod(std::string& dst, const T& v) {
    const size_t pos = dst.size();
    dst.resize(pos + sizeof(T));
    std::memcpy(dst.data() + pos, &v, sizeof(T));
}

template <typename T>
bool ReadPod(std::string_view src, size_t& pos, T& out) {
    if (src.size() - pos < sizeof(T)) return false;
    std::memcpy(&out, src.data() + pos, sizeof(T));
    pos += sizeof(T);
    return true;
}

}  // namespace

bool WritePhysicsTrack(const PhysicsTrack& track, std::string& bytes) {
    bytes.clear();
    if (track.start < 0 || track.end < track.start) return false;
    const size_t frameCount = (size_t)(track.end - track.start);
    if (frameCount > (size_t)kMaxFrames) return false;
    if (track.frames.size() > kMaxModels) return false;

    size_t totalBytes = kHeaderBytes;
    for (const auto& modelFrames : track.frames) {
        if (modelFrames.size() != frameCount) return false;
        for (const auto& frameResults : modelFrames) {
            if (frameResults.size() > kMaxResultsPerFrame) return false;
            totalBytes += sizeof(uint32_t) + frameResults.size() * kResultBytes;
        }
    }

    bytes.reserve(totalBytes);
    bytes.append(kMagic, sizeof(kMagic));
    AppendPod<uint32_t>(bytes, kVersion);
    AppendPod<int32_t>(bytes, (int32_t)track.start);
    AppendPod<int32_t>(bytes, (int32_t)track.end);
    AppendPod<uint32_t>(bytes, (uint32_t)track.frames.size());

    for (const auto& modelFrames : track.frames) {
        for (const auto& frameResults : modelFrames) {
            AppendPod<uint32_t>(bytes, (uint32_t)frameResults.size());
            for (const PhysicsWorld::BoneResult& r : frameResults) {
                AppendPod<int32_t>(bytes, (int32_t)r.bone);
                AppendPod<uint8_t>(bytes, r.mode2 ? 1u : 0u);
                static_assert(sizeof(r.world.m) == 16 * sizeof(float));
                AppendPod(bytes, r.world.m);
            }
        }
    }
    return true;
}

bool ReadPhysicsTrack(std::string_view bytes, PhysicsTrack& track, std::string& err) {
    track = {};
    err.clear();
    if (bytes.size() < kHeaderBytes) {
        err = "PhysicsTrack truncated header";
        return false;
    }
    if (std::memcmp(bytes.data(), kMagic, sizeof(kMagic)) != 0) {
        err = "PhysicsTrack bad magic";
        return false;
    }
    size_t pos = sizeof(kMagic);
    uint32_t version = 0;
    int32_t start = 0;
    int32_t end = 0;
    uint32_t modelCount = 0;
    if (!ReadPod(bytes, pos, version) || !ReadPod(bytes, pos, start) || !ReadPod(bytes, pos, end) ||
        !ReadPod(bytes, pos, modelCount)) {
        err = "PhysicsTrack truncated header";
        return false;
    }
    if (version != kVersion) {
        err = "PhysicsTrack unsupported version";
        return false;
    }
    if (start < 0 || end < start || (end - start) > kMaxFrames) {
        err = "PhysicsTrack invalid frame range";
        return false;
    }
    if (modelCount > kMaxModels) {
        err = "PhysicsTrack invalid model count";
        return false;
    }
    const uint64_t frameCount = (uint64_t)(end - start);
    const uint64_t minPayload = (uint64_t)modelCount * frameCount * sizeof(uint32_t);
    if (bytes.size() - pos < minPayload) {
        err = "PhysicsTrack truncated payload";
        return false;
    }

    track.start = start;
    track.end = end;
    track.frames.resize(modelCount);
    for (uint32_t m = 0; m < modelCount; ++m) {
        auto& modelFrames = track.frames[m];
        modelFrames.resize((size_t)frameCount);
        for (uint64_t f = 0; f < frameCount; ++f) {
            uint32_t count = 0;
            if (!ReadPod(bytes, pos, count)) {
                err = "PhysicsTrack truncated frame header";
                track = {};
                return false;
            }
            if (count > kMaxResultsPerFrame) {
                err = "PhysicsTrack result count exceeds limit";
                track = {};
                return false;
            }
            const uint64_t needed = (uint64_t)count * kResultBytes;
            if (bytes.size() - pos < needed) {
                err = "PhysicsTrack truncated frame results";
                track = {};
                return false;
            }
            auto& out = modelFrames[(size_t)f];
            out.resize(count);
            for (uint32_t i = 0; i < count; ++i) {
                int32_t bone = 0;
                uint8_t mode2 = 0;
                if (!ReadPod(bytes, pos, bone) || !ReadPod(bytes, pos, mode2) ||
                    !ReadPod(bytes, pos, out[i].world.m)) {
                    err = "PhysicsTrack truncated bone result";
                    track = {};
                    return false;
                }
                if (mode2 > 1) {
                    err = "PhysicsTrack invalid mode2 flag";
                    track = {};
                    return false;
                }
                out[i].bone = bone;
                out[i].mode2 = (mode2 != 0);
            }
        }
    }
    if (pos != bytes.size()) {
        err = "PhysicsTrack trailing bytes";
        track = {};
        return false;
    }
    return true;
}

}  // namespace mmdx
