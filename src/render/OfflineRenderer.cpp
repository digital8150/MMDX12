// Offline GI renderer (see src/render/OfflineRenderer.h for the design and dispatch order).
#include "render/OfflineRenderer.h"
#include "render/BloomFft.h"
#include "render/Renderer.h"
#include "render/MmeRuntime.h"
#include "render/PassCommon.h"
#include "render/GpuModel.h"
#include "asset/ImageLoader.h"
#include "render/ShaderPack.h"
#include "render/PtPackVariants.h"
#include "render/PackTextures.h"
#include "render/RayTracing.h"
#include "render/Passes.h"
#include "core/Log.h"
#include "core/TextUtil.h"
#include <directx/d3dx12.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include <vector>

namespace mmdx {

namespace {

constexpr uint32_t kSlots = Dx12Context::kFramesInFlight;
constexpr uint32_t kLightBytes = Renderer::kMaxPunctualLights * sizeof(GpuLight);
constexpr uint32_t kFogBytes = Renderer::kMaxFogVolumes * sizeof(GpuFogVolume);
constexpr uint32_t kMediumBytes = sizeof(GpuMedium);   // S9c: one element, the frame's in-path medium
constexpr uint32_t kLightCdfBytes = kLightCdfMax * sizeof(float);   // S7a: the image's light pick CDF (one slot)
// S7b: the image's gobo table (one GpuGobo per punctual light, read through the bindless buffer table)
constexpr uint32_t kGoboBytes = Renderer::kMaxPunctualLights * sizeof(GpuGobo);
constexpr uint32_t kEdgeIterations = 64;   // outline layers averaged for DoF / motion blur
constexpr float kConvolutionBloomGain = 6.0f;        // as the real-time convolution bloom output
constexpr float kConvolutionBloomIntensity = 0.12f;  // CSFinalize multiplier of the convolved bloom  // outline layers averaged for motion blur / depth of field
constexpr float kLensScale = 0.007f;       // lens radius / focus distance (~8 px background blur at 1080p)
// S9c: medium scattering events per GI path (GpuMedium::maxEvents); past it a segment is handled by transmittance only.
constexpr uint32_t kOfflineMediumEvents = 32;

float Halton(uint32_t index, uint32_t base) {
    float f = 1.0f, r = 0.0f;
    while (index > 0) {
        f /= (float)base;
        r += f * (float)(index % base);
        index /= base;
    }
    return r;
}

// Uniform unit-disk sample (concentric map), same as offline_gi.hlsl ConcentricDisk.
void ConcentricDisk(float u, float v, float& x, float& y) {
    const float ox = u * 2.0f - 1.0f, oy = v * 2.0f - 1.0f;
    x = y = 0.0f;
    if (ox == 0.0f && oy == 0.0f) return;
    float r, phi;
    if (std::fabs(ox) > std::fabs(oy)) {
        r = ox;
        phi = 0.78539816f * (oy / ox);
    } else {
        r = oy;
        phi = 1.57079633f - 0.78539816f * (ox / oy);
    }
    x = r * std::cos(phi);
    y = r * std::sin(phi);
}

const D3D12_INPUT_ELEMENT_DESC kMmdLayout[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"BLENDINDICES", 0, DXGI_FORMAT_R16G16B16A16_UINT, 0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"BLENDWEIGHT", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 40, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT, 0, 56, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"TEXCOORD", 2, DXGI_FORMAT_R32G32B32_FLOAT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"TEXCOORD", 3, DXGI_FORMAT_R32G32B32_FLOAT, 2, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"TEXCOORD", 4, DXGI_FORMAT_R32G32B32_FLOAT, 3, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},   // GpuSdef
    {"TEXCOORD", 5, DXGI_FORMAT_R32G32B32_FLOAT, 3, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"TEXCOORD", 6, DXGI_FORMAT_R32G32B32_FLOAT, 3, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"TEXCOORD", 7, DXGI_FORMAT_R32_FLOAT, 3, 36, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"TEXCOORD", 8, DXGI_FORMAT_R32G32B32A32_FLOAT, 4, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},   // GpuAddUv
    {"TEXCOORD", 9, DXGI_FORMAT_R32G32B32A32_FLOAT, 4, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
};

bool CreateRootSignature(ID3D12Device* device, const CD3DX12_ROOT_SIGNATURE_DESC& desc,
                         ComPtr<ID3D12RootSignature>& out, const char* what) {
    ComPtr<ID3DBlob> blob, err;
    if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, &err))) {
        LOG_ERROR("%s: root signature serialization failed: %s", what,
                  err ? (const char*)err->GetBufferPointer() : "");
        return false;
    }
    return CheckHr(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                               IID_PPV_ARGS(&out)),
                   what);
}

ComPtr<ID3D12Resource> CreateMappedUpload(ID3D12Device* device, uint64_t bytes, uint8_t** mapped, const wchar_t* name) {
    D3D12_HEAP_PROPERTIES upload{D3D12_HEAP_TYPE_UPLOAD};
    CD3DX12_RESOURCE_DESC desc = CD3DX12_RESOURCE_DESC::Buffer(bytes);
    ComPtr<ID3D12Resource> res;
    if (!CheckHr(device->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &desc,
                                                 D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&res)),
                 "CreateCommittedResource(upload)"))
        return {};
    res->SetName(name);
    if (FAILED(res->Map(0, nullptr, (void**)mapped))) return {};
    return res;
}

} // namespace

struct OfflineRenderer::Impl {
    Dx12Context* ctx = nullptr;
    std::filesystem::path shaderDir;
    // offline_gi.hlsl (ComputePipeline, cs_6_5)
    ComputePipeline clearImage, clearCounter, defaultRender, prepassLevel, prepassDisplay, prepassSmooth;
    ComputePipeline clearTiles, activeTiles;   // the sampling tail's tile list (offline_gi.hlsl CSActiveTiles)
    ComputePipeline* render = &defaultRender;
    PtPackVariants ptVariants;
    // offline_post.hlsl
    ComputePipeline denoise, bloomDown, bloomBlur, finalize, edgeAccumulate;
    // offline_post.hlsl (lit compose, effect normal / velocity) and offline_effect.hlsl (effect depth): the effect stage
    ComputePipeline litCompose, effectDepth, effectNormal, effectVelocity;
    PackEffectPass effectPre{true}, effectPost{false};   // the shader packs' pre-bloom and post shares (RunOffline)
    MmePostPass mmePost;                                 // M5b: the MME post chain on the offline sRGB image (RunOffline)
    // M8b: the song's video layers (frame-exact synchronous decode). Background over the final image where the
    // G-buffer depth is sky, overlay composited over the final image.
    VideoPass videoBg{VideoStage::Background}, videoOverlay{VideoStage::Overlay};
    // offline_volumetric.hlsl, bloom_fft.hlsl (optional effects: empty pipelines disable them)
    ComputePipeline volMarch, volBlur;
    FftBloom fft;                      // convolution bloom (BloomFft.h)
    bool volReady = false;             // volA holds this image's volumetric light (CSFinalize adds it)
    bool volLayerOnly = false;         // the paths computed the image's haze: volA hazes the outline / particle layer only
    Texture volA, volB;                // half image size RGBA16F
    // offline_edge.hlsl (FXC, 4x MSAA raster)
    ComPtr<ID3D12RootSignature> edgeRootSig;
    ComPtr<ID3D12PipelineState> depthCullBack, depthNoCull, edgePso;
    // offline_edge_pack.hlsl (DXC): the edge PSO of each pack that draws its own outlines (PACK_HAS_EDGE + PackEdge),
    // compiled in Begin (GPU idle) and dropped when the pack registry reloads; null = the pack failed (default edges)
    D3D12_GRAPHICS_PIPELINE_STATE_DESC edgeDesc{};
    std::map<std::string, ComPtr<ID3D12PipelineState>> packEdgePsos;
    uint32_t packEdgeGeneration = 0;
    // present.hlsl
    ComPtr<ID3D12RootSignature> presentRootSig;
    ComPtr<ID3D12PipelineState> presentPso;
    // image targets (job size; recreated in Begin when the size changes)
    uint32_t width = 0, height = 0;
    Texture accum, albedo, moments, gbuf, edgeLayer, edgeAccum, denoiseA, denoiseB, ldr, bloomA, bloomB;
    Texture litA, litB, ldrB, fxDepth, fxNormal, fxVel, gbufId;   // effect stage: lit HDR and post ping-pong, effect inputs
    Texture edgeColorMsaa, edgeDepthMsaa;
    // M5b: the MME layer's host MRTs (colour = edgeColorMsaa, normal + velocity here); the MME colour is resolved
    // with the outlines into edgeLayer and composited exactly like the raster / PT MME layer.
    Texture edgeNormalMsaa, edgeVelocityMsaa;
    // M5b fix 2: the MMD self-shadow map the offline MME layer renders (once per image, before its first object_ss
    // draw) so object_ss never samples an unrendered map.
    Texture mmeShadowMap, mmeShadowDepth;
    bool mmeShadowDone = false;        // the map holds this image's content
    // M5b: the readiness hold (fix 3) and the per-iteration skin generation (fix 2).
    std::chrono::steady_clock::time_point mmeWaitStart;   // set at Begin; 30 s timeout
    bool mmeWaitWarned = false;
    bool mmeWaitDone = false;          // the readiness hold passed (ready or timed out); latching per image
    uint64_t mmeGeneration = 0;        // bumped per MME-layer iteration (MmeSkin re-skin at its shutter)
    Texture counter;                   // 1x1 R32_UINT
    Texture tileList;                  // R32_UINT tilesX x (tilesY + 1): tiles still sampling, count at (0, tilesY)
    ComPtr<ID3D12Resource> tileReadback;   // kFramesInFlight * 512 bytes: the tile count per slot
    uint32_t lastTiles = UINT32_MAX;   // tile count of the latest read-back list (an upper bound for later ones)
    Texture preE[kOfflinePrepassLevels], preG[kOfflinePrepassLevels];  // prepass levels (irradiance, geometry)
    uint32_t prepassFine = 2;          // stride of the finest prepass level (pixels)
    bool clearPending = false;         // the prepass display used accum: clear before the render
    Texture icFinal;                   // smoothed finest level: the irradiance cache CSRender reads
    bool icValid = false;              // icFinal holds this image's cache
    // per-image constants (UPLOAD heap, persistently mapped, written only in Begin while the GPU is idle)
    ComPtr<ID3D12Resource> sceneCb, lightBuf, fogBuf, mediumBuf, lightCdfBuf;
    // S9b-2: the image's sky environment (render/SkyEnv.h): the offline renderer's own buffer, built once per image
    // before the first iteration, so a real-time frame's rebuild never touches the map the image reads.
    SkyEnvBuilder skyEnv;
    uint8_t* sceneCbMapped = nullptr;
    uint8_t* lightMapped = nullptr;
    uint8_t* fogMapped = nullptr;
    uint8_t* mediumMapped = nullptr;
    uint8_t* lightCdfMapped = nullptr;
    uint32_t lightCdfSrv = DescriptorHeap::kInvalid;   // S7a: raw ByteAddressBuffer SRV (bindless buffer table)
    // S7b: the image's gobo table (one GpuGobo per punctual light, raw SRV in the bindless buffer table)
    ComPtr<ID3D12Resource> goboBuf;
    uint8_t* goboMapped = nullptr;
    uint32_t goboSrv = DescriptorHeap::kInvalid;
    // S8a: the image's emissive-triangle pick table (triangle list / CDF / per-geometry base, raw SRVs)
    ComPtr<ID3D12Resource> emissiveTriBuf, emissiveCdfBuf, emissiveBaseBuf;
    uint8_t* emissiveTriMapped = nullptr;
    float* emissiveCdfMapped = nullptr;
    uint32_t* emissiveBaseMapped = nullptr;
    uint32_t emissiveTriSrv = DescriptorHeap::kInvalid;
    uint32_t emissiveCdfSrv = DescriptorHeap::kInvalid;
    uint32_t emissiveBaseSrv = DescriptorHeap::kInvalid;
    // readbacks, one entry per frame slot
    ComPtr<ID3D12Resource> counterReadback;       // kFramesInFlight * 512 bytes
    ComPtr<ID3D12QueryHeap> timestampHeap;        // 2 * kFramesInFlight
    ComPtr<ID3D12Resource> timestampReadback;     // kFramesInFlight * 16 bytes
    uint64_t timestampFrequency = 0;
    // level: the prepass level the slot dispatched (-1: render iterations)
    struct Slot { uint32_t serial = 0; bool counted = false; uint32_t countedSample = 0; bool timed = false; uint32_t items = 0; int level = -1; bool tiled = false;
                   uint32_t tilesDispatched = 0; };   // tiled: the tiles the render dispatches covered
    Slot slots[Dx12Context::kFramesInFlight];
    // per-image timing (the OFFLINE TIMING log line): wall clock per phase, GPU time from the slot timestamps
    // (the render's last kFramesInFlight frames are not read back yet when the line is written)
    std::chrono::steady_clock::time_point tBegin, tRender;
    double gpuPrepassMs[kOfflinePrepassLevels] = {}, gpuRenderMs = 0.0;
    uint32_t prepassFrames = 0, renderFrames = 0;
    double msAt[5] = {};               // wall ms (since Begin) when samples first reached 256 / 512 / 1024 / 2048 / maxSamples-1
    float activeAt[5] = {};
    // job state
    FrameView view;                    // copy of the job's view (PassContext needs one)
    OfflineJobDesc job;
    // M5b: the renderer's MME runtime + object skinning (Renderer::BeginOffline) and a CPU copy of this image's
    // SceneConstants; the MME post chain (Finish) and the MME layer (DrawEdges) draw through them.
    MmeRuntime* mme = nullptr;
    MmeSkin* mmeSkin = nullptr;
    SceneConstants sceneCpu;           // CPU copy of the SceneConstants passed to Begin (MME object host cbuffer)
    uint32_t serial = 0;               // incremented per Begin
    uint32_t seedBase = 0;             // per-image RNG seed base (absolute frameSeed when set, else serial)
    uint64_t frame = 0;                // ctx.FrameNumber() at Begin
    bool motion = false;               // view.motionBlur: geometry and camera move inside the shutter
    float focus = 0.0f, lensRadius = 0.0f;  // thin lens (lensRadius 0: pinhole)
    uint32_t edgeLayers = 0;           // outline layers accumulated into edgeAccum
    uint32_t samples = 0;
    uint32_t lastActive = UINT32_MAX;
    float itemsPerFrame = 1.0f;
    uint32_t dispatchSeed = 0;         // running per-image dispatch counter (unique seed per dispatch)
    // dummies so a PassContext can be formed (ComputePipeline::Dispatch takes one)
    RenderSettings settings;
    RenderTargets targets;
    RenderStats stats;
    // readback command list (ReadImage)
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;

    PassContext Pc(ID3D12GraphicsCommandList* cmd, TransientDescriptors& t, const BuiltinTextures* b, RtScene& rt) {
        PassContext pc{*ctx, cmd, view, settings, targets, stats, t,
                       sceneCb->GetGPUVirtualAddress(), lightBuf->GetGPUVirtualAddress(), frame,
                       false, true, b, RenderPath::PathTraced, &rt, nullptr, 0.0f, 0.0f, 16.7f};
        pc.mme = mme;
        pc.mmeSkin = mmeSkin;
        pc.sceneConstantsCpu = &sceneCpu;
        // S9: the job's local fog volumes for the volumetric march (0 = none, the shader reads no buffer)
        pc.fogVolumes = view.light.fogVolumes.empty() || !fogBuf ? 0 : fogBuf->GetGPUVirtualAddress();
        // S9c: the in-path medium of the GI paths (0 = none; the shader only reads it when GpuMedium::mode is 1)
        pc.medium = mediumBuf ? mediumBuf->GetGPUVirtualAddress() : 0;
        return pc;
    }
    void UavBarrier(ID3D12GraphicsCommandList* cmd) {
        D3D12_RESOURCE_BARRIER b = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
        cmd->ResourceBarrier(1, &b);
    }
    float NextSeed() { return (float)((seedBase * 7919u + ++dispatchSeed) & 0xFFFFFFu); }

    D3D12_GPU_DESCRIPTOR_HANDLE GiTable(ID3D12GraphicsCommandList* cmd, TransientDescriptors& t);
    void DispatchPost(PassContext& pc, const ComputePipeline& pipe, Texture* target, Texture* in5, Texture* in6,
                      const float* c, uint32_t groupsX, uint32_t groupsY, float lit = 0.0f);
    GpuMedium MediumFor(const FrameView& v, const OfflineJobDesc& j);
    void Volumetric(PassContext& pc);
    void ConvolveBloom(PassContext& pc);
    void EffectInputs(PassContext& pc);
    bool EnsureTargets(uint32_t w, uint32_t h);
    void IterationCamera(float shutter, float lensX, float lensY, DirectX::XMMATRIX& viewM, DirectX::XMMATRIX& proj) const;
    void DrawEdges(ID3D12GraphicsCommandList* cmd, TransientDescriptors& t, const BuiltinTextures* b, RtScene& rt,
                   float shutter, float lensX, float lensY);
    // M5b: draws the MME layer for one iteration (host MRT colour = edgeColorMsaa surface, normal / velocity here)
    // with the iteration's lens / shutter camera. Returns true when a model's MME materials were drawn.
    bool DrawMmeLayer(ID3D12GraphicsCommandList* cmd, TransientDescriptors& t, const BuiltinTextures* b, RtScene& rt,
                      float shutter, float lensX, float lensY);
    void PreparePackEdges();
    void Work(ID3D12GraphicsCommandList* cmd, TransientDescriptors& t, const BuiltinTextures* b, RtScene& rt,
              OfflineProgress& pg);
    void Finish(PassContext& pc);
    void Prepass(PassContext& pc, OfflineProgress& pg);
    WorldPass worldPass;
};

D3D12_GPU_DESCRIPTOR_HANDLE OfflineRenderer::Impl::GiTable(ID3D12GraphicsCommandList* cmd, TransientDescriptors& t) {
    accum.Transition(cmd, kUav);
    albedo.Transition(cmd, kUav);
    moments.Transition(cmd, kUav);
    gbuf.Transition(cmd, kUav);
    counter.Transition(cmd, kUav);
    edgeAccum.Transition(cmd, kUav);
    gbufId.Transition(cmd, kUav);
    return t.UavTable(*ctx, {&accum, &albedo, &moments, &gbuf, &counter, &edgeAccum, &gbufId});
}

void OfflineRenderer::Impl::DispatchPost(PassContext& pc, const ComputePipeline& pipe, Texture* target,
                                         Texture* in5, Texture* in6, const float* c, uint32_t groupsX,
                                         uint32_t groupsY, float lit) {
    ID3D12GraphicsCommandList* cmd = pc.cmd;
    accum.Transition(cmd, kSrvAll);
    albedo.Transition(cmd, kSrvAll);
    moments.Transition(cmd, kSrvAll);
    gbuf.Transition(cmd, kSrvAll);
    edgeAccum.Transition(cmd, kSrvAll);
    if (in5) in5->Transition(cmd, kSrvAll);
    if (in6) in6->Transition(cmd, kSrvAll);
    target->Transition(cmd, kUav);
    const bool lut = &pipe == &finalize && job.lut && *job.lut && job.lutIntensity > 0.0f && job.debugView == OfflineDebug::None;
    const bool vol = volReady && volA;
    if (vol) volA.Transition(cmd, kSrvAll);
    D3D12_GPU_DESCRIPTOR_HANDLE srv =
        pc.transient.SrvTable(*ctx, {&accum, &albedo, lut ? job.lut : &moments, &gbuf, &edgeAccum, in5, in6, vol ? &volA : nullptr});
    D3D12_GPU_DESCRIPTOR_HANDLE uav = pc.transient.UavTable(*ctx, {target});
    // c16[10] -> gP2.z: transparent-export coverage; c16[11] -> gP2.w: the debug view (CSFinalize, OfflineDebug);
    // gP3 = (minSamples, maxSamples, error threshold) for its heat maps, w = the colour LUT's intensity
    float c16[16] = {c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], vol ? (volLayerOnly ? -1.0f : 1.0f) : 0.0f, lit,
                     job.exportAlpha ? 1.0f : 0.0f, (float)job.debugView,
                     (float)job.minSamples, (float)job.maxSamples, job.errorThreshold, lut ? job.lutIntensity : 0.0f};
    pipe.Dispatch(pc, srv, uav, c16, 16, groupsX, groupsY);
    UavBarrier(cmd);
}

// The effect inputs of this image (effect_api.hlsli), from the G-buffer: the raw device depth (offline_effect.hlsl), the
// oct-encoded view-space normal (CSEffectNormal) and zero motion (a 1x1 texture: the offline renderer has no per-pixel
// motion vectors).
void OfflineRenderer::Impl::EffectInputs(PassContext& pc) {
    const float proj[8] = {view.camera.nearZ, view.camera.farZ, 0.0f, 0.0f, (float)width, (float)height, 0.0f, 0.0f};
    DispatchPost(pc, effectDepth, &fxDepth, nullptr, nullptr, proj, Groups(width), Groups(height));
    DispatchPost(pc, effectNormal, &fxNormal, nullptr, nullptr, proj, Groups(width), Groups(height));
    const float one[8] = {0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 0.0f};
    DispatchPost(pc, effectVelocity, &fxVel, nullptr, nullptr, one, 1, 1);
}

bool OfflineRenderer::Impl::EnsureTargets(uint32_t w, uint32_t h) {
    if (width == w && height == h && accum) return false;
    Dx12Context& c = *ctx;
    accum.Release(c);
    albedo.Release(c);
    moments.Release(c);
    gbuf.Release(c);
    edgeLayer.Release(c);
    edgeAccum.Release(c);
    for (Texture& tex : preE) tex.Release(c);
    for (Texture& tex : preG) tex.Release(c);
    icFinal.Release(c);
    denoiseA.Release(c);
    denoiseB.Release(c);
    ldr.Release(c);
    bloomA.Release(c);
    bloomB.Release(c);
    volA.Release(c);
    volB.Release(c);
    edgeColorMsaa.Release(c);
    edgeDepthMsaa.Release(c);
    edgeNormalMsaa.Release(c);
    edgeVelocityMsaa.Release(c);
    mmeShadowMap.Release(c);
    mmeShadowDepth.Release(c);
    litA.Release(c);
    litB.Release(c);
    ldrB.Release(c);
    fxDepth.Release(c);
    fxNormal.Release(c);
    fxVel.Release(c);
    gbufId.Release(c);
    effectPre.ReleaseTargets(c);    // the effect packs' pass targets / state slots of the old size
    effectPost.ReleaseTargets(c);
    mmePost.ReleaseTargets(c);
    const D3D12_RESOURCE_FLAGS uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const uint32_t qw = (w + 3) / 4, qh = (h + 3) / 4;
    const float zero[4] = {0, 0, 0, 0};
    bool ok = true;
    ok &= accum.Create(c, w, h, DXGI_FORMAT_R32G32B32A32_FLOAT, uav, kUav, L"offline.accum");
    ok &= albedo.Create(c, w, h, DXGI_FORMAT_R32G32B32A32_FLOAT, uav, kUav, L"offline.albedo");
    ok &= gbuf.Create(c, w, h, DXGI_FORMAT_R32G32B32A32_FLOAT, uav, kUav, L"offline.gbuffer");
    ok &= gbufId.Create(c, w, h, RenderTargets::kIdFormat, uav, kUav, L"offline.gbufId");
    ok &= moments.Create(c, w, h, DXGI_FORMAT_R32G32_FLOAT, uav, kUav, L"offline.moments");
    ok &= denoiseA.Create(c, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, uav, kSrvAll, L"offline.denoiseA");
    ok &= denoiseB.Create(c, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, uav, kSrvAll, L"offline.denoiseB");
    ok &= bloomA.Create(c, qw, qh, DXGI_FORMAT_R16G16B16A16_FLOAT, uav, kSrvAll, L"offline.bloomA");
    ok &= bloomB.Create(c, qw, qh, DXGI_FORMAT_R16G16B16A16_FLOAT, uav, kSrvAll, L"offline.bloomB");
    // effect stage (shader packs): the lit HDR image and its ping-pong (UAV for CSLitCompose, RT for the effects), the
    // post ping-pong (RT), and the effect inputs; fxVel is 1x1 (zero motion, see EffectInputs)
    const D3D12_RESOURCE_FLAGS uavRt = (D3D12_RESOURCE_FLAGS)(uav | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    // ldr is UAV + RENDER_TARGET: the pack / MME post chains (RunOffline) draw into it and its ping-pong
    ok &= ldr.Create(c, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, uavRt, kSrvAll, L"offline.ldr");
    ok &= litA.Create(c, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, uavRt, kSrvAll, L"offline.litA");
    ok &= litB.Create(c, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, uavRt, kSrvAll, L"offline.litB");
    ok &= ldrB.Create(c, w, h, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, kSrvAll,
                      L"offline.ldrB");
    ok &= fxDepth.Create(c, w, h, DXGI_FORMAT_R32_FLOAT, uav, kSrvAll, L"offline.fxDepth");
    ok &= fxNormal.Create(c, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, uav, kSrvAll, L"offline.fxNormal");
    ok &= fxVel.Create(c, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, uav, kSrvAll, L"offline.fxVel");
    if (volMarch) {
        ok &= volA.Create(c, (w + 1) / 2, (h + 1) / 2, DXGI_FORMAT_R16G16B16A16_FLOAT, uav, kSrvAll, L"offline.volA");
        ok &= volB.Create(c, (w + 1) / 2, (h + 1) / 2, DXGI_FORMAT_R16G16B16A16_FLOAT, uav, kSrvAll, L"offline.volB");
    }
    ok &= edgeLayer.Create(c, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_NONE, kSrvAll,
                           L"offline.edgeLayer");
    ok &= edgeAccum.Create(c, w, h, DXGI_FORMAT_R32G32B32A32_FLOAT, uav, kUav, L"offline.edgeAccum");
    // M5b: the MME layer's host MRTs (normal / velocity MSAA) and its resolved colour, resolved into edgeMmeLayer
    ok &= edgeNormalMsaa.Create(c, w, h, RenderTargets::kNormalFormat, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                kRt, L"offline.mme.normal", 4, 1, zero);
    ok &= edgeVelocityMsaa.Create(c, w, h, RenderTargets::kVelocityFormat, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                                  kRt, L"offline.mme.velocity", 4, 1, zero);
    prepassFine = std::max(2u, (uint32_t)std::lround(h / 540.0));
    for (uint32_t l = 0; l < kOfflinePrepassLevels; ++l) {
        const uint32_t st = prepassFine << (kOfflinePrepassLevels - 1 - l);
        const uint32_t lw = (w + st - 1) / st, lh = (h + st - 1) / st;
        ok &= preE[l].Create(c, lw, lh, DXGI_FORMAT_R16G16B16A16_FLOAT, uav, kSrvAll, L"offline.prepass.E");
        ok &= preG[l].Create(c, lw, lh, DXGI_FORMAT_R16G16B16A16_FLOAT, uav, kSrvAll, L"offline.prepass.G");
    }
    ok &= tileList.Create(c, (w + 7) / 8, (h + 7) / 8 + 1, DXGI_FORMAT_R32_UINT, uav, kUav, L"offline.tileList");
    ok &= icFinal.Create(c, preE[kOfflinePrepassLevels - 1].width, preE[kOfflinePrepassLevels - 1].height,
                         DXGI_FORMAT_R16G16B16A16_FLOAT, uav, kSrvAll, L"offline.icFinal");
    ok &= edgeColorMsaa.Create(c, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                               kRt, L"offline.edge.color", 4, 1, zero);
    ok &= edgeDepthMsaa.Create(c, w, h, DXGI_FORMAT_R32_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                               D3D12_RESOURCE_STATE_DEPTH_WRITE, L"offline.edge.depth", 4);
    if (!ok) {
        LOG_ERROR("offline: target creation failed (%ux%u)", w, h);
        width = height = 0;
        return false;
    }
    width = w;
    height = h;
    targets.width = w;
    targets.height = h;
    targets.outWidth = w;
    targets.outHeight = h;
    return true;
}

void OfflineRenderer::Impl::PreparePackEdges() {
    const ShaderPackRegistry& reg = ShaderPacks();
    if (reg.Generation() != packEdgeGeneration) {   // reload: Begin runs with the GPU idle, the old PSOs are free
        packEdgePsos.clear();
        packEdgeGeneration = reg.Generation();
    }
    for (GpuModel* model : view.models) {
        if (!model || model->ShaderPackId().empty() || packEdgePsos.count(model->ShaderPackId())) continue;
        const std::string& id = model->ShaderPackId();
        ComPtr<ID3D12PipelineState>& pso = packEdgePsos[id];   // stays null on failure: default edges
        const ShaderPack* pack = reg.Find(id);
        if (!pack || !pack->Selectable() || !pack->hasEdge) continue;
        // the surface as an include path relative to the shader directory (as ScenePass::PackPsos)
        std::error_code ec;
        std::filesystem::path rel = std::filesystem::relative(pack->dir / L"surface.hlsl", shaderDir, ec);
        if (ec || rel.empty()) rel = pack->dir / L"surface.hlsl";
        std::string inc = PathToUtf8(rel);
        std::replace(inc.begin(), inc.end(), '\\', '/');
        const uint32_t texCount = (uint32_t)std::min<size_t>(pack->textures.size(), kPackMaxTextures);
        uint32_t clampMask = 0, srgbMask = 0;
        for (uint32_t i = 0; i < texCount; ++i) {
            if (pack->textures[i].clamp) clampMask |= 1u << i;
            if (pack->textures[i].srgb) srgbMask |= 1u << i;
        }
        ShaderDefines defines = {{"MMDX_PACK", "\"" + inc + "\""},
                                 {"PACK_TEX_COUNT", std::to_string(texCount)},
                                 {"PACK_TEX_CLAMP_MASK", std::to_string(clampMask) + "u"},
                                 {"PACK_TEX_SRGB_MASK", std::to_string(srgbMask) + "u"}};
        if (pack->HasCap("inputs.scene")) defines.push_back({"PACK_CAP_INPUTS_SCENE", "1"});
        if (pack->HasCap("inputs.audio")) defines.push_back({"PACK_CAP_INPUTS_AUDIO", "1"});
        if (pack->HasCap("surface.output")) defines.push_back({"PACK_CAP_SURFACE_OUTPUT", "1"});
        if (pack->HasCap("inputs.id")) defines.push_back({"PACK_CAP_INPUTS_ID", "1"});
        if (pack->HasCap("passes.history")) defines.push_back({"PACK_CAP_PASSES_HISTORY", "1"});
        if (pack->HasCap("passes.mips")) defines.push_back({"PACK_CAP_PASSES_MIPS", "1"});
        if (pack->HasCap("params.ext")) {
            defines.push_back({"PACK_CAP_PARAMS_EXT", "1"});
            defines.push_back({"PACK_PARAM_COUNT", std::to_string(pack->params.size())});
        }
        const std::filesystem::path file = shaderDir / L"offline_edge_pack.hlsl";
        std::string errors;
        ComPtr<ID3DBlob> vs = CompileShaderDxc(file, "VSEdgeOfflinePack", "vs_6_0", defines, &errors);
        ComPtr<ID3DBlob> ps = vs ? CompileShaderDxc(file, "PSEdgeOfflinePack", "ps_6_0", defines, &errors) : nullptr;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d = edgeDesc;
        if (vs && ps) {
            d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
            d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
            if (FAILED(ctx->Device()->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)))) pso.Reset();
        }
        if (pso) LOG_INFO("offline: pack '%s' outlines (PackEdge)", id.c_str());
        else LOG_ERROR("offline: pack '%s' outline variant failed, using the default outlines", id.c_str());
    }
}

void OfflineRenderer::Impl::DrawEdges(ID3D12GraphicsCommandList* cmd, TransientDescriptors& t,
                                      const BuiltinTextures* b, RtScene& rt, float shutter, float lensX,
                                      float lensY) {
    Dx12Context& c = *ctx;
    edgeColorMsaa.Transition(cmd, kRt);
    edgeDepthMsaa.Transition(cmd, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = c.RtvHeap().Cpu(edgeColorMsaa.rtv);
    D3D12_CPU_DESCRIPTOR_HANDLE dsv = c.DsvHeap().Cpu(edgeDepthMsaa.dsv);
    const float zero[4] = {0, 0, 0, 0};
    cmd->ClearRenderTargetView(rtv, zero, 0, nullptr);
    cmd->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
    cmd->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    D3D12_VIEWPORT vp{0, 0, (float)width, (float)height, 0, 1};
    D3D12_RECT sc{0, 0, (LONG)width, (LONG)height};
    cmd->RSSetViewports(1, &vp);
    cmd->RSSetScissorRects(1, &sc);
    cmd->SetGraphicsRootSignature(edgeRootSig.Get());
    cmd->SetGraphicsRootConstantBufferView(0, sceneCb->GetGPUVirtualAddress());
    const float edgeCb[4] = {shutter, lensX, lensY, lensRadius > 0.0f ? focus : 0.0f};
    cmd->SetGraphicsRoot32BitConstants(4, 4, edgeCb, 0);
    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    // M5b fix 2: render the MMD self-shadow map once per image, before the depth pre-pass / MME draws (the
    // real-time MmeShadowPass is not part of the offline pass list). The depth pass's MME-material skip and the
    // object_ss MME draw then use the same (shadow-aware) technique selection, and object_ss never samples an
    // unrendered map. The state below (RTs / viewport / root signature) is re-bound afterwards.
    if (!mmeShadowDone) {
        PassContext spc = Pc(cmd, t, b, rt);
        RenderMmeSelfShadowMap(spc, mmeShadowMap, mmeShadowDepth, 2048, shaderDir);
        mmeShadowDone = true;
        cmd->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
        cmd->RSSetViewports(1, &vp);
        cmd->RSSetScissorRects(1, &sc);
        cmd->SetGraphicsRootSignature(edgeRootSig.Get());
        cmd->SetGraphicsRootConstantBufferView(0, sceneCb->GetGPUVirtualAddress());
        cmd->SetGraphicsRoot32BitConstants(4, 4, edgeCb, 0);
        cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    }

    for (int p = 0; p < 2; ++p) {  // pass 0: depth pre-pass (+ the MME layer), pass 1: edges
        for (GpuModel* model : view.models) {
            if (!model || model->MmeEffectMesh()) continue;   // the MME layer alone draws effect meshes
            if (p == 1 && !job.drawEdges) continue;
            // pass 1: the model's pack outlines (PackEdge) when its pack draws them, else the default edges
            ID3D12PipelineState* edge = edgePso.Get();
            if (p == 1 && !model->ShaderPackId().empty()) {
                const auto it = packEdgePsos.find(model->ShaderPackId());
                const ShaderPack* pack = ShaderPacks().Find(model->ShaderPackId());
                if (it != packEdgePsos.end() && it->second && pack) {
                    bool texturesOk = true;
                    if (!pack->textures.empty()) {   // pack_api.hlsli gPackTex (t0, space5)
                        PackTextures* pt = rt.GetPackTextures();
                        const PackTextures::Set* set = pt ? pt->Acquire(c, *pack, model->ShaderTextureFolder()) : nullptr;
                        texturesOk = set && set->srv != DescriptorHeap::kInvalid;
                        if (texturesOk) cmd->SetGraphicsRootDescriptorTable(6, c.SrvHeap().Gpu(set->srv));
                    }
                    if (texturesOk) edge = it->second.Get();
                }
            }
            D3D12_VERTEX_BUFFER_VIEW vbs[5] = {model->VertexBufferView(), model->MorphBufferView(frame),
                                               model->PrevMorphBufferView(frame), model->SdefBufferView(),
                                               model->AddUvBufferView()};
            cmd->IASetVertexBuffers(0, 5, vbs);
            cmd->IASetIndexBuffer(&model->IndexBufferView());
            cmd->SetGraphicsRootShaderResourceView(2, model->BoneBuffer(frame));
            cmd->SetGraphicsRootShaderResourceView(5, model->PrevBoneBuffer(frame));
            if (model->HasPackParamsExt())   // params.ext packs: pack_api.hlsli gPackParamSlots (b6)
                cmd->SetGraphicsRootConstantBufferView(7, model->PackParamsExtBuffer(frame));
            ID3D12PipelineState* curPso = nullptr;
            for (const GpuModel::Material& mat : model->Materials()) {
                if (p == 0) {
                    if (mat.indexCount == 0 || !mat.visible) continue;
                    if (mat.stageNoDepth) continue;   // a stage's glass shell hides no outline or world overlay
                    // M5b fix 1: the MME layer draws its own materials through a different vertex path; skipping
                    // them here stops the depth pre-pass z-fighting the MME draw's surfaces.
                    if (MmeMaterialOwned(mme, *model, (size_t)(&mat - model->Materials().data()))) continue;
                    ID3D12PipelineState* want = mat.doubleSided ? depthNoCull.Get() : depthCullBack.Get();
                    if (want != curPso) {
                        cmd->SetPipelineState(want);
                        curPso = want;
                    }
                } else {
                    if (!mat.drawEdge || mat.stageNoDepth || mat.indexCount == 0) continue;
                    ID3D12PipelineState* want = mat.packOff ? edgePso.Get() : edge;
                    if (want != curPso) {
                        cmd->SetPipelineState(want);
                        curPso = want;
                    }
                }
                cmd->SetGraphicsRootConstantBufferView(1, mat.constants);
                cmd->SetGraphicsRootDescriptorTable(3, c.SrvHeap().Gpu(mat.srvTable));
                cmd->DrawIndexedInstanced(mat.indexCount, 1, mat.indexStart, 0, 0);
            }
        }
        // M5b: after the depth pre-pass and before the edges, one iteration's MME layer with this iteration's camera
        if (p == 0 && mme && mmeSkin) {
            // the MME layer may bind its own root signature / heaps / targets even when it ends up drawing nothing
            // (an effect mesh whose technique is skipped): always restore the edge state for pass 1
            DrawMmeLayer(cmd, t, b, rt, shutter, lensX, lensY);
            cmd->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
            cmd->RSSetViewports(1, &vp);
            cmd->RSSetScissorRects(1, &sc);
            cmd->SetGraphicsRootSignature(edgeRootSig.Get());
            cmd->SetGraphicsRootConstantBufferView(0, sceneCb->GetGPUVirtualAddress());
            cmd->SetGraphicsRoot32BitConstants(4, 4, edgeCb, 0);
            cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        }
    }
    if (!view.worlds.empty()) {
        PassContext spc = Pc(cmd, t, b, rt);
        DirectX::XMMATRIX iv, ip;
        IterationCamera(shutter, lensX, lensY, iv, ip);
        DirectX::XMFLOAT4X4 ivp;
        DirectX::XMStoreFloat4x4(&ivp, DirectX::XMMatrixMultiply(iv, ip));
        WorldPass::OfflineCache cache;
        if (icValid) cache = {&icFinal, &preG[kOfflinePrepassLevels - 1], (float)prepassFine};
        worldPass.DrawOffline(spc, edgeColorMsaa, edgeDepthMsaa, &ivp, cache);
    }
    edgeColorMsaa.Transition(cmd, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
    edgeLayer.Transition(cmd, D3D12_RESOURCE_STATE_RESOLVE_DEST);
    cmd->ResolveSubresource(edgeLayer.res.Get(), 0, edgeColorMsaa.res.Get(), 0, DXGI_FORMAT_R16G16B16A16_FLOAT);
    edgeLayer.Transition(cmd, kSrvAll);
}

// The offline iteration's camera: the shutter-time camera (offline_common.hlsli OfflineCameraAt) and the thin-lens
// shear (offline_edge_skin.hlsli OfflineLensView), as view + projection (row vectors). Shared by the MME layer and
// the world pass so both match the traced image's DoF and motion blur.
void OfflineRenderer::Impl::IterationCamera(float shutter, float lensX, float lensY, DirectX::XMMATRIX& viewM,
                                            DirectX::XMMATRIX& proj) const {
    using namespace DirectX;
    // The iteration's camera, exactly as offline_common.hlsli OfflineCameraAt: interpolate the camera-to-world basis
    // (rows right/up/forward) and eye between the shutter-open camera (sceneCpu.prevInvView) and this frame's
    // (sceneCpu.invView), then invert for the view. Then offline_edge_skin.hlsli's OfflineLensView shear + gProj.
    const XMMATRIX camToWorld = XMLoadFloat4x4(&sceneCpu.invView);
    const XMMATRIX prevCamToWorld = XMLoadFloat4x4(&sceneCpu.prevInvView);
    const XMVECTOR fwd = XMVector3Normalize(XMVectorLerp(prevCamToWorld.r[2], camToWorld.r[2], shutter));
    XMVECTOR right = XMVectorLerp(prevCamToWorld.r[0], camToWorld.r[0], shutter);
    right = XMVector3Normalize(XMVectorSubtract(right, XMVectorScale(fwd, XMVectorGetX(XMVector3Dot(right, fwd)))));
    const XMVECTOR up = XMVector3Cross(fwd, right);
    const XMVECTOR eye = XMVectorLerp(prevCamToWorld.r[3], camToWorld.r[3], shutter);
    XMMATRIX c2w = XMMatrixIdentity();
    c2w.r[0] = XMVectorSetW(right, 0.0f);
    c2w.r[1] = XMVectorSetW(up, 0.0f);
    c2w.r[2] = XMVectorSetW(fwd, 0.0f);
    c2w.r[3] = XMVectorSetW(eye, 1.0f);
    viewM = XMMatrixInverse(nullptr, c2w);
    proj = XMLoadFloat4x4(&sceneCpu.proj);
    const float lensFocus = lensRadius > 0.0f ? focus : 0.0f;
    if (lensFocus > 0.0f) {
        // OfflineLensView: vp.xy -= lens * (1 - vp.z / focus), a view-space post-multiply (row-vector convention)
        XMMATRIX shear = XMMatrixIdentity();
        shear.r[2] = XMVectorSet(lensX / lensFocus, lensY / lensFocus, 1.0f, 0.0f);
        shear.r[3] = XMVectorSet(-lensX, -lensY, 0.0f, 1.0f);
        viewM = viewM * shear;
    }
}

// M5b: one iteration's MME layer, drawn into the edge layer's colour target (3 MRT: colour / normal / velocity) with
// the iteration's lens / shutter camera, after the depth pass and before the edges. The MME colour then resolves with
// the edges into edgeLayer and composites like the raster / PT MME layer.
bool OfflineRenderer::Impl::DrawMmeLayer(ID3D12GraphicsCommandList* cmd, TransientDescriptors& t,
                                         const BuiltinTextures* b, RtScene& rt, float shutter, float lensX,
                                         float lensY) {
    if (!mme || !mmeSkin) return false;
    bool anyMme = false;
    for (GpuModel* gm : view.models)
        if (gm && gm->HasMmeEffects()) { anyMme = true; break; }
    if (!anyMme) return false;

    Dx12Context& c = *ctx;
    using namespace DirectX;
    XMMATRIX viewM, proj;
    IterationCamera(shutter, lensX, lensY, viewM, proj);
    XMFLOAT4X4 viewF{}, projF{};
    XMStoreFloat4x4(&viewF, viewM);
    XMStoreFloat4x4(&projF, proj);

    // A PassContext for the MME draws (the offline renderer keeps its own targets; the MME runtime only needs ctx/cmd).
    PassContext pc = Pc(cmd, t, b, rt);

    // Bind the 3 MRTs (colour = edgeColorMsaa surface, normal / velocity) + the shared depth, at 4x MSAA.
    edgeColorMsaa.Transition(cmd, kRt);
    edgeNormalMsaa.Transition(cmd, kRt);
    edgeVelocityMsaa.Transition(cmd, kRt);
    edgeDepthMsaa.Transition(cmd, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    D3D12_CPU_DESCRIPTOR_HANDLE rtvs[3] = {c.RtvHeap().Cpu(edgeColorMsaa.rtv), c.RtvHeap().Cpu(edgeNormalMsaa.rtv),
                                           c.RtvHeap().Cpu(edgeVelocityMsaa.rtv)};
    D3D12_CPU_DESCRIPTOR_HANDLE dsv = c.DsvHeap().Cpu(edgeDepthMsaa.dsv);
    cmd->OMSetRenderTargets(3, rtvs, FALSE, &dsv);
    D3D12_VIEWPORT vp{0, 0, (float)width, (float)height, 0, 1};
    D3D12_RECT sc{0, 0, (LONG)width, (LONG)height};
    cmd->RSSetViewports(1, &vp);
    cmd->RSSetScissorRects(1, &sc);

    const DXGI_FORMAT rtFormats[3] = {edgeColorMsaa.srvFormat, edgeNormalMsaa.srvFormat, edgeVelocityMsaa.srvFormat};

    // M5b fix 2: this iteration's skin generation (motion blur: the iteration re-skins at its shutter time). The
    // generation is bumped once per MME-layer call so MmeSkin re-runs CSSkin instead of keeping the first pose.
    const uint64_t skinGen = ++mmeGeneration;
    bool drew = false;
    for (GpuModel* gm : view.models) {
        if (!gm || !gm->HasMmeEffects()) continue;
        MmeFrameValues frame;
        FillMmeFrameValues(pc, viewF, projF, (float)width, (float)height, frame);
        // Previous frame's jittered view-projection for the host velocity: the iteration's own camera (no motion
        // between the MME draws of one iteration; the accumulation supplies the blur across iterations).
        const XMMATRIX vpNoJitter = viewM * proj;
        XMFLOAT4X4 vpF{};
        XMStoreFloat4x4(&vpF, vpNoJitter);
        if (DrawMmeModelToMrt(pc, *gm, frame, vpF, rtFormats, DXGI_FORMAT_D32_FLOAT, 4, skinGen, shutter)) drew = true;
    }

    // Restore the SRV-only heap for the outline draws (DrawMmeModelToMrt already restored it; harmless).
    ID3D12DescriptorHeap* restore[1] = {c.SrvHeap().Heap()};
    cmd->SetDescriptorHeaps(1, restore);
    return drew;
}

void OfflineRenderer::Impl::Work(ID3D12GraphicsCommandList* cmd, TransientDescriptors& t, const BuiltinTextures* b,
                                 RtScene& rt, OfflineProgress& pg) {
    if (pg.phase == OfflinePhase::Idle || pg.phase == OfflinePhase::Done) return;
    const uint32_t slot = ctx->FrameSlot();

    // M5b: drive the MME runtime for this image (the offline renderer does not run the real-time pass list): the
    // MME object effects on the models and the job's MME post effects are (re)created / finished here each frame so
    // async loads complete while the image renders and the post chain has a ready instance at Finish.
    if (mme) {
        std::vector<MmeWanted> wanted;
        wanted.reserve(job.mmeEffects.size() + view.models.size());
        for (const MmeEffectEntry& e : job.mmeEffects)
            if (e.enabled && !e.file.empty()) wanted.push_back({e.file, false});
        for (GpuModel* gm : view.models)
            if (gm)
                for (const std::filesystem::path& fx : gm->MmeEffectFiles()) wanted.push_back({fx, true});
        // M5c: effect objects (their post/scene and object parts).
        for (const MmeEffectObject& o : view.mmeEffectObjects) {
            if (o.fx.empty()) continue;
            wanted.push_back({o.fx, false});
            if (o.mesh) wanted.push_back({o.fx, true});
        }
        if (!wanted.empty()) mme->Update(*ctx, wanted, width ? width : job.width, height ? height : job.height);
        mme->BeginFrame(*ctx, frame);
    }

    // M5b fix 3: the MME object effects compile asynchronously; hold the render in its prepass phase until every
    // needed instance is Ready, so no accumulated iteration lacks the MME layer. 30 s timeout: then render without
    // MME and warn once. mmeWaitDone latches once the hold passed (or timed out).
    if (mme && !mmeWaitDone) {
        bool allReady = true;
        for (GpuModel* gm : view.models) {
            if (!gm) continue;
            for (const std::filesystem::path& fx : gm->MmeEffectFiles()) {
                MmeEffectInstance* inst = mme->Instance(fx, true);
                if (!inst || !inst->Ready()) { allReady = false; break; }
            }
            if (!allReady) break;
        }
        if (!allReady) {
            const bool timedOut = std::chrono::steady_clock::now() - mmeWaitStart > std::chrono::seconds(30);
            if (!timedOut) {
                pg.fraction = 0.0f;
                return;
            }
            if (!mmeWaitWarned) {
                mmeWaitWarned = true;
                LOG_WARN("offline: MME instances not ready after 30 s; rendering without the MME layer");
            }
        }
        mmeWaitDone = true;
    }

    // a) results of the frame that used this slot kFramesInFlight frames ago (BeginFrame already waited for it)
    if (slots[slot].serial == serial) {
        if (slots[slot].timed && timestampFrequency) {
            D3D12_RANGE range{slot * 16, slot * 16 + 16};
            void* mapped = nullptr;
            if (SUCCEEDED(timestampReadback->Map(0, &range, &mapped))) {
                const uint64_t* data = (const uint64_t*)mapped + slot * 2;
                if (data[1] > data[0]) {
                    const float ms = (float)((double)(data[1] - data[0]) * 1000.0 / (double)timestampFrequency);
                    if (slots[slot].level >= 0) gpuPrepassMs[slots[slot].level] += ms;
                    else gpuRenderMs += ms;
                    if (slots[slot].items > 0) {
                        const float perItem = ms / (float)slots[slot].items;
                        itemsPerFrame = std::clamp(job.frameBudgetMs / std::max(perItem, 0.01f), 1.0f, 64.0f);
                    }
                }
                D3D12_RANGE none{0, 0};
                timestampReadback->Unmap(0, &none);
            }
        }
        bool tilesCut = false;   // the list outgrew the dispatch: the counter missed the tiles past it
        if (slots[slot].tiled) {
            D3D12_RANGE range{slot * 512, slot * 512 + sizeof(uint32_t)};
            void* mapped = nullptr;
            if (SUCCEEDED(tileReadback->Map(0, &range, &mapped))) {
                lastTiles = *(const uint32_t*)((const uint8_t*)mapped + slot * 512);
                tilesCut = lastTiles > slots[slot].tilesDispatched;
                D3D12_RANGE none{0, 0};
                tileReadback->Unmap(0, &none);
            }
        }
        if (slots[slot].counted) {
            D3D12_RANGE range{slot * 512, slot * 512 + sizeof(uint32_t)};
            void* mapped = nullptr;
            if (SUCCEEDED(counterReadback->Map(0, &range, &mapped))) {
                const uint32_t active = *(const uint32_t*)((const uint8_t*)mapped + slot * 512);
                // a cut frame's 0 is not convergence (the tiles past the bound never ran): the next frame, sized
                // from this list's count, covers them
                lastActive = tilesCut ? std::max(active, 1u) : active;
                pg.activeFraction = width && height ? (float)active / (float)(width * height) : 0.0f;
                D3D12_RANGE none{0, 0};
                counterReadback->Unmap(0, &none);
            }
        }
    }
    slots[slot] = {serial, false, 0, true, 0};
    cmd->EndQuery(timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2);

    PassContext pc = Pc(cmd, t, b, rt);
    D3D12_GPU_DESCRIPTOR_HANDLE table = GiTable(cmd, t);  // allocated once, reused by every gi dispatch
    // outline accumulation tables (t5 = this iteration's layer, u0 = accumulation), also once per call
    D3D12_GPU_DESCRIPTOR_HANDLE edgeSrv = t.SrvTable(*ctx, {nullptr, nullptr, nullptr, nullptr, nullptr, &edgeLayer});
    D3D12_GPU_DESCRIPTOR_HANDLE edgeUav = t.UavTable(*ctx, {&edgeAccum});
    const float studioFloor = (view.studioFloor && !job.exportAlpha) ? 1.0f : 0.0f;
    if (clearPending) {   // the prepass display wrote accum
        const float c[8] = {NextSeed(), studioFloor, 0.0f, (float)job.minSamples, (float)width, (float)height,
                            0.0f, job.errorThreshold};
        clearImage.Dispatch(pc, {}, table, c, 8, Groups(width), Groups(height));
        UavBarrier(cmd);
        clearPending = false;
    }
    if (pg.phase == OfflinePhase::Prepass) {
        slots[slot].level = (int)pg.prepassStep;
        ++prepassFrames;
        Prepass(pc, pg);
        if (pg.phase == OfflinePhase::Render) tRender = std::chrono::steady_clock::now();
        cmd->EndQuery(timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
        cmd->ResolveQueryData(timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2,
                              timestampReadback.Get(), slot * 16);
        pg.fraction = 0.0f;
        return;
    }
    const uint32_t edgeTarget = (motion || lensRadius > 0.0f) ? kEdgeIterations : 1u;
    // the irradiance cache (finest level geometry t6, smoothed cache t7) for the render's indirect diffuse
    D3D12_GPU_DESCRIPTOR_HANDLE icSrv = {};
    if (icValid)
        icSrv = t.SrvTable(*ctx, {nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
                                  &preG[kOfflinePrepassLevels - 1], &icFinal});
    // Sampling tail: once at most half of the pixels still sample, list the 8x8 tiles that do (once per call) and
    // dispatch only those; scattered active pixels kept whole waves busy. The dispatch is sized from an older count:
    // the active set only shrinks, so it is an upper bound (the extra groups return).
    const uint32_t tilesX = (width + 7) / 8, tilesY = (height + 7) / 8;
    const bool tiled = activeTiles && tileList.res && lastActive != UINT32_MAX &&
                       (uint64_t)lastActive * 2 <= (uint64_t)width * height;
    uint32_t tileGroupsY = 0;
    if (tiled) {
        tileList.Transition(cmd, kUav);
        D3D12_GPU_DESCRIPTOR_HANDLE tileUav = t.UavTable(*ctx, {&accum, &albedo, &moments, &gbuf, &counter, &edgeAccum,
                                                                &gbufId, &tileList});
        const float c[8] = {0.0f, 0.0f, 0.0f, (float)job.minSamples, (float)width, (float)height, 0.0f,
                            job.errorThreshold};
        clearTiles.Dispatch(pc, {}, tileUav, c, 8, 1, 1);
        UavBarrier(cmd);
        activeTiles.Dispatch(pc, {}, tileUav, c, 8, tilesX, tilesY);
        UavBarrier(cmd);
        tileList.Transition(cmd, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        fp.Offset = slot * 512;
        fp.Footprint = {DXGI_FORMAT_R32_UINT, 1, 1, 1, 256};
        CD3DX12_TEXTURE_COPY_LOCATION dst(tileReadback.Get(), fp), src(tileList.res.Get(), 0);
        const D3D12_BOX box{0, tilesY, 0, 1, tilesY + 1, 1};
        cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        tileList.Transition(cmd, kSrvAll);
        slots[slot].tiled = true;
        // lastTiles is a few frames old and the list can grow a little (a pixel kept sampling by its neighbours can
        // leave its own statistics and wake pixels around it), hence the slack; a tile past the bound waits a frame
        // (and that frame's count cannot finish the render).
        const uint32_t allTiles = tilesX * tilesY;
        const uint32_t bound = lastTiles >= allTiles ? allTiles : std::min(lastTiles + lastTiles / 8u + tilesX, allTiles);
        tileGroupsY = (bound + tilesX - 1) / tilesX;
        slots[slot].tilesDispatched = tileGroupsY * tilesX;
        table = GiTable(cmd, t);   // GiTable left the image targets in UAV; the copy did not touch them
        icSrv = t.SrvTable(*ctx, {nullptr, nullptr, nullptr, nullptr, nullptr, &tileList,
                                  icValid ? &preG[kOfflinePrepassLevels - 1] : nullptr, icValid ? &icFinal : nullptr});
    }
    // Progressive start: 1, 2, 3 ... samples per frame, so the preview visibly refines from noise.
    const uint32_t items = std::min(std::max(1u, (uint32_t)itemsPerFrame), 1u + samples / 4u);

    for (uint32_t i = 0; i < items; ++i) {
        if (samples >= job.maxSamples || lastActive == 0) break;
        const uint32_t s = samples;
        // shutter time inside the second half of the frame interval (180 degree shutter), golden-ratio
        // sequence over the iterations; geometry and camera are rebuilt at that time
        float shutter = 1.0f;
        if (motion) {
            const float r1 = 0.5f + 0.6180339887f * (float)s;
            shutter = 0.5f + 0.5f * (r1 - std::floor(r1));
            rt.Build(cmd, view.models, frame, ctx->FrameSlot(), shutter);
        }
        if (edgeLayers < edgeTarget) {
            float lx = 0.0f, ly = 0.0f;
            if (lensRadius > 0.0f) {
                ConcentricDisk(Halton(s + 1, 2), Halton(s + 1, 3), lx, ly);
                lx *= lensRadius;
                ly *= lensRadius;
            }
            DrawEdges(cmd, t, b, rt, shutter, lx, ly);
            edgeAccum.Transition(cmd, kUav);
            const float c[8] = {0, 0, 0, 0, (float)width, (float)height, 0, 0};
            edgeAccumulate.Dispatch(pc, edgeSrv, edgeUav, c, 8, Groups(width), Groups(height));
            UavBarrier(cmd);
            ++edgeLayers;
        }
        const bool count = (i == items - 1);   // count the last iteration of the frame
        if (count) {
            const float c[8] = {NextSeed(), studioFloor, 0.0f, (float)job.minSamples, (float)width,
                                (float)height, 0.0f, job.errorThreshold};
            clearCounter.Dispatch(pc, {}, table, c, 8, 1, 1);
            UavBarrier(cmd);
        }
        const float seed = job.stableSampleSeeds && job.hasFrameSeed
                               ? (float)((seedBase * 7919u + 0x10000u + s) & 0xFFFFFFu)
                               : NextSeed();
        const float c[16] = {seed, studioFloor, (float)s, (float)job.minSamples,
                             (float)width, (float)height, 0.0f, job.errorThreshold,
                             shutter, focus, lensRadius, icValid ? 1.0f : 0.0f,
                             (float)job.maxBounces, (float)prepassFine, tiled ? 1.0f : 0.0f,
                             (float)job.lightDebugOff};   // gP3.w: kLightOff* classes switched off
        if (tiled) {
            if (tileGroupsY > 0) render->Dispatch(pc, icSrv, table, c, 16, tilesX, tileGroupsY);
        } else {
            render->Dispatch(pc, icSrv, table, c, 16, Groups(width), Groups(height));
        }
        UavBarrier(cmd);
        ++samples;
        {
            const uint32_t marks[5] = {256u, 512u, 1024u, 2048u, job.maxSamples - 1u};
            for (int k = 0; k < 5; ++k)
                if (samples == marks[k]) {
                    msAt[k] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tBegin).count();
                    activeAt[k] = pg.activeFraction;
                }
        }
        if (count) {
            counter.Transition(cmd, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
            fp.Offset = slot * 512;
            fp.Footprint = {DXGI_FORMAT_R32_UINT, 1, 1, 1, 256};
            CD3DX12_TEXTURE_COPY_LOCATION dst(counterReadback.Get(), fp), src(counter.res.Get(), 0);
            cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            counter.Transition(cmd, kUav);
            slots[slot].counted = true;
            slots[slot].countedSample = s;
        }
        ++slots[slot].items;
    }

    // b) finish or preview
    ++renderFrames;
    if (samples >= job.maxSamples || lastActive == 0) {
        Finish(pc);
        pg.phase = OfflinePhase::Done;
        const auto now = std::chrono::steady_clock::now();
        const auto msSince = [&](std::chrono::steady_clock::time_point a) {
            return std::chrono::duration<double, std::milli>(now - a).count();
        };
        const bool hadPrepass = job.prepass;
        double gpuPre = 0.0;
        for (double v : gpuPrepassMs) gpuPre += v;
        LOG_INFO("OFFLINE TIMING %ux%u prepass=%d rays=%u bounces=%u | wall total %.0f ms, prepass %.0f ms (%u frames), "
                 "render %.0f ms (%u frames) | gpu prepass %.0f ms [%.0f %.0f %.0f %.0f %.0f %.0f], render %.0f ms (partial) | "
                 "samples %u (min %u max %u) active %.4f motion %d lens %d | at 256/512/1k/2k/max: %.0f/%.0f/%.0f/%.0f/%.0f ms active %.4f/%.4f/%.4f/%.4f/%.4f",
                 width, height, hadPrepass ? 1 : 0, job.prepassRays, job.maxBounces, msSince(tBegin),
                 hadPrepass ? std::chrono::duration<double, std::milli>(tRender - tBegin).count() : 0.0, prepassFrames,
                 msSince(hadPrepass ? tRender : tBegin), renderFrames, gpuPre, gpuPrepassMs[0], gpuPrepassMs[1],
                 gpuPrepassMs[2], gpuPrepassMs[3], gpuPrepassMs[4], gpuPrepassMs[5], gpuRenderMs, samples,
                 job.minSamples, job.maxSamples, pg.activeFraction, motion ? 1 : 0, lensRadius > 0.0f ? 1 : 0, msAt[0], msAt[1], msAt[2], msAt[3], msAt[4], activeAt[0], activeAt[1], activeAt[2], activeAt[3], activeAt[4]);
    } else {
        const float c[8] = {0.0f, 0.0f, 0.08f, job.exposure, (float)width, (float)height, 0.12f, (float)edgeLayers};
        DispatchPost(pc, finalize, &ldr, nullptr, nullptr, c, Groups(width), Groups(height));
    }
    cmd->EndQuery(timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2 + 1);
    cmd->ResolveQueryData(timestampHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2, 2,
                          timestampReadback.Get(), slot * 16);

    pg.samples = samples;
    if (pg.phase == OfflinePhase::Render) {
        const float f = std::max((float)samples / (float)job.maxSamples,
                                 samples >= job.minSamples ? 1.0f - pg.activeFraction : 0.0f);
        pg.fraction = std::clamp(f, 0.0f, 0.99f);
    } else {
        pg.fraction = 1.0f;
    }
}

// One prepass level: adaptive irradiance samples, then the cache-lit display (written into accum
// as one sample) and the preview. The last level hands over to the render (accum cleared first).
void OfflineRenderer::Impl::Prepass(PassContext& pc, OfflineProgress& pg) {
    ID3D12GraphicsCommandList* cmd = pc.cmd;
    const uint32_t k = pg.prepassStep;
    const uint32_t stride = prepassFine << (kOfflinePrepassLevels - 1 - k);
    const float studioFloor = (view.studioFloor && !job.exportAlpha) ? 1.0f : 0.0f;
    Texture* E[kOfflinePrepassLevels];
    for (uint32_t l = 0; l < kOfflinePrepassLevels; ++l) E[l] = &preE[l];

    for (uint32_t l = 0; l < kOfflinePrepassLevels; ++l)
        if (l != k) preE[l].Transition(cmd, kSrvAll);
    if (k > 0) preG[k - 1].Transition(cmd, kSrvAll);
    preE[k].Transition(cmd, kUav);
    preG[k].Transition(cmd, kUav);
    D3D12_GPU_DESCRIPTOR_HANDLE uav = pc.transient.UavTable(
        *ctx, {&accum, &albedo, &moments, &gbuf, &counter, &edgeAccum, &preE[k], &preG[k]});
    D3D12_GPU_DESCRIPTOR_HANDLE srv = pc.transient.SrvTable(
        *ctx, {E[0], E[1], E[2], E[3], E[4], E[5], k > 0 ? &preG[k - 1] : nullptr});
    const float c[16] = {NextSeed(), studioFloor, (float)k, (float)stride,
                         (float)width, (float)height, (float)(stride * 2), (float)job.prepassRays,
                         1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, (float)job.lightDebugOff};   // gP3.w
    prepassLevel.Dispatch(pc, srv, uav, c, 16, preE[k].width, preE[k].height);   // a group per sample
    UavBarrier(cmd);

    preE[k].Transition(cmd, kSrvAll);
    preG[k].Transition(cmd, kSrvAll);
    // The cache-lit display with the sample dots is for the still preview only: video frames are shown as the
    // encoded image (App), so they skip the two full-resolution passes per level.
    const bool display = job.still;
    D3D12_GPU_DESCRIPTOR_HANDLE uav2 =
        pc.transient.UavTable(*ctx, {&accum, &albedo, &moments, &gbuf, &counter, &edgeAccum});
    D3D12_GPU_DESCRIPTOR_HANDLE srv2 =
        pc.transient.SrvTable(*ctx, {E[0], E[1], E[2], E[3], E[4], E[5], &preG[k]});
    const float dot = std::max(1.0f, (float)height / 1080.0f * 1.3f);
    const float c2[16] = {NextSeed(), studioFloor, (float)k, (float)stride,
                          (float)width, (float)height, 0.0f, 0.0f,
                          1.0f, 0.0f, 0.0f, 0.0f, dot, 0.0f, 0.0f, (float)job.lightDebugOff};   // gP3.w
    if (display) {
        prepassDisplay.Dispatch(pc, srv2, uav2, c2, 16, Groups(width), Groups(height));
        UavBarrier(cmd);
        const float fin[8] = {0.0f, 0.0f, 0.08f, job.exposure, (float)width, (float)height, 0.12f, 0.0f};
        DispatchPost(pc, finalize, &ldr, nullptr, nullptr, fin, Groups(width), Groups(height));
    }

    if (++pg.prepassStep >= kOfflinePrepassLevels) {
        // edge-aware smoothing of the finest level -> the cache the render reads
        Texture& fineE = preE[kOfflinePrepassLevels - 1];
        Texture& fineG = preG[kOfflinePrepassLevels - 1];
        icFinal.Transition(cmd, kUav);
        D3D12_GPU_DESCRIPTOR_HANDLE uav3 = pc.transient.UavTable(
            *ctx, {&accum, &albedo, &moments, &gbuf, &counter, &edgeAccum, &icFinal});
        D3D12_GPU_DESCRIPTOR_HANDLE srv3 =
            pc.transient.SrvTable(*ctx, {E[0], E[1], E[2], E[3], E[4], E[5], &fineG});
        prepassSmooth.Dispatch(pc, srv3, uav3, c2, 16, Groups(fineE.width), Groups(fineE.height));
        UavBarrier(cmd);
        icFinal.Transition(cmd, kSrvAll);
        icValid = true;
        pg.phase = OfflinePhase::Render;
        clearPending = display;   // the display wrote accum
    }
}

// S9 / S9c: the frame's medium (the single-scatter pass and the GI paths describe one medium). A stage's
// environment.fog replaces the built-in base sigma0 / falloff / tint; the user's density still scales the density.
// mode 1 = the GI paths compute the medium, so the single-scatter pass does not run (no double counting).
GpuMedium OfflineRenderer::Impl::MediumFor(const FrameView& v, const OfflineJobDesc& j) {
    GpuMedium m{};
    const float fogG = v.light.volumetricAnisotropy > -0.99f ? v.light.volumetricAnisotropy : j.volumetricAnisotropy;
    m.g = fogG > -0.99f ? fogG : 0.3f;   // -1 = unset: the punctual lights' built-in constant (as the pass)
    m.sunG = v.light.sunVolumetricG > -0.99f ? v.light.sunVolumetricG : (fogG > -0.99f ? fogG : 0.55f);
    m.sigma0 = (v.light.volumetricSigma0 >= 0.0f ? v.light.volumetricSigma0 : 0.005f) * j.volumetricDensity;
    m.falloff = v.light.volumetricFalloff >= 0.0f ? v.light.volumetricFalloff : 0.02f;
    m.radius = VolumetricMediumRadius(v.light);
    m.tint = v.light.volumetricColor;
    m.numFog = (uint32_t)std::min<size_t>(v.light.fogVolumes.size(), Renderer::kMaxFogVolumes);
    m.maxEvents = kOfflineMediumEvents;
    m.sunVolumetric = v.light.sunVolumetric;
    // Full: only when the haze is on at all, and only when there is something to scatter in.
    m.mode = (j.volumetric && j.volumetricFull && (m.sigma0 > 0.0f || m.numFog > 0)) ? 1u : 0u;
    return m;
}

// Sun shafts and spotlight beams: half-resolution ray march (offline_volumetric.hlsl) + depth-aware blur;
// CSFinalize composites image * transmittance + in-scattered light (volReady).
void OfflineRenderer::Impl::Volumetric(PassContext& pc) {
    ID3D12GraphicsCommandList* cmd = pc.cmd;
    gbuf.Transition(cmd, kSrvAll);
    volA.Transition(cmd, kUav);
    // S9 / S9c: the fog's anisotropy (a stage's, else the job's; -1 = the built-in constants), the local volumes.
    const GpuMedium med = MediumFor(view, job);
    const float fogCount = (float)med.numFog;
    // --light-debug: a class switched off leaves no haze either (sun shafts, spot / point beams, the sky's ambient)
    const uint32_t off = job.lightDebugOff;
    const float sunShare = (off & kLightOffSun) ? 0.0f : view.light.sunVolumetric;
    const float roofSpot = view.light.physicalStageShade ? 6.0f : 3.0f;   // offline_gi.hlsl MediumSpotBoost
    const float spotBoost = (off & kLightOffPunctual) ? 0.0f : roofSpot;
    const float pointBoost = (off & kLightOffPunctual) ? 0.0f : 0.45f;
    const float ambient = (off & kLightOffSky) ? 0.0f : 0.25f * view.light.skyVolumetric;
    const float c0[16] = {med.sigma0, med.falloff, med.radius, med.sunG,
                          (float)width, (float)height, spotBoost, med.g,
                          (float)(seedBase & 0xFFFFu), ambient, pointBoost, med.tint.z,
                          fogCount, sunShare, med.tint.x, med.tint.y};
    volMarch.Dispatch(pc, pc.transient.SrvTable(*ctx, {&gbuf}), pc.transient.UavTable(*ctx, {&volA}), c0, 16,
                      Groups(volA.width), Groups(volA.height));
    UavBarrier(cmd);
    volA.Transition(cmd, kSrvAll);
    volB.Transition(cmd, kUav);
    const float ch[8] = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    volBlur.Dispatch(pc, pc.transient.SrvTable(*ctx, {&gbuf, &volA}), pc.transient.UavTable(*ctx, {&volB}), ch, 8,
                     Groups(volB.width), Groups(volB.height));
    UavBarrier(cmd);
    volB.Transition(cmd, kSrvAll);
    volA.Transition(cmd, kUav);
    const float cv[8] = {0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    volBlur.Dispatch(pc, pc.transient.SrvTable(*ctx, {&gbuf, &volB}), pc.transient.UavTable(*ctx, {&volA}), cv, 8,
                     Groups(volA.width), Groups(volA.height));
    UavBarrier(cmd);
    volReady = true;
}

// FFT convolution bloom: the thresholded quarter-resolution image (bloomA) is convolved with the job's kernel and
// the result replaces bloomA (bloomB is the source copy).
void OfflineRenderer::Impl::ConvolveBloom(PassContext& pc) {
    ID3D12GraphicsCommandList* cmd = pc.cmd;
    bloomA.Transition(cmd, kSrvAll);
    bloomB.Transition(cmd, kUav);
    fft.Convolve(pc, bloomA, bloomB, (float)width / (float)height, job.bloomLook.kernel,
                 kConvolutionBloomGain * job.bloomIntensity / 0.35f);
    UavBarrier(cmd);
    std::swap(bloomA, bloomB);
}

void OfflineRenderer::Impl::Finish(PassContext& pc) {
    const uint32_t w = width, h = height;
    const uint32_t qw = bloomA.width, qh = bloomA.height;
    ID3D12GraphicsCommandList* cmd = pc.cmd;

    // Debug views (job.debugView): Raw hands the un-denoised radiance to the unchanged chain below (the first CSDenoise
    // dispatch only copies its input, gP0.z), so it differs from the final image by the denoiser alone; the data views
    // (heat maps, guides) are written by CSFinalize and skip the effect stacks.
    const bool rawView = job.debugView == OfflineDebug::Raw;
    const bool dataView = job.debugView > OfflineDebug::Raw;
    const float d0[8] = {1.0f, 0.0f, rawView ? 1.0f : 0.0f, 0.0f, (float)w, (float)h, 0.0f, 0.0f};
    DispatchPost(pc, denoise, &denoiseA, nullptr, nullptr, d0, Groups(w), Groups(h));
    if (!rawView) {
        const float d1[8] = {2.0f, 1.0f, 0.0f, 0.0f, (float)w, (float)h, 0.0f, 0.0f};
        DispatchPost(pc, denoise, &denoiseB, &denoiseA, nullptr, d1, Groups(w), Groups(h));
        const float d2[8] = {4.0f, 2.0f, 0.0f, 0.0f, (float)w, (float)h, 0.0f, 0.0f};
        DispatchPost(pc, denoise, &denoiseA, &denoiseB, nullptr, d2, Groups(w), Groups(h));
    }

    // S9c: in full mode the GI paths computed the medium (no single-scatter composite: no double counting).
    const bool singlePass = job.volumetric && MediumFor(view, job).mode == 0;
    // The outlines and the packs' particles are rasterised over that image, without the haze between them and the camera:
    // against a bright shaft the petals in it turned black. Under a roof (environment.shade "physical") the layer takes the
    // single-scatter haze at the surface behind it, as the real-time frame's order gives it (the stages before keep theirs).
    volLayerOnly = job.volumetric && !singlePass && view.light.physicalStageShade && !view.worlds.empty();
    if ((singlePass || volLayerOnly) && volMarch && volA) Volumetric(pc);

    // Shader packs (job.effects; none = nothing below changes). The pre-bloom share runs on the lit HDR image, in the
    // real-time frame's order: albedo, volumetric light and outlines composed in (CSLitCompose). Bloom then reads the
    // effect's output and CSFinalize skips that composition (lit = 1). The post share runs on the finished sRGB image.
    const bool preFx = !dataView && effectPre.Ready(*ctx, job.effects);
    const bool postFx = !dataView && effectPost.Ready(*ctx, job.effects);
    const bool lit = preFx;
    if (preFx || postFx) EffectInputs(pc);
    if (preFx) {
        const float lc[8] = {0.0f, 0.0f, 0.0f, 0.0f, (float)w, (float)h, 0.0f, (float)edgeLayers};
        DispatchPost(pc, litCompose, &litA, &denoiseA, nullptr, lc, Groups(w), Groups(h));
        effectPre.RunOffline(pc, job.effects, litA, litB, fxDepth, fxVel, fxNormal, &job, &gbufId);
    }

    const bool convolve = job.bloomConvolution && fft;
    if (job.bloom) {
        const float bd[8] = {job.bloomThreshold / 1.1f, lit ? 1.0f : 0.0f, 0.0f, 0.0f, (float)w, (float)h, 0.0f, 0.0f};
        DispatchPost(pc, bloomDown, &bloomA, lit ? &litA : nullptr, nullptr, bd, Groups(qw), Groups(qh));
        if (convolve) {
            ConvolveBloom(pc);
        } else {
            const float bh[8] = {1.0f, 0.0f, 0.0f, 0.0f, (float)qw, (float)qh, 0.0f, 0.0f};
            const float bv[8] = {0.0f, 1.0f, 0.0f, 0.0f, (float)qw, (float)qh, 0.0f, 0.0f};
            DispatchPost(pc, bloomBlur, &bloomB, nullptr, &bloomA, bh, Groups(qw), Groups(qh));
            DispatchPost(pc, bloomBlur, &bloomA, nullptr, &bloomB, bv, Groups(qw), Groups(qh));
            DispatchPost(pc, bloomBlur, &bloomB, nullptr, &bloomA, bh, Groups(qw), Groups(qh));
            DispatchPost(pc, bloomBlur, &bloomA, nullptr, &bloomB, bv, Groups(qw), Groups(qh));
        }
    }

    const float fin[8] = {1.0f, job.bloom ? 1.0f : 0.0f, convolve ? kConvolutionBloomIntensity : 0.08f * job.bloomIntensity / 0.35f, job.exposure,
                          (float)w, (float)h, 0.12f, (float)edgeLayers};
    DispatchPost(pc, finalize, &ldr, lit ? &litA : &denoiseA, &bloomA, fin, Groups(w), Groups(h), lit ? 1.0f : 0.0f);
    if (postFx) effectPost.RunOffline(pc, job.effects, ldr, ldrB, fxDepth, fxVel, fxNormal, &job, &gbufId);
    // M5b: the MME post effects run on the same sRGB image, after the pack post effects (ping-pong through ldrB).
    // M5c: the effect objects' post/scene parts join the chain (their panel is `(self)`).
    if (mme && !dataView) {
        std::vector<MmeEffectEntry> chain = job.mmeEffects;
        for (const MmeEffectObject& o : view.mmeEffectObjects) {
            if (!o.enabled || o.fx.empty()) continue;
            MmeEffectEntry e;
            e.file = o.fx;
            e.x = o.panel.x; e.y = o.panel.y; e.z = o.panel.z;
            e.rx = DirectX::XMConvertToDegrees(o.panel.rx);
            e.ry = DirectX::XMConvertToDegrees(o.panel.ry);
            e.rz = DirectX::XMConvertToDegrees(o.panel.rz);
            e.si = o.panel.si; e.tr = o.panel.tr; e.visible = o.panel.visible;
            chain.push_back(std::move(e));
        }
        if (!chain.empty()) mmePost.RunOffline(pc, chain, ldr, ldrB);
    }
    // M8b: the video layers, frame-exact for this time, after the post stack. The background fills where the
    // G-buffer is sky first, then the overlay composites over the image. RunOffline is a no-op (returns false) when
    // the frame has no layer of its kind. A data view (samples / error / albedo / normal) is read by its colours, so
    // nothing composites over it.
    if (!dataView) {
        if (gbuf) videoBg.RunOffline(pc, ldr, gbuf);
        videoOverlay.RunOffline(pc, ldr, ldrB);
    }
}

OfflineRenderer::OfflineRenderer() = default;
OfflineRenderer::~OfflineRenderer() = default;

bool OfflineRenderer::Initialize(Dx12Context& ctx, const std::filesystem::path& shaderDir, const std::atomic<bool>* cancel) {
    impl_ = std::make_unique<Impl>();
    impl_->ctx = &ctx;
    if (!RtPipelinesSupported(ctx)) return false;
    Impl& m = *impl_;

    m.shaderDir = shaderDir;
    const std::filesystem::path gi = shaderDir / L"offline_gi.hlsl";
    const std::filesystem::path post = shaderDir / L"offline_post.hlsl";
    const auto cancelled = [cancel] { return cancel && cancel->load(); };
    bool ok = true;
    ok &= m.clearImage.Create(ctx, gi, "CSClearImage");
    ok &= m.clearCounter.Create(ctx, gi, "CSClearCounter");
    if (!m.clearTiles.Create(ctx, gi, "CSClearTiles") || !m.activeTiles.Create(ctx, gi, "CSActiveTiles"))
        m.activeTiles = {};   // optional: the tail then keeps dispatching the whole image
    if (cancelled()) return false;
    ok &= m.defaultRender.Create(ctx, gi, "CSRender");
    m.render = &m.defaultRender;
    if (cancelled()) return false;
    ok &= m.prepassLevel.Create(ctx, gi, "CSPrepassLevel");
    if (cancelled()) return false;
    ok &= m.prepassDisplay.Create(ctx, gi, "CSPrepassDisplay");
    ok &= m.prepassSmooth.Create(ctx, gi, "CSPrepassSmooth");
    if (cancelled()) return false;
    ok &= m.denoise.Create(ctx, post, "CSDenoise");
    ok &= m.bloomDown.Create(ctx, post, "CSBloomDown");
    ok &= m.bloomBlur.Create(ctx, post, "CSBloomBlur");
    ok &= m.finalize.Create(ctx, post, "CSFinalize");
    ok &= m.edgeAccumulate.Create(ctx, post, "CSEdgeAccum");
    ok &= m.litCompose.Create(ctx, post, "CSLitCompose");
    ok &= m.effectNormal.Create(ctx, post, "CSEffectNormal");
    ok &= m.effectVelocity.Create(ctx, post, "CSEffectVelocity");
    ok &= m.effectDepth.Create(ctx, shaderDir / L"offline_effect.hlsl", "CSEffectDepth");
    // the packs' effect.hlsl is compiled lazily from the shader directory (as the real-time passes do)
    if (cancelled()) return false;
    m.effectPre.CreatePipelines(ctx, shaderDir, 0);
    m.effectPost.CreatePipelines(ctx, shaderDir, 0);
    m.mmePost.CreatePipelines(ctx, shaderDir, 0);
    // M8b: the video layers (the background PSO must exist even when it draws nothing; a failure only disables it).
    if (!m.videoBg.CreatePipelines(ctx, shaderDir, 0)) LOG_WARN("offline renderer: video background unavailable");
    if (!m.videoOverlay.CreatePipelines(ctx, shaderDir, 0)) LOG_WARN("offline renderer: video overlay unavailable");
    if (cancelled()) return false;
    if (!ok) {
        LOG_ERROR("offline renderer: compute pipeline creation failed");
        return false;
    }
    // Optional effects: a failure only disables the effect.
    {
        const std::filesystem::path vol = shaderDir / L"offline_volumetric.hlsl";
        if (!(m.volMarch.Create(ctx, vol, "CSVolMarch") && m.volBlur.Create(ctx, vol, "CSVolBlur"))) {
            LOG_WARN("offline renderer: volumetric light unavailable");
            m.volMarch = {};
            m.volBlur = {};
        }
        m.fft.Create(ctx, shaderDir, L"offline.fft");
    }

    // Outline layer: raster inverted hull at the offline image size (4x MSAA).
    ID3D12Device* device = ctx.Device();
    CD3DX12_ROOT_PARAMETER params[8];
    params[0].InitAsConstantBufferView(0, 0, D3D12_SHADER_VISIBILITY_ALL);
    params[1].InitAsConstantBufferView(1, 0, D3D12_SHADER_VISIBILITY_ALL);
    params[2].InitAsShaderResourceView(0, 0, D3D12_SHADER_VISIBILITY_VERTEX);
    CD3DX12_DESCRIPTOR_RANGE table;
    table.Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 1);
    params[3].InitAsDescriptorTable(1, &table, D3D12_SHADER_VISIBILITY_ALL);   // ALL: PackEdge may run in the VS
    params[4].InitAsConstants(4, 2, 0, D3D12_SHADER_VISIBILITY_VERTEX);        // EdgeCB b2
    params[5].InitAsShaderResourceView(4, 0, D3D12_SHADER_VISIBILITY_VERTEX);   // previous bones t4
    CD3DX12_DESCRIPTOR_RANGE packTable;   // pack outlines: pack_api.hlsli gPackTex (t0, space5)
    packTable.Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kPackMaxTextures, 0, 5);
    params[6].InitAsDescriptorTable(1, &packTable, D3D12_SHADER_VISIBILITY_ALL);
    params[7].InitAsConstantBufferView(6, 0, D3D12_SHADER_VISIBILITY_ALL);   // params.ext slots (b6)
    CD3DX12_STATIC_SAMPLER_DESC samplers[2];
    samplers[0].Init(0, D3D12_FILTER_ANISOTROPIC, D3D12_TEXTURE_ADDRESS_MODE_WRAP,
                     D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_WRAP, 0, 8);
    samplers[1].Init(1, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,   // gClamp (pack API)
                     D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
    CD3DX12_ROOT_SIGNATURE_DESC rs;
    rs.Init(8, params, 2, samplers, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);
    if (!CreateRootSignature(device, rs, m.edgeRootSig, "OfflineRenderer: edge root signature")) return false;

    const std::filesystem::path edge = shaderDir / L"offline_edge.hlsl";
    ComPtr<ID3DBlob> vsDepth = CompileShader(edge, "VSDepth", "vs_5_1");
    ComPtr<ID3DBlob> psDepth = CompileShader(edge, "PSDepth", "ps_5_1");
    ComPtr<ID3DBlob> vsEdge = CompileShader(edge, "VSEdge", "vs_5_1");
    ComPtr<ID3DBlob> psEdge = CompileShader(edge, "PSEdge", "ps_5_1");
    if (!vsDepth || !psDepth || !vsEdge || !psEdge) return false;

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
    pso.InputLayout = {kMmdLayout, (UINT)std::size(kMmdLayout)};
    pso.pRootSignature = m.edgeRootSig.Get();
    pso.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    pso.RasterizerState.MultisampleEnable = TRUE;
    pso.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
    pso.DepthStencilState = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    pso.SampleMask = UINT_MAX;
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 1;
    pso.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso.SampleDesc.Count = 4;

    pso.VS = {vsDepth->GetBufferPointer(), vsDepth->GetBufferSize()};
    pso.PS = {psDepth->GetBufferPointer(), psDepth->GetBufferSize()};
    pso.BlendState.RenderTarget[0].RenderTargetWriteMask = 0;  // depth only
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    if (!CheckHr(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&m.depthCullBack)),
                 "OfflineRenderer: PSO depth back"))
        return false;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    if (!CheckHr(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&m.depthNoCull)),
                 "OfflineRenderer: PSO depth no cull"))
        return false;

    pso.VS = {vsEdge->GetBufferPointer(), vsEdge->GetBufferSize()};
    pso.PS = {psEdge->GetBufferPointer(), psEdge->GetBufferSize()};
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_FRONT;
    {
        auto& rt = pso.BlendState.RenderTarget[0];
        rt.BlendEnable = TRUE;
        rt.SrcBlend = D3D12_BLEND_ONE;
        rt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        rt.BlendOp = D3D12_BLEND_OP_ADD;
        rt.SrcBlendAlpha = D3D12_BLEND_ONE;
        rt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
        rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    if (!CheckHr(device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&m.edgePso)), "OfflineRenderer: PSO edge"))
        return false;
    m.edgeDesc = pso;   // pack outline PSOs (PreparePackEdges) replace VS / PS
    m.edgeDesc.VS = {};
    m.edgeDesc.PS = {};

    // Present (present.hlsl, same as PresentPass::CreatePipelines).
    CD3DX12_DESCRIPTOR_RANGE presentRange[1];
    presentRange[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND);
    CD3DX12_ROOT_PARAMETER presentParams[1];
    presentParams[0].InitAsDescriptorTable(1, presentRange, D3D12_SHADER_VISIBILITY_PIXEL);
    CD3DX12_STATIC_SAMPLER_DESC presentSampler[1];
    presentSampler[0].Init(0, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                           D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
    CD3DX12_ROOT_SIGNATURE_DESC presentRs;
    presentRs.Init(1, presentParams, 1, presentSampler, D3D12_ROOT_SIGNATURE_FLAG_NONE);
    if (!CreateRootSignature(device, presentRs, m.presentRootSig, "OfflineRenderer: present root signature"))
        return false;

    ComPtr<ID3DBlob> vsPresent = CompileShader(shaderDir / L"present.hlsl", "VSFullscreen", "vs_5_1");
    ComPtr<ID3DBlob> psPresent = CompileShader(shaderDir / L"present.hlsl", "PSPresent", "ps_5_1");
    if (!vsPresent || !psPresent) return false;

    D3D12_GRAPHICS_PIPELINE_STATE_DESC presentPso{};
    presentPso.pRootSignature = m.presentRootSig.Get();
    presentPso.RasterizerState = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
    presentPso.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    presentPso.BlendState = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
    presentPso.DepthStencilState.DepthEnable = FALSE;
    presentPso.DepthStencilState.StencilEnable = FALSE;
    presentPso.SampleMask = UINT_MAX;
    presentPso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    presentPso.NumRenderTargets = 1;
    presentPso.RTVFormats[0] = Dx12Context::kBackBufferFormat;
    presentPso.SampleDesc.Count = 1;
    presentPso.VS = {vsPresent->GetBufferPointer(), vsPresent->GetBufferSize()};
    presentPso.PS = {psPresent->GetBufferPointer(), psPresent->GetBufferSize()};
    if (!CheckHr(device->CreateGraphicsPipelineState(&presentPso, IID_PPV_ARGS(&m.presentPso)),
                 "OfflineRenderer: present PSO"))
        return false;

    // Per-image constants (persistently mapped; written only in Begin while the GPU is idle).
    m.sceneCb = CreateMappedUpload(device, kSceneCbSize, &m.sceneCbMapped, L"offline.sceneCb");
    m.lightBuf = CreateMappedUpload(device, kLightBytes, &m.lightMapped, L"offline.lights");
    // S9: the local fog volumes of the job (GpuFogVolume; zeroed entries when the job has none)
    m.fogBuf = CreateMappedUpload(device, kFogBytes, &m.fogMapped, L"offline.fogvolumes");
    // S9c: the frame's in-path medium (one GpuMedium; mode 0 = the GI paths ignore it)
    m.mediumBuf = CreateMappedUpload(device, kMediumBytes, &m.mediumMapped, L"offline.medium");
    // S7a: the image's light pick CDF (kLightCdfMax floats, read through the bindless buffer table)
    m.lightCdfBuf = CreateMappedUpload(device, kLightCdfBytes, &m.lightCdfMapped, L"offline.lightcdf");
    if (!m.sceneCb || !m.lightBuf || !m.fogBuf || !m.mediumBuf || !m.lightCdfBuf) return false;
    m.lightCdfSrv = ctx.SrvHeap().Allocate(1);
    if (m.lightCdfSrv == DescriptorHeap::kInvalid) return false;
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R32_TYPELESS;   // raw ByteAddressBuffer (the shaders' bindless buffer table)
        srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Buffer.NumElements = kLightCdfMax;
        srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        device->CreateShaderResourceView(m.lightCdfBuf.Get(), &srv, ctx.SrvHeap().Cpu(m.lightCdfSrv));
    }

    // S7b: the image's gobo table (one GpuGobo per punctual light, raw SRV in the bindless buffer table)
    m.goboBuf = CreateMappedUpload(device, kGoboBytes, &m.goboMapped, L"offline.gobos");
    if (!m.goboBuf) return false;
    m.goboSrv = ctx.SrvHeap().Allocate(1);
    if (m.goboSrv == DescriptorHeap::kInvalid) return false;
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R32_TYPELESS;   // raw ByteAddressBuffer (the shaders' bindless buffer table)
        srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Buffer.NumElements = kGoboBytes / sizeof(uint32_t);
        srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        device->CreateShaderResourceView(m.goboBuf.Get(), &srv, ctx.SrvHeap().Cpu(m.goboSrv));
    }

    // S8a: the image's emissive-triangle pick table (kEmissiveTriMax entries, read through the bindless buffer table)
    m.emissiveTriBuf = CreateMappedUpload(device, kEmissiveTriBytes, &m.emissiveTriMapped, L"offline.emissivetris");
    m.emissiveCdfBuf = CreateMappedUpload(device, kEmissiveCdfBytes, (uint8_t**)&m.emissiveCdfMapped,
                                          L"offline.emissivecdf");
    m.emissiveBaseBuf = CreateMappedUpload(device, kEmissiveBaseBytes, (uint8_t**)&m.emissiveBaseMapped,
                                           L"offline.emissivebase");
    if (!m.emissiveTriBuf || !m.emissiveCdfBuf || !m.emissiveBaseBuf) return false;
    m.emissiveTriSrv = ctx.SrvHeap().Allocate(1);
    m.emissiveCdfSrv = ctx.SrvHeap().Allocate(1);
    m.emissiveBaseSrv = ctx.SrvHeap().Allocate(1);
    if (m.emissiveTriSrv == DescriptorHeap::kInvalid || m.emissiveCdfSrv == DescriptorHeap::kInvalid ||
        m.emissiveBaseSrv == DescriptorHeap::kInvalid)
        return false;
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R32_TYPELESS;   // raw ByteAddressBuffer (the shaders' bindless buffer table)
        srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        srv.Buffer.NumElements = kEmissiveTriMax * (sizeof(GpuEmissiveTri) / 4);
        device->CreateShaderResourceView(m.emissiveTriBuf.Get(), &srv, ctx.SrvHeap().Cpu(m.emissiveTriSrv));
        srv.Buffer.NumElements = kEmissiveTriMax;
        device->CreateShaderResourceView(m.emissiveCdfBuf.Get(), &srv, ctx.SrvHeap().Cpu(m.emissiveCdfSrv));
        srv.Buffer.NumElements = kEmissiveBaseMax;
        device->CreateShaderResourceView(m.emissiveBaseBuf.Get(), &srv, ctx.SrvHeap().Cpu(m.emissiveBaseSrv));
    }

    // Readbacks, one entry per frame slot.
    D3D12_HEAP_PROPERTIES readback{D3D12_HEAP_TYPE_READBACK};
    CD3DX12_RESOURCE_DESC crDesc = CD3DX12_RESOURCE_DESC::Buffer((uint64_t)kSlots * 512);
    if (!CheckHr(device->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &crDesc,
                                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                 IID_PPV_ARGS(&m.counterReadback)),
                 "OfflineRenderer: counter readback"))
        return false;
    if (!CheckHr(device->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &crDesc,
                                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                 IID_PPV_ARGS(&m.tileReadback)),
                 "OfflineRenderer: tile readback"))
        return false;
    D3D12_QUERY_HEAP_DESC qh{};
    qh.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qh.Count = 2 * kSlots;
    if (!CheckHr(device->CreateQueryHeap(&qh, IID_PPV_ARGS(&m.timestampHeap)), "OfflineRenderer: timestamp heap"))
        return false;
    CD3DX12_RESOURCE_DESC trDesc = CD3DX12_RESOURCE_DESC::Buffer((uint64_t)kSlots * 16);
    if (!CheckHr(device->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &trDesc,
                                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                 IID_PPV_ARGS(&m.timestampReadback)),
                 "OfflineRenderer: timestamp readback"))
        return false;
    ctx.Queue()->GetTimestampFrequency(&m.timestampFrequency);

    if (!m.counter.Create(ctx, 1, 1, DXGI_FORMAT_R32_UINT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kUav,
                          L"offline.counter"))
        return false;
    m.worldPass.CreatePipelines(ctx, shaderDir, 4);
    // S9b-2: the offline renderer's own sky environment buffer (built once per image in Begin)
    m.skyEnv.Create(ctx, shaderDir);
    return true;
}

void OfflineRenderer::Shutdown() {
    if (!impl_) return;
    Impl& m = *impl_;
    Dx12Context& ctx = *m.ctx;
    for (Texture& tex : m.preE) tex.Release(ctx);
    for (Texture& tex : m.preG) tex.Release(ctx);
    m.icFinal.Release(ctx);
    m.fft.Release(ctx);
    for (Texture* t : {&m.accum, &m.albedo, &m.moments, &m.gbuf, &m.edgeLayer, &m.edgeAccum, &m.denoiseA, &m.denoiseB, &m.ldr, &m.bloomA, &m.bloomB, &m.edgeColorMsaa,
                       &m.edgeDepthMsaa, &m.edgeNormalMsaa, &m.edgeVelocityMsaa, &m.mmeShadowMap, &m.mmeShadowDepth,
                       &m.counter, &m.tileList, &m.volA, &m.volB, 
                       &m.litA, &m.litB, &m.ldrB, &m.fxDepth, &m.fxNormal, &m.fxVel, &m.gbufId})
        t->Release(ctx);
    if (m.sceneCb && m.sceneCbMapped) m.sceneCb->Unmap(0, nullptr);
    if (m.lightBuf && m.lightMapped) m.lightBuf->Unmap(0, nullptr);
    if (m.fogBuf && m.fogMapped) m.fogBuf->Unmap(0, nullptr);
    if (m.mediumBuf && m.mediumMapped) m.mediumBuf->Unmap(0, nullptr);
    if (m.lightCdfBuf && m.lightCdfMapped) m.lightCdfBuf->Unmap(0, nullptr);
    if (m.lightCdfSrv != DescriptorHeap::kInvalid) ctx.SrvHeap().Free(m.lightCdfSrv, 1);
    m.lightCdfSrv = DescriptorHeap::kInvalid;
    // S7b: the gobo table
    if (m.goboBuf && m.goboMapped) m.goboBuf->Unmap(0, nullptr);
    if (m.goboSrv != DescriptorHeap::kInvalid) ctx.SrvHeap().Free(m.goboSrv, 1);
    m.goboSrv = DescriptorHeap::kInvalid;
    // S8a: the emissive-triangle pick table
    if (m.emissiveTriBuf && m.emissiveTriMapped) m.emissiveTriBuf->Unmap(0, nullptr);
    if (m.emissiveCdfBuf && m.emissiveCdfMapped) m.emissiveCdfBuf->Unmap(0, nullptr);
    if (m.emissiveBaseBuf && m.emissiveBaseMapped) m.emissiveBaseBuf->Unmap(0, nullptr);
    for (uint32_t* srv : {&m.emissiveTriSrv, &m.emissiveCdfSrv, &m.emissiveBaseSrv}) {
        if (*srv != DescriptorHeap::kInvalid) ctx.SrvHeap().Free(*srv, 1);
        *srv = DescriptorHeap::kInvalid;
    }
    m.emissiveTriMapped = nullptr;
    m.emissiveCdfMapped = nullptr;
    m.emissiveBaseMapped = nullptr;
    m.emissiveTriBuf.Reset();
    m.emissiveCdfBuf.Reset();
    m.emissiveBaseBuf.Reset();
    m.sceneCbMapped = m.lightMapped = m.fogMapped = m.mediumMapped = nullptr;
    m.lightCdfMapped = nullptr;
    m.goboMapped = nullptr;
    m.sceneCb.Reset();
    m.lightBuf.Reset();
    m.fogBuf.Reset();
    m.mediumBuf.Reset();
    m.lightCdfBuf.Reset();
    m.goboBuf.Reset();
    m.counterReadback.Reset();
    m.timestampReadback.Reset();
    m.timestampHeap.Reset();
    m.timestampFrequency = 0;
    m.skyEnv.Release(ctx);
    m.edgeRootSig.Reset();
    m.depthCullBack.Reset();
    m.depthNoCull.Reset();
    m.edgePso.Reset();
    m.packEdgePsos.clear();
    m.presentRootSig.Reset();
    m.presentPso.Reset();
    m.worldPass.ReleaseTargets(ctx);
    m.list.Reset();
    m.alloc.Reset();
    m.ptVariants.Clear(m.ctx);
    m.render = &m.defaultRender;
    m.ctx = nullptr;
    impl_.reset();
    progress_ = {};
}

WorldPass* OfflineRenderer::Worlds() { return impl_ ? &impl_->worldPass : nullptr; }

void OfflineRenderer::Begin(ID3D12GraphicsCommandList* cmd, TransientDescriptors& transient,
                            const BuiltinTextures* builtin, RtScene& rt, const FrameView& view,
                            const SceneConstants& sc, const GpuLight* lights, uint32_t lightCount,
                            const float* lightCdf, uint32_t lightCdfCount, const GpuFogVolume* fogVolumes,
                            uint32_t fogVolumeCount, const OfflineJobDesc& job, uint64_t frame,
                            const EmissiveTable& emissive, MmeRuntime* mme, MmeSkin* mmeSkin, const GpuGobo* gobos) {
    if (!impl_) return;
    Impl& m = *impl_;

    // 1. job state
    m.view = view;
    m.job = job;
    m.mme = mme;
    m.mmeSkin = mmeSkin;
    m.sceneCpu = sc;
    m.job.maxSamples = std::max(1u, m.job.maxSamples);
    m.job.minSamples = std::min(m.job.minSamples, m.job.maxSamples);
    m.frame = frame;
    ++m.serial;
    m.seedBase = m.job.hasFrameSeed ? (m.job.frameSeed + 1u) : m.serial;
    m.dispatchSeed = 0;
    m.samples = 0;
    m.lastActive = UINT32_MAX;
    m.edgeLayers = 0;
    m.volReady = false;
    m.motion = view.motionBlur;
    // M5b: the readiness hold restarts per image; the shadow map and the skin generation latch per image too.
    m.mmeWaitStart = std::chrono::steady_clock::now();
    m.mmeWaitDone = false;
    m.mmeShadowDone = false;
    m.focus = view.focusDistance;
    // an effect pack that replaces the depth of field (pack.json "replaces": ["dof"]) draws it on the image instead
    const bool lensDof = job.dof && !EffectStackReplacesDof(job.effects);
    const float aperture = lensDof ? job.dofAperture * std::max(0.0f, view.apertureScale) : 0.0f;
    m.lensRadius = view.focusDistance > 0.0f && aperture > 0.0f ? kLensScale * aperture * view.focusDistance : 0.0f;
    // itemsPerFrame carries over: consecutive images (video) cost about the same per dispatch
    for (Impl::Slot& s : m.slots) { s.counted = false; s.timed = false; s.tiled = false; }
    m.tBegin = m.tRender = std::chrono::steady_clock::now();
    for (double& v : m.gpuPrepassMs) v = 0.0;
    m.gpuRenderMs = 0.0;
    m.prepassFrames = m.renderFrames = 0;
    m.lastTiles = UINT32_MAX;
    for (int k = 0; k < 5; ++k) { m.msAt[k] = 0.0; m.activeAt[k] = 0.0f; }

    // 1b. PT pack pipeline selection
    m.render = m.ptVariants.Resolve(*m.ctx, m.shaderDir, m.view.models, m.defaultRender, "offline_gi.hlsl", "CSRender", "offline");
    m.PreparePackEdges();

    // 2. per-image constants
    memcpy(m.sceneCbMapped, &sc, sizeof(sc));
    memset(m.lightMapped, 0, kLightBytes);
    memcpy(m.lightMapped, lights, (size_t)std::min(lightCount, Renderer::kMaxPunctualLights) * sizeof(GpuLight));
    // S7a: the image's light pick CDF (zeroed past the count, so no stale weights linger)
    memset(m.lightCdfMapped, 0, kLightCdfBytes);
    if (lightCdf && lightCdfCount)
        memcpy(m.lightCdfMapped, lightCdf, (size_t)std::min(lightCdfCount, kLightCdfMax) * sizeof(float));
    // S7b: the image's gobo table (zeroed = no light has a gobo: SrvHeap index -1, rotation 0, scale 1, no mip bias)
    for (uint32_t i = 0; i < Renderer::kMaxPunctualLights; ++i) {
        GpuGobo g{-1.0f, 0.0f, 1.0f, 0.0f};
        memcpy(m.goboMapped + (size_t)i * sizeof(GpuGobo), &g, sizeof(g));
    }
    if (gobos)
        memcpy(m.goboMapped, gobos, (size_t)Renderer::kMaxPunctualLights * sizeof(GpuGobo));
    // S8a: the image's emissive-triangle pick table (zeroed past the count; the base table reads 0xFFFFFFFF where no
    // geometry emits, so a stale range can never be sampled)
    memset(m.emissiveTriMapped, 0, kEmissiveTriBytes);
    memset(m.emissiveCdfMapped, 0, kEmissiveCdfBytes);
    memset(m.emissiveBaseMapped, 0xFF, kEmissiveBaseBytes);
    if (emissive.triCount > 0 && emissive.tris && emissive.cdf) {
        const uint32_t count = std::min(emissive.triCount, kEmissiveTriMax);
        memcpy(m.emissiveTriMapped, emissive.tris, (size_t)count * sizeof(GpuEmissiveTri));
        memcpy(m.emissiveCdfMapped, emissive.cdf, (size_t)count * sizeof(float));
        if (emissive.base && emissive.baseCount)
            memcpy(m.emissiveBaseMapped, emissive.base,
                   (size_t)std::min(emissive.baseCount, kEmissiveBaseMax) * sizeof(uint32_t));
    }
    // S9: the local fog volumes (zeroed past the count; an empty list leaves every entry zero = no medium)
    memset(m.fogMapped, 0, kFogBytes);
    if (fogVolumes && fogVolumeCount)
        memcpy(m.fogMapped, fogVolumes,
               (size_t)std::min(fogVolumeCount, Renderer::kMaxFogVolumes) * sizeof(GpuFogVolume));
    // S9c: the frame's in-path medium for the GI paths (GpuMedium::mode 1 = the GI paths compute the medium, so the
    // single-scatter pass does not run)
    const GpuMedium medium = m.MediumFor(m.view, m.job);
    memcpy(m.mediumMapped, &medium, kMediumBytes);

    // 3. image targets
    const bool created = m.EnsureTargets(m.job.width, m.job.height);
    if (!m.ldr) return;

    // 6. clears
    PassContext pc = m.Pc(cmd, transient, builtin, rt);
    D3D12_GPU_DESCRIPTOR_HANDLE table = m.GiTable(cmd, transient);
    const float studioFloor = m.view.studioFloor ? 1.0f : 0.0f;
    // S9b-2: the image's sky environment, once per image before the first iteration (the prepass gather paths and
    // every render vertex light-sample it). Fills SceneConstants::skyEnvParams, so the image's constants go up again.
    {
        SceneConstants skySc = m.sceneCpu;
        m.skyEnv.Build(pc, skySc);
        if (skySc.skyEnvParams.x != m.sceneCpu.skyEnvParams.x) {
            m.sceneCpu = skySc;
            memcpy(m.sceneCbMapped, &m.sceneCpu, sizeof(m.sceneCpu));
        }
    }
    {
        const float c[8] = {m.NextSeed(), studioFloor, 0.0f, (float)m.job.minSamples, (float)m.job.width,
                            (float)m.job.height, 0.0f, m.job.errorThreshold};
        m.clearImage.Dispatch(pc, {}, table, c, 8, Groups(m.job.width), Groups(m.job.height));
        m.UavBarrier(cmd);
    }

    // 7. preview (only when ldr was just created: otherwise the previous image stays until the first samples)
    if (created) {
        const float c[8] = {0.0f, 0.0f, 0.08f, 1.0f, (float)m.job.width, (float)m.job.height, 0.12f, 0.0f};
        m.DispatchPost(pc, m.finalize, &m.ldr, nullptr, nullptr, c, Groups(m.job.width), Groups(m.job.height));
    }

    // 8. progress
    progress_ = {};
    progress_.phase = m.job.prepass ? OfflinePhase::Prepass : OfflinePhase::Render;
    progress_.prepassSteps = m.job.prepass ? kOfflinePrepassLevels : 0;
    m.clearPending = false;
    m.icValid = false;
    progress_.width = m.job.width;
    progress_.height = m.job.height;
    progress_.minSamples = m.job.minSamples;
    progress_.maxSamples = m.job.maxSamples;
    progress_.fraction = 0.0f;

    // 9. this frame's first share of work
    m.Work(cmd, transient, builtin, rt, progress_);
}

void OfflineRenderer::Render(ID3D12GraphicsCommandList* cmd, TransientDescriptors& transient,
                             const BuiltinTextures* builtin, RtScene& rt) {
    if (!impl_ || progress_.phase == OfflinePhase::Idle || progress_.phase == OfflinePhase::Done) return;
    impl_->Work(cmd, transient, builtin, rt, progress_);
}

void OfflineRenderer::Present(ID3D12GraphicsCommandList* cmd, TransientDescriptors& transient, float rect[4],
                              const float area[4]) {
    rect[0] = rect[1] = rect[2] = rect[3] = 0;
    if (!impl_) return;
    Impl& m = *impl_;
    Dx12Context& ctx = *m.ctx;

    D3D12_CPU_DESCRIPTOR_HANDLE rtv = ctx.BackBufferRtv();
    cmd->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    cmd->ClearRenderTargetView(rtv, black, 0, nullptr);

    const float bw = (float)ctx.Width();
    const float bh = (float)ctx.Height();
    D3D12_VIEWPORT fullViewport{0.0f, 0.0f, bw, bh, 0.0f, 1.0f};
    D3D12_RECT fullScissor{0, 0, (LONG)bw, (LONG)bh};
    if (!m.ldr) {  // nothing rendered yet: keep the clean black surface
        cmd->RSSetViewports(1, &fullViewport);
        cmd->RSSetScissorRects(1, &fullScissor);
        return;
    }
    Texture& ldr = m.ldr;
    FitInArea(area, (float)ldr.width, (float)ldr.height, rect);
    D3D12_VIEWPORT viewport{rect[0], rect[1], rect[2], rect[3], 0.0f, 1.0f};
    cmd->RSSetViewports(1, &viewport);
    cmd->RSSetScissorRects(1, &fullScissor);

    ldr.Transition(cmd, kSrvAll);  // normally already in ALL_SHADER_RESOURCE
    cmd->SetGraphicsRootSignature(m.presentRootSig.Get());
    cmd->SetPipelineState(m.presentPso.Get());
    cmd->SetGraphicsRootDescriptorTable(0, transient.SrvTable(ctx, {&ldr}));
    cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cmd->DrawInstanced(3, 1, 0, 0);

    // Contract: UI draws next with the full back buffer visible.
    cmd->RSSetViewports(1, &fullViewport);
    cmd->RSSetScissorRects(1, &fullScissor);
}

void OfflineRenderer::Cancel() { progress_ = {}; }

// S7a: the raw CDF buffer SRV the GI shaders index through the bindless buffer table.
uint32_t OfflineRenderer::LightCdfSrv() const {
    return impl_ ? impl_->lightCdfSrv : DescriptorHeap::kInvalid;
}

// S7b: the raw gobo table buffer SRV the GI shaders index through the bindless buffer table.
uint32_t OfflineRenderer::GoboSrv() const { return impl_ ? impl_->goboSrv : DescriptorHeap::kInvalid; }

// S8a: the emissive-triangle pick table SRVs the GI shaders index through the bindless buffer table.
OfflineRenderer::EmissiveSrvs OfflineRenderer::EmissiveSrv() const {
    EmissiveSrvs s;
    if (!impl_) return s;
    s.tris = impl_->emissiveTriSrv;
    s.cdf = impl_->emissiveCdfSrv;
    s.base = impl_->emissiveBaseSrv;
    return s;
}

bool OfflineRenderer::ReadImage(ImageRGBA8& out, bool preserveAlpha) {
    if (!impl_ || progress_.phase != OfflinePhase::Done || !impl_->ldr) return false;
    Impl& m = *impl_;
    Dx12Context& ctx = *m.ctx;
    ID3D12Device* device = ctx.Device();
    ctx.WaitForGpu();
    if (!m.alloc) {
        if (!CheckHr(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m.alloc)),
                     "OfflineRenderer: allocator") ||
            !CheckHr(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m.alloc.Get(), nullptr,
                                               IID_PPV_ARGS(&m.list)),
                     "OfflineRenderer: list"))
            return false;
        m.list->Close();
    }
    m.alloc->Reset();
    m.list->Reset(m.alloc.Get(), nullptr);

    D3D12_RESOURCE_DESC desc = m.ldr.res->GetDesc();
    UINT64 total = 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, nullptr, nullptr, &total);
    D3D12_HEAP_PROPERTIES rb{D3D12_HEAP_TYPE_READBACK};
    CD3DX12_RESOURCE_DESC bd = CD3DX12_RESOURCE_DESC::Buffer(total);
    ComPtr<ID3D12Resource> readback;
    if (!CheckHr(device->CreateCommittedResource(&rb, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                 nullptr, IID_PPV_ARGS(&readback)),
                 "OfflineRenderer: readback"))
        return false;

    m.ldr.Transition(m.list.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
    CD3DX12_TEXTURE_COPY_LOCATION dst(readback.Get(), fp), src(m.ldr.res.Get(), 0);
    m.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    m.ldr.Transition(m.list.Get(), kSrvAll);
    m.list->Close();
    ID3D12CommandList* lists[] = {m.list.Get()};
    ctx.Queue()->ExecuteCommandLists(1, lists);
    ctx.WaitForGpu();

    const uint32_t w = m.ldr.width, h = m.ldr.height;
    uint8_t* data = nullptr;
    D3D12_RANGE range{0, (SIZE_T)total};   // not RowPitch * h: the last row has no padding (w * 4 not 256-aligned)
    if (FAILED(readback->Map(0, &range, (void**)&data))) {
        LOG_ERROR("OfflineRenderer: readback map failed");
        return false;
    }
    out = ImageRGBA8{};
    out.mips.push_back({w, h, std::vector<uint8_t>((size_t)w * 4 * h)});
    if (preserveAlpha) {
        // CSFinalize wrote the alpha as a scaled coverage (a = 255 * coverage) and kept the colour premultiplied
        // by the coverage. Give straight (non-premultiplied) colour: c = premultiplied / coverage, and an exact
        // 0 where the pixel is fully transparent (its colour was scaled to black).
        for (uint32_t y = 0; y < h; ++y) {
            const uint8_t* srcRow = data + (size_t)fp.Footprint.RowPitch * y;
            uint8_t* dstRow = out.mips[0].pixels.data() + (size_t)w * 4 * y;
            for (uint32_t x = 0; x < w; ++x) {
                const uint8_t a = srcRow[x * 4 + 3];
                if (a == 0) {
                    dstRow[x * 4 + 0] = dstRow[x * 4 + 1] = dstRow[x * 4 + 2] = dstRow[x * 4 + 3] = 0;
                    continue;
                }
                for (int ch = 0; ch < 3; ++ch)
                    dstRow[x * 4 + ch] = (uint8_t)std::min(255u, (uint32_t)srcRow[x * 4 + ch] * 255u / a);
                dstRow[x * 4 + 3] = a;
            }
        }
        out.hasAlpha = true;
    } else {
        for (uint32_t y = 0; y < h; ++y)
            memcpy(out.mips[0].pixels.data() + (size_t)w * 4 * y, data + (size_t)fp.Footprint.RowPitch * y,
                   (size_t)w * 4);
        out.hasAlpha = false;  // alpha is already 255 everywhere
    }
    D3D12_RANGE none{0, 0};
    readback->Unmap(0, &none);
    return true;
}

} // namespace mmdx
