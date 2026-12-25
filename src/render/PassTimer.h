#pragma once
// Developer GPU timer: with MMDX12_PASS_TIMES=<n> in the environment the log gets the mean GPU milliseconds of every
// render pass each n frames. Unset (the default) it costs nothing and creates nothing.
#include "render/Dx12Context.h"
#include "core/Log.h"
#include <directx/d3dx12.h>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace mmdx {

class PassTimer {
public:
    // Reads the frame slot's finished queries, then starts this frame. `slot` < Dx12Context::kFramesInFlight.
    void Begin(Dx12Context& ctx, uint32_t slot, size_t passes) {
        if (period_ < 0) {
            const char* v = std::getenv("MMDX12_PASS_TIMES");
            period_ = v ? std::atoi(v) : 0;
        }
        active_ = period_ > 0 && passes > 0;
        if (!active_) return;
        const uint32_t n = (uint32_t)passes + 1;
        if (!heap_ || n != marks_) {
            marks_ = n;
            D3D12_QUERY_HEAP_DESC h{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, n * Dx12Context::kFramesInFlight, 0};
            const CD3DX12_HEAP_PROPERTIES readback(D3D12_HEAP_TYPE_READBACK);
            const auto desc = CD3DX12_RESOURCE_DESC::Buffer(sizeof(uint64_t) * h.Count);
            if (FAILED(ctx.Device()->CreateQueryHeap(&h, IID_PPV_ARGS(&heap_))) ||
                FAILED(ctx.Device()->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &desc,
                                                             D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&read_)))) {
                period_ = 0;
                active_ = false;
                return;
            }
            ctx.Queue()->GetTimestampFrequency(&freq_);
            sum_.assign(n, 0.0);
            frames_ = 0;
            for (bool& f : filled_) f = false;
        }
        slot_ = slot;
        if (filled_[slot]) {
            const D3D12_RANGE r{sizeof(uint64_t) * slot * marks_, sizeof(uint64_t) * (slot + 1) * marks_};
            uint8_t* p = nullptr;
            if (SUCCEEDED(read_->Map(0, &r, (void**)&p))) {
                const uint64_t* t = (const uint64_t*)(p + r.Begin);
                for (uint32_t i = 0; i + 1 < marks_; ++i)
                    if (t[i + 1] > t[i]) sum_[i] += (double)(t[i + 1] - t[i]) * 1000.0 / (double)freq_;
                const D3D12_RANGE none{0, 0};
                read_->Unmap(0, &none);
                ++frames_;
            }
        }
    }
    void Mark(ID3D12GraphicsCommandList* cmd, uint32_t i) {
        if (active_) cmd->EndQuery(heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot_ * marks_ + i);
    }
    template <class Names> void End(ID3D12GraphicsCommandList* cmd, const Names& passes) {
        if (!active_) return;
        cmd->ResolveQueryData(heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot_ * marks_, marks_, read_.Get(),
                              sizeof(uint64_t) * slot_ * marks_);
        filled_[slot_] = true;
        if (frames_ < period_) return;
        std::string line;
        double total = 0.0;
        for (uint32_t i = 0; i + 1 < marks_; ++i) {
            const double ms = sum_[i] / frames_;
            total += ms;
            char b[64];
            std::snprintf(b, sizeof(b), " %s=%.2f", passes[i]->Name(), ms);
            if (ms >= 0.02) line += b;
            sum_[i] = 0.0;
        }
        LOG_INFO("PASS TIMES ms total=%.2f%s", total, line.c_str());
        frames_ = 0;
    }

private:
    ComPtr<ID3D12QueryHeap> heap_;
    ComPtr<ID3D12Resource> read_;
    std::vector<double> sum_;
    uint64_t freq_ = 1;
    uint32_t marks_ = 0, slot_ = 0;
    int period_ = -1, frames_ = 0;
    bool active_ = false;
    bool filled_[Dx12Context::kFramesInFlight] = {};
};

} // namespace mmdx
