#include "anim/PhysicsTrack.h"
#include <windows.h>
#include <compressapi.h>
#include <DirectXMath.h>
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace mmdx {

using namespace DirectX;

namespace {

constexpr char kMagic[4] = {'M', 'M', 'P', 'T'};
constexpr uint32_t kVersion = 1;      // raw records (still read)
constexpr uint32_t kVersionPacked = 2; // written: see WritePhysicsTrack
constexpr size_t kHeaderBytes = 4 + 4 + 4 + 4 + 4;  // magic, version, start, end, modelCount
constexpr size_t kResultBytes = 4 + 1 + 16 * 4;     // int32 bone, uint8 mode2, 16 float32
constexpr int32_t kMaxFrames = 10'000'000;
constexpr uint32_t kMaxModels = 4096;
constexpr uint32_t kMaxResultsPerFrame = 65536;
constexpr uint64_t kMaxBodyBytes = 1ull << 30;      // decompressed payload
constexpr uint64_t kMaxDecodedBytes = 2ull << 30;   // all frames of all models, in memory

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

// Windows Compression API (XPRESS + Huffman): fast, no extra dependency.
bool PackBytes(const std::string& in, std::string& out) {
    COMPRESSOR_HANDLE h = nullptr;
    if (!CreateCompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &h)) return false;
    SIZE_T need = 0;
    ::Compress(h, in.data(), in.size(), nullptr, 0, &need);
    out.resize(need ? need : in.size() + 1024);
    SIZE_T got = 0;
    const bool ok = ::Compress(h, in.data(), in.size(), out.data(), out.size(), &got) != FALSE;
    CloseCompressor(h);
    if (!ok) return false;
    out.resize(got);
    return true;
}

bool UnpackBytes(std::string_view in, size_t rawSize, std::string& out) {
    DECOMPRESSOR_HANDLE h = nullptr;
    if (!CreateDecompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &h)) return false;
    out.resize(rawSize);
    SIZE_T got = 0;
    const bool ok = ::Decompress(h, in.data(), in.size(), out.data(), out.size(), &got) != FALSE;
    CloseDecompressor(h);
    return ok && got == rawSize;
}

// Quantized rigid transforms (version 2, kind 0). A recorded world matrix is a rotation plus a translation (Bullet
// rigid bodies, row-vector layout); it is stored as a unit quaternion (4 x int32, steps of 1/8192) and a translation in
// 1/1024 units (3 x int32). Worst error: about 2.5e-4 rad and 5e-4 units (0.04 mm), far below a pixel at any framing.
// Finer steps barely change the size: what remains is the motion itself (measured on a 5-model song: 36 MB vs 361 raw).
constexpr float kQuatScale = 8192.0f;
constexpr float kPosScale = 1024.0f;
constexpr float kRigidTolerance = 2e-3f;   // a matrix that does not come back within this is not rigid: stored raw

struct QuantPose {
    int32_t v[7];   // qx qy qz qw tx ty tz
};

// Non-finite or out-of-range components quantize to 0: QuantizesWell then keeps that model raw.
int32_t Round(float f) { return std::fabs(f) < 2.0e9f ? (int32_t)std::lround((double)f) : 0; }

QuantPose Quantize(const XMFLOAT4X4& m, const QuantPose* prev) {
    XMFLOAT4 q;
    XMStoreFloat4(&q, XMQuaternionNormalize(XMQuaternionRotationMatrix(XMLoadFloat4x4(&m))));
    float c[4] = {q.x, q.y, q.z, q.w};
    // Stay on the previous frame's hemisphere (q and -q are the same rotation) so the stream stays smooth.
    if (prev) {
        const double dot = (double)c[0] * prev->v[0] + (double)c[1] * prev->v[1] + (double)c[2] * prev->v[2] +
                           (double)c[3] * prev->v[3];
        if (dot < 0)
            for (float& x : c) x = -x;
    }
    QuantPose out;
    for (int k = 0; k < 4; ++k) out.v[k] = Round(c[k] * kQuatScale);
    out.v[4] = Round(m._41 * kPosScale);
    out.v[5] = Round(m._42 * kPosScale);
    out.v[6] = Round(m._43 * kPosScale);
    return out;
}

XMFLOAT4X4 Dequantize(const QuantPose& p, bool withTranslation) {
    const XMVECTOR q = XMQuaternionNormalize(XMVectorSet((float)p.v[0] / kQuatScale, (float)p.v[1] / kQuatScale,
                                                         (float)p.v[2] / kQuatScale, (float)p.v[3] / kQuatScale));
    XMFLOAT4X4 m;
    XMStoreFloat4x4(&m, XMMatrixRotationQuaternion(q));
    if (withTranslation) {
        m._41 = (float)p.v[4] / kPosScale;
        m._42 = (float)p.v[5] / kPosScale;
        m._43 = (float)p.v[6] / kPosScale;
    }
    return m;
}

// Whether `m` comes back from its quantized pose within kRigidTolerance (mode-2 results: rotation only, the replay
// takes their translation from the animation).
bool QuantizesWell(const XMFLOAT4X4& m, const QuantPose& p, bool mode2) {
    const XMFLOAT4X4 r = Dequantize(p, !mode2);
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            if (mode2 && i == 3) continue;
            if (!(std::fabs(r.m[i][j] - m.m[i][j]) <=
                  kRigidTolerance * (i == 3 ? std::max(1.0f, std::fabs(m.m[i][j])) : 1.0f)))
                return false;
        }
    return true;
}

void PutVarint(std::string& dst, int64_t v) {
    uint64_t z = ((uint64_t)v << 1) ^ (uint64_t)(v >> 63);   // zigzag
    while (z >= 0x80) {
        dst.push_back((char)(uint8_t)(z | 0x80));
        z >>= 7;
    }
    dst.push_back((char)(uint8_t)z);
}

bool GetVarint(std::string_view src, size_t& pos, int64_t& v) {
    uint64_t z = 0;
    for (int shift = 0; shift < 64; shift += 7) {
        if (pos >= src.size()) return false;
        const uint8_t b = (uint8_t)src[pos++];
        z |= (uint64_t)(b & 0x7F) << shift;
        if (!(b & 0x80)) {
            v = (int64_t)(z >> 1) ^ -(int64_t)(z & 1);
            return true;
        }
    }
    return false;
}

// Integer prediction along a stream: 2 * previous - the one before (frame 0: 0, frame 1: previous).
int64_t PredictInt(const int32_t* s, size_t f) {
    if (f == 0) return 0;
    if (f == 1) return s[0];
    return 2 * (int64_t)s[f - 1] - (int64_t)s[f - 2];
}

}  // namespace

// Version 1 layout (the body every version describes): per model, per frame: uint32 count, then count records of
// int32 bone, uint8 mode2, float[16] world.
[[maybe_unused]] static bool WriteRawTrack(const PhysicsTrack& track, std::string& bytes);
static bool ReadRawTrack(std::string_view bytes, PhysicsTrack& track, std::string& err);

// Version 2 (written): magic, version, uint64 packed size, uint64 unpacked size, then XPRESS-Huffman data of
//   int32 start, int32 end, uint32 modelCount, then per model:
//     uint32 kind = 0 (every frame lists the same bones in the same order and every matrix is a rigid transform):
//       uint32 boneCount, boneCount x (int32 bone, uint8 mode2), then per bone, per component (qx qy qz qw, then
//       tx ty tz unless mode2), the quantized values of all frames (QuantPose) as zigzag varints of the residual
//       against PredictInt;
//     uint32 kind = 1: the model's frames as in version 1 (exact floats).
// Lossy for kind 0 (see kQuatScale / kPosScale); every PC replays the same decoded values, so segments still agree.
bool WritePhysicsTrack(const PhysicsTrack& track, std::string& bytes) {
    bytes.clear();
    if (track.start < 0 || track.end < track.start) return false;
    const size_t frameCount = (size_t)(track.end - track.start);
    if (frameCount > (size_t)kMaxFrames || track.frames.size() > kMaxModels) return false;
    std::string body;
    AppendPod<int32_t>(body, (int32_t)track.start);
    AppendPod<int32_t>(body, (int32_t)track.end);
    AppendPod<uint32_t>(body, (uint32_t)track.frames.size());
    for (const auto& modelFrames : track.frames) {
        if (modelFrames.size() != frameCount) return false;
        bool uniform = frameCount > 0;
        for (size_t f = 1; f < frameCount && uniform; ++f) {
            const auto& a = modelFrames[0];
            const auto& b = modelFrames[f];
            if (a.size() != b.size()) uniform = false;
            for (size_t i = 0; i < a.size() && uniform; ++i)
                uniform = a[i].bone == b[i].bone && a[i].mode2 == b[i].mode2;
        }
        if (uniform && modelFrames[0].size() > kMaxResultsPerFrame) return false;
        if (!uniform) {
            AppendPod<uint32_t>(body, 1u);
            for (const auto& frameResults : modelFrames) {
                if (frameResults.size() > kMaxResultsPerFrame) return false;
                AppendPod<uint32_t>(body, (uint32_t)frameResults.size());
                for (const PhysicsWorld::BoneResult& r : frameResults) {
                    AppendPod<int32_t>(body, (int32_t)r.bone);
                    AppendPod<uint8_t>(body, r.mode2 ? 1u : 0u);
                    AppendPod(body, r.world.m);
                }
            }
            continue;
        }
        const auto& first = modelFrames[0];
        const size_t bones = first.size();
        // Quantize every pose; a matrix that is not a rigid transform sends the whole model down the raw path.
        std::vector<int32_t> streams(bones * 7 * frameCount);   // [bone][component][frame]
        bool rigid = true;
        for (size_t b = 0; b < bones && rigid; ++b) {
            QuantPose prev{};
            for (size_t f = 0; f < frameCount; ++f) {
                const PhysicsWorld::BoneResult& r = modelFrames[f][b];
                const QuantPose qp = Quantize(r.world, f ? &prev : nullptr);
                if (!QuantizesWell(r.world, qp, r.mode2)) {
                    rigid = false;
                    break;
                }
                for (int k = 0; k < 7; ++k) streams[(b * 7 + k) * frameCount + f] = qp.v[k];
                prev = qp;
            }
        }
        if (!rigid) {
            AppendPod<uint32_t>(body, 1u);
            for (const auto& frameResults : modelFrames) {
                AppendPod<uint32_t>(body, (uint32_t)frameResults.size());
                for (const PhysicsWorld::BoneResult& r : frameResults) {
                    AppendPod<int32_t>(body, (int32_t)r.bone);
                    AppendPod<uint8_t>(body, r.mode2 ? 1u : 0u);
                    AppendPod(body, r.world.m);
                }
            }
            continue;
        }
        AppendPod<uint32_t>(body, 0u);
        AppendPod<uint32_t>(body, (uint32_t)bones);
        for (const PhysicsWorld::BoneResult& r : first) {
            AppendPod<int32_t>(body, (int32_t)r.bone);
            AppendPod<uint8_t>(body, r.mode2 ? 1u : 0u);
        }
        for (size_t b = 0; b < bones; ++b) {
            const int comps = first[b].mode2 ? 4 : 7;
            for (int k = 0; k < comps; ++k) {
                const int32_t* st = &streams[(b * 7 + k) * frameCount];
                for (size_t f = 0; f < frameCount; ++f) PutVarint(body, (int64_t)st[f] - PredictInt(st, f));
            }
        }
    }
    std::string packed;
    if (!PackBytes(body, packed)) return false;
    bytes.append(kMagic, sizeof(kMagic));
    AppendPod<uint32_t>(bytes, kVersionPacked);
    AppendPod<uint64_t>(bytes, (uint64_t)packed.size());
    AppendPod<uint64_t>(bytes, (uint64_t)body.size());
    bytes += packed;
    return true;
}

bool ReadPhysicsTrack(std::string_view bytes, PhysicsTrack& track, std::string& err) {
    track = {};
    err.clear();
    uint32_t version = 0;
    size_t pos = sizeof(kMagic);
    if (bytes.size() < sizeof(kMagic) + 4 || std::memcmp(bytes.data(), kMagic, sizeof(kMagic)) != 0 ||
        !ReadPod(bytes, pos, version)) {
        err = "PhysicsTrack bad magic";
        return false;
    }
    if (version == kVersion) return ReadRawTrack(bytes, track, err);
    if (version != kVersionPacked) {
        err = "PhysicsTrack unsupported version";
        return false;
    }
    uint64_t packedSize = 0, rawSize = 0;
    if (!ReadPod(bytes, pos, packedSize) || !ReadPod(bytes, pos, rawSize) || bytes.size() - pos != packedSize ||
        rawSize > kMaxBodyBytes) {
        err = "PhysicsTrack truncated header";
        return false;
    }
    std::string body;
    if (!UnpackBytes(bytes.substr(pos), (size_t)rawSize, body)) {
        err = "PhysicsTrack cannot decompress";
        return false;
    }
    std::string_view b = body;
    size_t p = 0;
    int32_t start = 0, end = 0;
    uint32_t modelCount = 0;
    if (!ReadPod(b, p, start) || !ReadPod(b, p, end) || !ReadPod(b, p, modelCount) || start < 0 || end < start ||
        end - start > kMaxFrames || modelCount > kMaxModels) {
        err = "PhysicsTrack invalid header";
        return false;
    }
    const size_t frameCount = (size_t)(end - start);
    track.start = start;
    track.end = end;
    track.frames.resize(modelCount);
    const auto fail = [&](const char* m) {
        err = m;
        track = {};
        return false;
    };
    uint64_t decoded = 0;
    for (uint32_t m = 0; m < modelCount; ++m) {
        uint32_t kind = 0;
        if (!ReadPod(b, p, kind) || kind > 1) return fail("PhysicsTrack invalid model kind");
        decoded += (uint64_t)frameCount * sizeof(std::vector<PhysicsWorld::BoneResult>);
        if (decoded > kMaxDecodedBytes) return fail("PhysicsTrack too large");
        // every raw frame holds at least its count: nothing is allocated for frames the payload cannot hold
        if (kind == 1 && (uint64_t)frameCount * sizeof(uint32_t) > b.size() - p)
            return fail("PhysicsTrack truncated frame");
        auto& modelFrames = track.frames[m];
        modelFrames.resize(frameCount);
        if (kind == 1) {
            for (size_t f = 0; f < frameCount; ++f) {
                uint32_t count = 0;
                if (!ReadPod(b, p, count) || count > kMaxResultsPerFrame) return fail("PhysicsTrack invalid frame");
                if (b.size() - p < (uint64_t)count * kResultBytes) return fail("PhysicsTrack truncated frame");
                decoded += (uint64_t)count * sizeof(PhysicsWorld::BoneResult);
                if (decoded > kMaxDecodedBytes) return fail("PhysicsTrack too large");
                auto& out = modelFrames[f];
                out.resize(count);
                for (uint32_t i = 0; i < count; ++i) {
                    int32_t bone = 0;
                    uint8_t mode2 = 0;
                    ReadPod(b, p, bone);
                    ReadPod(b, p, mode2);
                    ReadPod(b, p, out[i].world.m);
                    if (mode2 > 1) return fail("PhysicsTrack invalid mode2 flag");
                    out[i].bone = bone;
                    out[i].mode2 = mode2 != 0;
                }
            }
            continue;
        }
        uint32_t bones = 0;
        if (!ReadPod(b, p, bones) || bones > kMaxResultsPerFrame || b.size() - p < (uint64_t)bones * 5)
            return fail("PhysicsTrack invalid bone list");
        std::vector<PhysicsWorld::BoneResult> layout(bones);
        for (auto& r : layout) {
            int32_t bone = 0;
            uint8_t mode2 = 0;
            ReadPod(b, p, bone);
            ReadPod(b, p, mode2);
            if (mode2 > 1) return fail("PhysicsTrack invalid mode2 flag");
            r.bone = bone;
            r.mode2 = mode2 != 0;
        }
        // a quantized bone needs at least 4 varint bytes a frame
        if ((uint64_t)bones * frameCount * 4 > b.size() - p) return fail("PhysicsTrack truncated poses");
        decoded += (uint64_t)bones * frameCount * sizeof(PhysicsWorld::BoneResult);
        if (decoded > kMaxDecodedBytes) return fail("PhysicsTrack too large");
        for (size_t f = 0; f < frameCount; ++f) modelFrames[f] = layout;
        std::vector<int32_t> st(frameCount);
        std::vector<QuantPose> poses(frameCount);
        for (uint32_t k = 0; k < bones; ++k) {
            const int comps = layout[k].mode2 ? 4 : 7;
            for (int c = 0; c < 7; ++c) {
                if (c >= comps) {
                    for (size_t f = 0; f < frameCount; ++f) poses[f].v[c] = 0;
                    continue;
                }
                for (size_t f = 0; f < frameCount; ++f) {
                    int64_t r = 0;
                    if (!GetVarint(b, p, r)) return fail("PhysicsTrack truncated poses");
                    const int64_t predicted = PredictInt(st.data(), f);
                    if (r < INT32_MIN - predicted || r > INT32_MAX - predicted)
                        return fail("PhysicsTrack invalid pose");
                    const int64_t v = r + predicted;
                    st[f] = (int32_t)v;
                    poses[f].v[c] = st[f];
                }
            }
            for (size_t f = 0; f < frameCount; ++f) modelFrames[f][k].world = Dequantize(poses[f], comps == 7);
        }
    }
    if (p != b.size()) return fail("PhysicsTrack trailing bytes");
    return true;
}

[[maybe_unused]] static bool WriteRawTrack(const PhysicsTrack& track, std::string& bytes) {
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

static bool ReadRawTrack(std::string_view bytes, PhysicsTrack& track, std::string& err) {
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
