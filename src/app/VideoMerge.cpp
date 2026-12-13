#include "app/VideoMerge.h"

#include "asset/ImageLoader.h"
#include "core/I18n.h"
#include "core/Log.h"
#include "core/TextUtil.h"

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace mmdx {

using Microsoft::WRL::ComPtr;

namespace {

struct ScopedMf {
    bool comInit = false;
    bool mfStarted = false;

    bool Init(std::string& error) {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        comInit = SUCCEEDED(hr);  // RPC_E_CHANGED_MODE is fine; only uninit if we initialized
        hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
        if (FAILED(hr)) {
            error = Tr("Media Foundation을 초기화할 수 없습니다");
            if (comInit) {
                CoUninitialize();
                comInit = false;
            }
            return false;
        }
        mfStarted = true;
        return true;
    }

    ~ScopedMf() {
        if (mfStarted) MFShutdown();
        if (comInit) CoUninitialize();
    }
};

bool QueryReaderFormat(IMFSourceReader* reader, uint32_t& width, uint32_t& height, LONG& stride) {
    ComPtr<IMFMediaType> cur;
    if (FAILED(reader->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, cur.GetAddressOf())))
        return false;
    UINT32 w = 0, h = 0;
    if (FAILED(MFGetAttributeSize(cur.Get(), MF_MT_FRAME_SIZE, &w, &h)) || w == 0 || h == 0) return false;
    width = w;
    height = h;
    UINT32 rawStride = 0;
    if (SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &rawStride)) && rawStride != 0) {
        stride = (LONG)(INT32)rawStride;
    } else {
        stride = (LONG)(w * 4u);
    }
    return true;
}

bool SampleToRgba8(IMFSample* sample, uint32_t width, uint32_t height, LONG defaultStride, ImageRGBA8& dst) {
    if (!sample) return false;
    ComPtr<IMFMediaBuffer> buf;
    if (FAILED(sample->ConvertToContiguousBuffer(buf.GetAddressOf()))) return false;

    const size_t rowBytes = (size_t)width * 4u;
    if (dst.mips.empty() || dst.Width() != width || dst.Height() != height) {
        dst.mips.resize(1);
        dst.mips[0].width = width;
        dst.mips[0].height = height;
        dst.mips[0].pixels.resize(rowBytes * height);
    }
    uint8_t* outPixels = dst.mips[0].pixels.data();

    ComPtr<IMF2DBuffer> buf2d;
    BYTE* scan0 = nullptr;
    LONG pitch = 0;
    if (SUCCEEDED(buf.As(&buf2d)) && SUCCEEDED(buf2d->Lock2D(&scan0, &pitch))) {
        const bool bottomUp = pitch < 0;
        const size_t absPitch = (size_t)(bottomUp ? -pitch : pitch);
        if (absPitch < rowBytes) {
            buf2d->Unlock2D();
            return false;
        }
        for (uint32_t y = 0; y < height; ++y) {
            const uint8_t* src = bottomUp ? (scan0 - (ptrdiff_t)y * (ptrdiff_t)absPitch)
                                          : (scan0 + (ptrdiff_t)y * (ptrdiff_t)absPitch);
            uint8_t* row = outPixels + (size_t)y * rowBytes;
            for (uint32_t x = 0; x < width; ++x) {
                row[x * 4 + 0] = src[x * 4 + 2];  // R <- B (BGRX)
                row[x * 4 + 1] = src[x * 4 + 1];  // G
                row[x * 4 + 2] = src[x * 4 + 0];  // B <- R
                row[x * 4 + 3] = 255;             // opaque
            }
        }
        buf2d->Unlock2D();
        return true;
    }

    BYTE* data = nullptr;
    DWORD maxLen = 0, curLen = 0;
    if (FAILED(buf->Lock(&data, &maxLen, &curLen))) return false;
    const bool bottomUp = defaultStride < 0;
    const size_t absStride = (size_t)(bottomUp ? -defaultStride : defaultStride);
    if (absStride < rowBytes || curLen < (DWORD)(absStride * height)) {
        buf->Unlock();
        return false;
    }
    for (uint32_t y = 0; y < height; ++y) {
        const uint32_t srcY = bottomUp ? (height - 1u - y) : y;
        const uint8_t* src = data + (size_t)srcY * absStride;
        uint8_t* row = outPixels + (size_t)y * rowBytes;
        for (uint32_t x = 0; x < width; ++x) {
            row[x * 4 + 0] = src[x * 4 + 2];
            row[x * 4 + 1] = src[x * 4 + 1];
            row[x * 4 + 2] = src[x * 4 + 0];
            row[x * 4 + 3] = 255;
        }
    }
    buf->Unlock();
    return true;
}

}  // namespace

bool MergeVideoSegments(const std::vector<std::filesystem::path>& segments, const std::filesystem::path& output,
                        const VideoEncoder::Desc& desc, int expectedFrames, std::atomic<float>* progress,
                        std::atomic<bool>* cancel, std::string& error) {
    error.clear();
    if (progress) progress->store(0.0f);
    if (segments.empty() || expectedFrames <= 0) {
        error = Tr("병합할 영상 구간이 없습니다");
        return false;
    }
    if (desc.width == 0 || desc.height == 0) {
        error = Tr("출력 영상 크기가 올바르지 않습니다");
        return false;
    }

    ScopedMf mf;
    if (!mf.Init(error)) return false;

    VideoEncoder encoder;
    if (!encoder.Open(output, desc, &error)) {
        if (error.empty()) error = Tr("최종 영상 파일을 열 수 없습니다");
        return false;
    }

    const auto fail = [&](const std::string& msg) {
        encoder.Finish();
        std::error_code ec;
        std::filesystem::remove(output, ec);
        error = msg;
        return false;
    };

    ImageRGBA8 frameImg;
    int totalFrames = 0;

    for (size_t si = 0; si < segments.size(); ++si) {
        if (cancel && cancel->load()) {
            return fail(Tr("영상 병합을 취소했습니다"));
        }

        const std::filesystem::path& segPath = segments[si];
        ComPtr<IMFAttributes> attr;
        ComPtr<IMFSourceReader> reader;
        HRESULT hr = MFCreateAttributes(attr.GetAddressOf(), 1);
        if (SUCCEEDED(hr)) hr = attr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
        if (SUCCEEDED(hr)) hr = MFCreateSourceReaderFromURL(segPath.c_str(), attr.Get(), reader.GetAddressOf());
        if (FAILED(hr) || !reader) {
            LOG_ERROR("VideoMerge: cannot open segment %zu (%s), hr=0x%08X", si, PathToUtf8(segPath).c_str(),
                      (unsigned)hr);
            return fail(Tr("구간 영상 파일을 열 수 없습니다"));
        }

        // Request progressive RGB32 (BGRX) output at the stream's native size.
        ComPtr<IMFMediaType> outType;
        hr = MFCreateMediaType(outType.GetAddressOf());
        if (SUCCEEDED(hr)) hr = outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        if (SUCCEEDED(hr)) hr = outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        if (SUCCEEDED(hr)) hr = outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        if (SUCCEEDED(hr))
            hr = reader->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, outType.Get());
        if (FAILED(hr)) {
            LOG_ERROR("VideoMerge: cannot configure RGB32 decode for segment %zu, hr=0x%08X", si, (unsigned)hr);
            return fail(Tr("구간 영상을 디코딩할 수 없습니다"));
        }

        uint32_t segW = 0, segH = 0;
        LONG segStride = 0;
        if (!QueryReaderFormat(reader.Get(), segW, segH, segStride)) {
            return fail(Tr("구간 영상 형식을 읽을 수 없습니다"));
        }
        if (segW != desc.width || segH != desc.height) {
            LOG_ERROR("VideoMerge: segment %zu size %ux%u != expected %ux%u", si, segW, segH, desc.width, desc.height);
            return fail(Tr("구간 영상 해상도가 일치하지 않습니다"));
        }

        int segFrames = 0;
        for (;;) {
            if (cancel && cancel->load()) {
                return fail(Tr("영상 병합을 취소했습니다"));
            }
            DWORD actualStream = 0, flags = 0;
            LONGLONG ts = 0;
            ComPtr<IMFSample> sample;
            hr = reader->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &actualStream, &flags, &ts,
                                    sample.GetAddressOf());
            if (FAILED(hr)) {
                LOG_ERROR("VideoMerge: ReadSample failed on segment %zu frame %d, hr=0x%08X", si, segFrames,
                          (unsigned)hr);
                return fail(Tr("구간 영상을 디코딩할 수 없습니다"));
            }
            if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
                if (!QueryReaderFormat(reader.Get(), segW, segH, segStride) || segW != desc.width ||
                    segH != desc.height) {
                    return fail(Tr("구간 영상 해상도가 일치하지 않습니다"));
                }
            }
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
            if (!sample) continue;

            if (totalFrames >= expectedFrames) {
                LOG_ERROR("VideoMerge: segment %zu exceeded expectedFrames (%d)", si, expectedFrames);
                return fail(Tr("구간 영상 프레임 수가 일치하지 않습니다"));
            }
            if (!SampleToRgba8(sample.Get(), segW, segH, segStride, frameImg)) {
                return fail(Tr("구간 영상 프레임을 변환할 수 없습니다"));
            }
            if (!encoder.AddFrame(frameImg)) {
                return fail(Tr("최종 영상 인코딩에 실패했습니다"));
            }
            ++segFrames;
            ++totalFrames;
            if (progress) progress->store((float)totalFrames / (float)expectedFrames);
        }

        if (segFrames == 0) {
            LOG_ERROR("VideoMerge: segment %zu (%s) produced 0 frames", si, PathToUtf8(segPath).c_str());
            return fail(Tr("구간 영상에 프레임이 없습니다"));
        }
        LOG_INFO("VideoMerge: segment %zu (%s) decoded %d frames (total %d/%d)", si, PathToUtf8(segPath).c_str(),
                 segFrames, totalFrames, expectedFrames);
    }

    if (totalFrames != expectedFrames) {
        LOG_ERROR("VideoMerge: total frames %d != expected %d", totalFrames, expectedFrames);
        return fail(Tr("구간 영상 프레임 수가 일치하지 않습니다"));
    }

    if (!encoder.Finish()) {
        std::error_code ec;
        std::filesystem::remove(output, ec);
        error = Tr("최종 영상 마무리에 실패했습니다");
        return false;
    }
    if (cancel && cancel->load()) {
        std::error_code ec;
        std::filesystem::remove(output, ec);
        error = "cancelled";
        return false;
    }

    if (progress) progress->store(1.0f);
    LOG_INFO("VideoMerge: merged %zu segments (%d frames) -> %s", segments.size(), totalFrames,
             PathToUtf8(output).c_str());
    return true;
}

}  // namespace mmdx
