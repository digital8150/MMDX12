// Real-time ray-traced global illumination (RayTraced path): shaders/rtgi.hlsl traces, shaders/rtgi_denoise.hlsl
// filters, the scene pass reads the result (SceneConstants::rtgiParams, mmd.hlsl GiAt). docs/dev/renderer.md.
#include "render/Passes.h"
#include "render/PassCommon.h"
#include "render/RayTracing.h"
#include "core/Log.h"

namespace mmdx {

bool RtgiPass::CreatePipelines(Dx12Context& ctx, const std::filesystem::path& shaderDir, uint32_t) {
    if (trace_ || !RtPipelinesSupported(ctx)) return true;   // no MSAA dependency
    const std::filesystem::path d = shaderDir / L"rtgi_denoise.hlsl";
    if (!trace_.Create(ctx, shaderDir / L"rtgi.hlsl", "CSRtgi") || !temporal_.Create(ctx, d, "CSTemporal") ||
        !settle_.Create(ctx, d, "CSSettle") || !atrous_.Create(ctx, d, "CSAtrous")) {
        trace_ = ComputePipeline{};
        LOG_WARN("RTGI: pipelines unavailable, the ambient stays the sky fill");   // never fails the pass
    }
    return true;
}

void RtgiPass::ReleaseTargets(Dx12Context& ctx) {
    for (Texture* t : {&raw_, &motion_, &slowTmp_, &filterA_, &filterB_, &out_, &normal_[0], &normal_[1], &z_[0], &z_[1],
                       &slow_[0], &slow_[1], &fast_[0], &fast_[1]})
        t->Release(ctx);
    if (srv_ != DescriptorHeap::kInvalid) ctx.SrvHeap().Free(srv_, kSrvs);
    srv_ = DescriptorHeap::kInvalid;
    histValid_ = false;
}

DirectX::XMFLOAT4 RtgiPass::Prepare(Dx12Context& ctx, const RenderTargets& targets) {
    const DirectX::XMFLOAT4 off{-1.0f, -1.0f, 0.0f, 0.0f};
    if (!trace_) return off;
    const uint32_t w = Half(targets.width), h = Half(targets.height);
    if (!out_ || out_.width != w || out_.height != h) {
        ReleaseTargets(ctx);
        const D3D12_RESOURCE_FLAGS uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        const DXGI_FORMAT f4 = DXGI_FORMAT_R16G16B16A16_FLOAT, f1 = DXGI_FORMAT_R32_FLOAT;
        bool ok = true;
        for (Texture* t : {&raw_, &motion_, &slowTmp_, &filterA_, &filterB_, &out_})
            ok = ok && t->Create(ctx, w, h, f4, uav, kSrvAll, L"rtgi.work");
        for (int i = 0; i < 2; ++i)
            ok = ok && normal_[i].Create(ctx, w, h, f4, uav, kSrvAll, L"rtgi.normal") &&
                 z_[i].Create(ctx, w, h, f1, uav, kSrvAll, L"rtgi.z") &&
                 slow_[i].Create(ctx, w, h, f4, uav, kSrvAll, L"rtgi.slow") &&
                 fast_[i].Create(ctx, w, h, f4, uav, kSrvAll, L"rtgi.fast");
        srv_ = ok ? ctx.SrvHeap().Allocate(kSrvs) : DescriptorHeap::kInvalid;
        if (srv_ == DescriptorHeap::kInvalid) {
            LOG_WARN("RTGI: targets unavailable, the ambient stays the sky fill");
            ReleaseTargets(ctx);
            return off;
        }
        out_.WriteSrv(ctx.Device(), ctx.SrvHeap().Cpu(srv_));
        normal_[0].WriteSrv(ctx.Device(), ctx.SrvHeap().Cpu(srv_ + 1));
        normal_[1].WriteSrv(ctx.Device(), ctx.SrvHeap().Cpu(srv_ + 2));
        cur_ = 0;
    }
    return {(float)srv_, (float)(srv_ + 1 + cur_), (float)w, (float)h};
}

void RtgiPass::Execute(PassContext& pc) {
    // the constants say whether this frame's shaders read the result (Renderer::RecordScene)
    if (!pc.sceneConstantsCpu || pc.sceneConstantsCpu->rtgiParams.x < 0.0f || !pc.rt || !out_) {
        histValid_ = false;
        return;
    }
    ID3D12GraphicsCommandList* cmd = pc.cmd;
    const uint32_t gx = Groups(out_.width), gy = Groups(out_.height);
    const uint32_t cur = cur_, prev = cur_ ^ 1;
    const bool hist = histValid_ && !pc.view.cameraCut && !pc.offscreen;
    const auto srv = [&](std::initializer_list<const Texture*> t) { return pc.transient.SrvTable(pc.ctx, t); };
    const auto uav = [&](std::initializer_list<const Texture*> t) { return pc.transient.UavTable(pc.ctx, t); };

    // 1. trace; out_ still holds last frame's result (the further bounces)
    for (Texture* t : {&raw_, &normal_[cur], &z_[cur], &motion_}) t->Transition(cmd, kUav);
    const uint32_t steady = std::clamp(pc.settings.rtgiPaths, 1u, 32u);
    const uint32_t paths = hist ? steady : std::clamp(pc.settings.rtgiCutPaths, steady, 32u);
    // keyed to the temporal index, not the frame counter: a video segment repeats the noise of the whole render
    const uint32_t index = (uint32_t)std::lround(pc.sceneConstantsCpu->time * 60.0f);
    const float c0[8] = {(float)paths, (float)std::clamp(pc.settings.rtgiBounces, 1u, 6u),
                         (pc.view.studioFloor && !pc.settings.exportAlpha) ? 1.0f : 0.0f, hist ? 1.0f : 0.0f,
                         (float)(index % 65536), 24.0f, 0, 0};
    trace_.Dispatch(pc, srv({&out_, &normal_[prev]}), uav({&raw_, &normal_[cur], &z_[cur], &motion_}), c0, 8, gx, gy);
    for (Texture* t : {&raw_, &normal_[cur], &z_[cur], &motion_}) t->Transition(cmd, kSrvAll);

    // 2. temporal, 3. settle
    slowTmp_.Transition(cmd, kUav);
    fast_[cur].Transition(cmd, kUav);
    const float c1[4] = {hist ? 1.0f : 0.0f, pc.settings.rtgiHistoryMax, (float)paths / (float)steady, 0};
    temporal_.Dispatch(pc, srv({&raw_, &normal_[cur], &z_[cur], &motion_, &slow_[prev], &fast_[prev], &normal_[prev], &z_[prev]}),
                       uav({&slowTmp_, &fast_[cur]}), c1, 4, gx, gy);
    slowTmp_.Transition(cmd, kSrvAll);
    fast_[cur].Transition(cmd, kSrvAll);
    slow_[cur].Transition(cmd, kUav);
    filterA_.Transition(cmd, kUav);
    settle_.Dispatch(pc, srv({&slowTmp_, &normal_[cur], &z_[cur], nullptr, nullptr, &fast_[cur]}),
                     uav({&slow_[cur], &filterA_}), c1, 4, gx, gy);
    slow_[cur].Transition(cmd, kSrvAll);
    filterA_.Transition(cmd, kSrvAll);

    // 4. a-trous, steps 1, 2, 4, 8, 16
    constexpr int kSteps = 5;
    Texture* src = &filterA_;
    for (int i = 0; i < kSteps; ++i) {
        const bool last = i == kSteps - 1;
        Texture* dst = last ? &out_ : (src == &filterA_ ? &filterB_ : &filterA_);
        dst->Transition(cmd, kUav);
        const float c[4] = {(float)(1 << i), last ? 1.0f : 0.0f, 0, 0};
        atrous_.Dispatch(pc, srv({src, &normal_[cur], &z_[cur]}), uav({dst}), c, 4, gx, gy);
        dst->Transition(cmd, kSrvAll);
        src = dst;
    }
    cur_ ^= 1;
    histValid_ = true;
}

} // namespace mmdx
