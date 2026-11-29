#include "common.h"
#include "gpu_recorder.h"
#include <d3d11.h>
#include <d3d11_1.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <codecapi.h>
#include <strmif.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace gpu_recorder {

int CqToMfQuality(int cq) {
    // Map x264/NVENC CQ (0=best..51=worst, typical 18..28) -> MF quality (100=best..1=worst, typical 65..85).
    cq = std::clamp(cq, 0, 51);
    return std::clamp(100 - (cq * 100) / 51, 35, 98);
}

namespace {

constexpr int kRingSize = 4;

bool RectsIntersect(const RECT& a, const RECT& b) {
    return a.left < b.right && a.right > b.left && a.top < b.bottom && a.bottom > b.top;
}

bool IsHardwareEncoderTransform(IMFTransform* mft, std::wstring& outName) {
    if (!mft) return false;
    ComPtr<IMFAttributes> attrs;
    if (FAILED(mft->GetAttributes(&attrs)) || !attrs) return false;

    wchar_t nameBuf[256]{};
    UINT32 len = 0;
    if (SUCCEEDED(attrs->GetString(MFT_FRIENDLY_NAME_Attribute, nameBuf, (UINT32)std::size(nameBuf), &len))) {
        outName = nameBuf;
    }

    // Standard Media Foundation hardware MFT marker.
    wchar_t hwUrl[256]{};
    UINT32 hwLen = 0;
    if (SUCCEEDED(attrs->GetString(MFT_ENUM_HARDWARE_URL_Attribute, hwUrl, (UINT32)std::size(hwUrl), &hwLen)) && hwLen > 0) {
        return true;
    }

    // Some vendor drivers omit MFT_ENUM_HARDWARE_URL_Attribute on SinkWriter-instantiated MFTs; check friendly name.
    if (!outName.empty()) {
        std::wstring low = outName;
        for (wchar_t& ch : low) ch = (wchar_t)towlower(ch);
        if (low.find(L"microsoft") != std::wstring::npos && low.find(L"hardware") == std::wstring::npos) return false;
        if (low.find(L"nvidia") != std::wstring::npos || low.find(L"nvenc") != std::wstring::npos ||
            low.find(L"amd") != std::wstring::npos || low.find(L"amf") != std::wstring::npos ||
            low.find(L"intel") != std::wstring::npos || low.find(L"quick sync") != std::wstring::npos ||
            low.find(L"qsv") != std::wstring::npos || low.find(L"hardware") != std::wstring::npos) {
            return true;
        }
    }
    return false;
}

void ConfigureCodecApi(ICodecAPI* api, int quality, int fps) {
    if (!api) return;
    VARIANT v{};
    v.vt = VT_BOOL;
    v.boolVal = VARIANT_TRUE;
    api->SetValue(&CODECAPI_AVLowLatencyMode, &v);

    v.vt = VT_UI4;
    v.ulVal = 0;  // No B-frames: zero reorder delay, minimal VRAM usage
    api->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &v);

    v.vt = VT_UI4;
    v.ulVal = eAVEncCommonRateControlMode_Quality;
    api->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v);

    v.vt = VT_UI4;
    v.ulVal = (ULONG)std::clamp(quality, 1, 100);
    api->SetValue(&CODECAPI_AVEncCommonQuality, &v);

    v.vt = VT_UI4;
    v.ulVal = 33;  // Favor encode speed over exhaustive RDO
    api->SetValue(&CODECAPI_AVEncCommonQualityVsSpeed, &v);

    v.vt = VT_UI4;
    v.ulVal = (ULONG)std::max(1, fps * 2);  // Keyframe every 2 seconds for snappy seeking
    api->SetValue(&CODECAPI_AVEncMPVGOPSize, &v);
}

// Convert DXGI pointer shape (monochrome / color / masked color) into premultiplied-alpha BGRA pixels.
bool BuildCursorBgra(const std::vector<uint8_t>& shape, const DXGI_OUTDUPL_POINTER_SHAPE_INFO& info,
                     std::vector<uint32_t>& outPx, int& outW, int& outH) {
    outW = (int)info.Width;
    outH = (info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) ? (int)(info.Height / 2) : (int)info.Height;
    if (outW <= 0 || outH <= 0 || outW > 256 || outH > 256) return false;
    outPx.assign((size_t)outW * outH, 0);

    if (info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) {
        if (shape.size() < (size_t)info.Pitch * outH) return false;
        for (int y = 0; y < outH; ++y) {
            const auto* src = (const uint32_t*)(shape.data() + (size_t)y * info.Pitch);
            std::memcpy(outPx.data() + (size_t)y * outW, src, (size_t)outW * 4);
        }
        return true;
    }
    if (info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
        if (shape.size() < (size_t)info.Pitch * outH) return false;
        for (int y = 0; y < outH; ++y) {
            const auto* src = (const uint32_t*)(shape.data() + (size_t)y * info.Pitch);
            uint32_t* dst = outPx.data() + (size_t)y * outW;
            for (int x = 0; x < outW; ++x) {
                uint32_t p = src[x];
                uint8_t mask = (uint8_t)(p >> 24);
                if (mask == 0) dst[x] = (p & 0x00FFFFFFu) | 0xFF000000u;
                else dst[x] = (p & 0x00FFFFFFu) ? 0xFF202020u : 0x00000000u;  // XOR cursor fallback
            }
        }
        return true;
    }
    if (info.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
        if (shape.size() < (size_t)info.Pitch * outH * 2) return false;
        for (int y = 0; y < outH; ++y) {
            const uint8_t* andRow = shape.data() + (size_t)y * info.Pitch;
            const uint8_t* xorRow = shape.data() + (size_t)(y + outH) * info.Pitch;
            uint32_t* dst = outPx.data() + (size_t)y * outW;
            for (int x = 0; x < outW; ++x) {
                uint8_t bit = 0x80u >> (x & 7);
                bool a = (andRow[x >> 3] & bit) != 0;
                bool xr = (xorRow[x >> 3] & bit) != 0;
                if (!a && !xr) dst[x] = 0xFF000000u;       // black
                else if (!a && xr) dst[x] = 0xFFFFFFFFu;   // white
                else if (a && xr) dst[x] = 0xFF101010u;    // inverted (I-beam) -> visible dark glyph
                else dst[x] = 0x00000000u;                 // transparent
            }
        }
        return true;
    }
    return false;
}

}  // namespace

struct Recorder::Impl {
    Config cfg{};
    std::wstring outPath;
    std::wstring encoderName;
    int cropX = 0, cropY = 0, cropW = 0, cropH = 0;

    // D3D11 + DXGI
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<IDXGIOutputDuplication> dup;
    ComPtr<ID3D11Texture2D> cropBgra;
    ComPtr<ID3D11VideoDevice> vdev;
    ComPtr<ID3D11VideoContext> vctx;
    ComPtr<ID3D11VideoProcessorEnumerator> vpe;
    ComPtr<ID3D11VideoProcessor> vp;
    ComPtr<ID3D11VideoProcessorInputView> bgraInView;
    ComPtr<ID3D11Texture2D> nv12Ring[kRingSize];
    ComPtr<ID3D11VideoProcessorOutputView> nv12OutViews[kRingSize];

    // Optional GPU cursor overlay texture (stream 1 in VideoProcessorBlt)
    ComPtr<ID3D11Texture2D> cursorTex;
    ComPtr<ID3D11VideoProcessorInputView> cursorInView;
    int cursorW = 0, cursorH = 0;
    POINT cursorPos{0, 0};
    bool cursorVisible = false;
    bool cursorHasShape = false;

    // Media Foundation
    bool mfStarted = false;
    UINT resetToken = 0;
    ComPtr<IMFDXGIDeviceManager> dxgiMgr;
    ComPtr<IMFSinkWriter> writer;
    DWORD streamIdx = 0;

    bool InitD3DAndDup() {
        ComPtr<IDXGIFactory1> fac;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) return false;

        ComPtr<IDXGIAdapter1> foundAdapter;
        ComPtr<IDXGIOutput1> foundOutput;
        for (UINT ai = 0;; ++ai) {
            ComPtr<IDXGIAdapter1> ad;
            if (fac->EnumAdapters1(ai, &ad) == DXGI_ERROR_NOT_FOUND) break;
            for (UINT oi = 0;; ++oi) {
                ComPtr<IDXGIOutput> out;
                if (ad->EnumOutputs(oi, &out) == DXGI_ERROR_NOT_FOUND) break;
                DXGI_OUTPUT_DESC desc{};
                if (SUCCEEDED(out->GetDesc(&desc)) && EqualRect(&desc.DesktopCoordinates, &cfg.monitor)) {
                    if (SUCCEEDED(out.As(&foundOutput))) {
                        foundAdapter = ad;
                        break;
                    }
                }
            }
            if (foundOutput) break;
        }
        if (!foundAdapter || !foundOutput) return false;

        D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        HRESULT hr = D3D11CreateDevice(foundAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
                                       levels, (UINT)std::size(levels), D3D11_SDK_VERSION, &dev, &got, &ctx);
        if (FAILED(hr)) {
            flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
            hr = D3D11CreateDevice(foundAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags,
                                   levels, (UINT)std::size(levels), D3D11_SDK_VERSION, &dev, &got, &ctx);
        }
        if (FAILED(hr) || !dev || !ctx) return false;

        ComPtr<ID3D11Multithread> mt;
        if (SUCCEEDED(dev.As(&mt))) mt->SetMultithreadProtected(TRUE);

        // Preempt heavy 3D games in the WDDM GPU scheduler (gracefully ignored if not privileged).
        ComPtr<IDXGIDevice> dxgiDev;
        if (SUCCEEDED(dev.As(&dxgiDev))) dxgiDev->SetGPUThreadPriority(7);

        hr = foundOutput->DuplicateOutput(dev.Get(), &dup);
        if (FAILED(hr) || !dup) {
            Log(L"gpu_recorder: DuplicateOutput failed hr=0x%08X", (unsigned)hr);
            return false;
        }
        return InitVideoProcessor();
    }

    bool InitVideoProcessor() {
        if (FAILED(dev.As(&vdev)) || FAILED(ctx.As(&vctx))) return false;

        D3D11_TEXTURE2D_DESC bd{};
        bd.Width = (UINT)cropW;
        bd.Height = (UINT)cropH;
        bd.MipLevels = 1;
        bd.ArraySize = 1;
        bd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        bd.SampleDesc.Count = 1;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        if (FAILED(dev->CreateTexture2D(&bd, nullptr, &cropBgra))) return false;

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
        cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        cd.InputWidth = (UINT)cropW;
        cd.InputHeight = (UINT)cropH;
        cd.OutputWidth = (UINT)cropW;
        cd.OutputHeight = (UINT)cropH;
        cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
        if (FAILED(vdev->CreateVideoProcessorEnumerator(&cd, &vpe))) return false;
        if (FAILED(vdev->CreateVideoProcessor(vpe.Get(), 0, &vp))) return false;

        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        if (FAILED(vdev->CreateVideoProcessorInputView(cropBgra.Get(), vpe.Get(), &ivd, &bgraInView))) return false;

        // Explicit BT.709 color space so colors stay crisp and never shift to BT.601.
        ComPtr<ID3D11VideoContext1> vctx1;
        if (SUCCEEDED(vctx.As(&vctx1))) {
            vctx1->VideoProcessorSetStreamColorSpace1(vp.Get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
            vctx1->VideoProcessorSetOutputColorSpace1(vp.Get(), DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
        } else {
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE inCs{};
            inCs.YCbCr_Matrix = 1;  // BT.709
            vctx->VideoProcessorSetStreamColorSpace(vp.Get(), 0, &inCs);
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE outCs{};
            outCs.YCbCr_Matrix = 1;
            vctx->VideoProcessorSetOutputColorSpace(vp.Get(), &outCs);
        }
        vctx->VideoProcessorSetStreamAutoProcessingMode(vp.Get(), 0, FALSE);

        // 4-slot VRAM NV12 ring buffer so async HW encoder never races with next frame.
        D3D11_TEXTURE2D_DESC nd{};
        nd.Width = (UINT)cropW;
        nd.Height = (UINT)cropH;
        nd.MipLevels = 1;
        nd.ArraySize = 1;
        nd.Format = DXGI_FORMAT_NV12;
        nd.SampleDesc.Count = 1;
        nd.Usage = D3D11_USAGE_DEFAULT;
        nd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        for (int i = 0; i < kRingSize; ++i) {
            if (FAILED(dev->CreateTexture2D(&nd, nullptr, &nv12Ring[i]))) return false;
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
            ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            if (FAILED(vdev->CreateVideoProcessorOutputView(nv12Ring[i].Get(), vpe.Get(), &ovd, &nv12OutViews[i])))
                return false;
        }
        return true;
    }

    bool InitMediaFoundation() {
        if (FAILED(MFStartup(MF_VERSION))) return false;
        mfStarted = true;
        if (FAILED(MFCreateDXGIDeviceManager(&resetToken, &dxgiMgr))) return false;
        if (FAILED(dxgiMgr->ResetDevice(dev.Get(), resetToken))) return false;

        ComPtr<IMFAttributes> attr;
        if (FAILED(MFCreateAttributes(&attr, 6))) return false;
        attr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        attr->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, dxgiMgr.Get());
        attr->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
        attr->SetUINT32(MF_LOW_LATENCY, TRUE);
        attr->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);

        if (FAILED(MFCreateSinkWriterFromURL(outPath.c_str(), nullptr, attr.Get(), &writer)) || !writer)
            return false;

        // Output H.264 stream type
        ComPtr<IMFMediaType> outType;
        if (FAILED(MFCreateMediaType(&outType))) return false;
        outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        // Estimate a generous ceiling bitrate; Quality VBR rate control governs actual size.
        UINT64 pixelsPerSec = (UINT64)cropW * (UINT64)cropH * (UINT64)std::max(1, cfg.fps);
        UINT32 bitrate = (UINT32)std::clamp<UINT64>(pixelsPerSec / 6, 2'000'000ULL, 40'000'000ULL);
        outType->SetUINT32(MF_MT_AVG_BITRATE, bitrate);
        outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE, (UINT32)cropW, (UINT32)cropH);
        MFSetAttributeRatio(outType.Get(), MF_MT_FRAME_RATE, (UINT32)cfg.fps, 1);
        MFSetAttributeRatio(outType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        outType->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
        if (FAILED(writer->AddStream(outType.Get(), &streamIdx))) return false;

        // Input NV12 GPU surface type (zero CPU color conversion)
        ComPtr<IMFMediaType> inType;
        if (FAILED(MFCreateMediaType(&inType))) return false;
        inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        inType->SetUINT32(MF_MT_DEFAULT_STRIDE, (UINT32)cropW);
        inType->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        inType->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        inType->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, (UINT32)cropW, (UINT32)cropH);
        MFSetAttributeRatio(inType.Get(), MF_MT_FRAME_RATE, (UINT32)cfg.fps, 1);
        MFSetAttributeRatio(inType.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        if (FAILED(writer->SetInputMediaType(streamIdx, inType.Get(), nullptr))) return false;

        // CRITICAL: Verify that Media Foundation actually selected a HARDWARE encoder MFT!
        // Reject silent CPU H.264 fallback so we never melt the CPU behind the user's back.
        ComPtr<IMFSinkWriterEx> writerEx;
        bool hwVerified = false;
        if (SUCCEEDED(writer.As(&writerEx))) {
            for (DWORD ti = 0; ti < 4; ++ti) {
                GUID cat{};
                ComPtr<IMFTransform> mft;
                if (FAILED(writerEx->GetTransformForStream(streamIdx, ti, &cat, &mft)) || !mft) break;
                if (cat == MFT_CATEGORY_VIDEO_ENCODER) {
                    std::wstring name;
                    hwVerified = IsHardwareEncoderTransform(mft.Get(), name);
                    encoderName = name;
                    ComPtr<ICodecAPI> api;
                    if (SUCCEEDED(mft.As(&api))) ConfigureCodecApi(api.Get(), cfg.quality, cfg.fps);
                    break;
                }
            }
        }
        if (!hwVerified) {
            Log(L"gpu_recorder: rejecting non-hardware MFT '%s'", encoderName.c_str());
            return false;
        }

        // Also apply CodecAPI via SinkWriter service if available.
        ComPtr<ICodecAPI> svcApi;
        if (SUCCEEDED(writer->GetServiceForStream(streamIdx, GUID_NULL, IID_PPV_ARGS(&svcApi)))) {
            ConfigureCodecApi(svcApi.Get(), cfg.quality, cfg.fps);
        }

        if (FAILED(writer->BeginWriting())) return false;
        Log(L"gpu_recorder: zero-copy VRAM pipeline active (%dx%d @ %dfps, encoder='%s')",
            cropW, cropH, cfg.fps, encoderName.c_str());
        return true;
    }

    void UpdateCursorTexture(const std::vector<uint32_t>& px, int w, int h) {
        if (w <= 0 || h <= 0) return;
        if (w != cursorW || h != cursorH || !cursorTex) {
            cursorTex.Reset();
            cursorInView.Reset();
            D3D11_TEXTURE2D_DESC td{};
            td.Width = (UINT)w;
            td.Height = (UINT)h;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            if (FAILED(dev->CreateTexture2D(&td, nullptr, &cursorTex))) return;
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
            ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            if (FAILED(vdev->CreateVideoProcessorInputView(cursorTex.Get(), vpe.Get(), &ivd, &cursorInView))) {
                cursorTex.Reset();
                return;
            }
            cursorW = w;
            cursorH = h;
            ComPtr<ID3D11VideoContext1> vctx1;
            if (SUCCEEDED(vctx.As(&vctx1)))
                vctx1->VideoProcessorSetStreamColorSpace1(vp.Get(), 1, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
            vctx->VideoProcessorSetStreamAutoProcessingMode(vp.Get(), 1, FALSE);
        }
        ctx->UpdateSubresource(cursorTex.Get(), 0, nullptr, px.data(), (UINT)(w * 4), 0);
        cursorHasShape = true;
    }

    bool SubmitSlot(int slot, LONGLONG ptsHns, LONGLONG durHns, bool discontinuity) {
        ComPtr<IMFMediaBuffer> buf;
        if (FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), nv12Ring[slot].Get(), 0, FALSE, &buf)))
            return false;
        ComPtr<IMF2DBuffer> buf2d;
        if (SUCCEEDED(buf.As(&buf2d))) {
            DWORD len = 0;
            if (SUCCEEDED(buf2d->GetContiguousLength(&len))) buf->SetCurrentLength(len);
        }
        ComPtr<IMFSample> sample;
        if (FAILED(MFCreateSample(&sample))) return false;
        if (FAILED(sample->AddBuffer(buf.Get()))) return false;
        sample->SetSampleTime(ptsHns);
        sample->SetSampleDuration(durHns);
        if (discontinuity) sample->SetUINT32(MFSampleExtension_Discontinuity, TRUE);
        return SUCCEEDED(writer->WriteSample(streamIdx, sample.Get()));
    }

    void ConvertCropToNv12(int slot) {
        RECT full{0, 0, cropW, cropH};
        vctx->VideoProcessorSetStreamSourceRect(vp.Get(), 0, TRUE, &full);
        vctx->VideoProcessorSetStreamDestRect(vp.Get(), 0, TRUE, &full);
        vctx->VideoProcessorSetOutputTargetRect(vp.Get(), TRUE, &full);

        D3D11_VIDEO_PROCESSOR_STREAM streams[2]{};
        UINT streamCount = 1;
        streams[0].Enable = TRUE;
        streams[0].pInputSurface = bgraInView.Get();

        if (cfg.drawCursor && cursorVisible && cursorHasShape && cursorInView) {
            int cx = cursorPos.x - cropX;
            int cy = cursorPos.y - cropY;
            RECT cDst{cx, cy, cx + cursorW, cy + cursorH};
            RECT clipped{};
            if (IntersectRect(&clipped, &cDst, &full)) {
                RECT cSrc{clipped.left - cx, clipped.top - cy, clipped.right - cx, clipped.bottom - cy};
                vctx->VideoProcessorSetStreamSourceRect(vp.Get(), 1, TRUE, &cSrc);
                vctx->VideoProcessorSetStreamDestRect(vp.Get(), 1, TRUE, &clipped);
                vctx->VideoProcessorSetStreamAlpha(vp.Get(), 1, TRUE, 1.0f);
                streams[1].Enable = TRUE;
                streams[1].pInputSurface = cursorInView.Get();
                streamCount = 2;
            }
        }
        vctx->VideoProcessorBlt(vp.Get(), nv12OutViews[slot].Get(), 0, streamCount, streams);
        ctx->Flush();
    }

    void Shutdown(bool finalize) {
        if (writer) {
            if (finalize) writer->Finalize();
            writer.Reset();
        }
        dxgiMgr.Reset();
        for (int i = 0; i < kRingSize; ++i) {
            nv12OutViews[i].Reset();
            nv12Ring[i].Reset();
        }
        cursorInView.Reset();
        cursorTex.Reset();
        bgraInView.Reset();
        vp.Reset();
        vpe.Reset();
        vctx.Reset();
        vdev.Reset();
        cropBgra.Reset();
        dup.Reset();
        ctx.Reset();
        dev.Reset();
        if (mfStarted) {
            MFShutdown();
            mfStarted = false;
        }
    }
};

Recorder::Recorder() = default;

Recorder::~Recorder() {
    Stop();
}

std::wstring Recorder::EncoderName() const {
    return impl_ ? impl_->encoderName : L"";
}

bool Recorder::Start(const std::wstring& outMp4Path, const Config& cfg) {
    if (active_.load()) return false;
    stopReq_.store(false);
    paused_.store(false);
    failed_.store(false);

    auto impl = std::make_unique<Impl>();
    impl->cfg = cfg;
    impl->outPath = outMp4Path;
    impl->cropX = cfg.region.left - cfg.monitor.left;
    impl->cropY = cfg.region.top - cfg.monitor.top;
    impl->cropW = (cfg.region.right - cfg.region.left) & ~1;
    impl->cropH = (cfg.region.bottom - cfg.region.top) & ~1;
    if (impl->cropW < 16 || impl->cropH < 16) return false;

    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool ok = impl->InitD3DAndDup() && impl->InitMediaFoundation();
    if (!ok) {
        impl->Shutdown(false);
        DeleteFileW(outMp4Path.c_str());
        if (SUCCEEDED(com)) CoUninitialize();
        return false;
    }
    if (SUCCEEDED(com)) CoUninitialize();

    impl_ = std::move(impl);
    active_.store(true);

    worker_ = std::thread([this] {
        const HRESULT tcom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

        LARGE_INTEGER freq{}, qpcStart{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&qpcStart);

        auto toHns = [&](LARGE_INTEGER now) -> LONGLONG {
            return (LONGLONG)(((now.QuadPart - qpcStart.QuadPart) * 10'000'000LL) / freq.QuadPart);
        };

        int effectiveFps = std::clamp(impl_->cfg.fps, 1, 120);
        int slot = 0;
        bool hasFirstFrame = false;
        int lastEncodedSlot = 0;
        LONGLONG lastSubmitHns = -1;
        LONGLONG pausedTotalHns = 0;
        LONGLONG pauseBeganHns = 0;
        bool wasPaused = false;
        bool nextDiscontinuity = false;
        int consecutiveSlow = 0, consecutiveFast = 0;

        RECT cropRect{impl_->cropX, impl_->cropY, impl_->cropX + impl_->cropW, impl_->cropY + impl_->cropH};
        std::vector<RECT> dirtyBuf;
        std::vector<uint8_t> shapeBuf;
        std::vector<uint32_t> cursorBgra;

        while (!stopReq_.load(std::memory_order_relaxed)) {
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            LONGLONG rawHns = toHns(now);

            const bool isPaused = paused_.load(std::memory_order_relaxed);
            if (isPaused) {
                if (!wasPaused) {
                    wasPaused = true;
                    pauseBeganHns = rawHns;
                }
                Sleep(20);
                continue;
            }
            if (wasPaused) {
                pausedTotalHns += (rawHns - pauseBeganHns);
                wasPaused = false;
                nextDiscontinuity = true;
            }

            LONGLONG ptsHns = std::max<LONGLONG>(0, rawHns - pausedTotalHns);
            LONGLONG targetStepHns = 10'000'000LL / std::max(1, effectiveFps);
            UINT waitMs = (UINT)std::clamp<LONGLONG>(targetStepHns / 10'000LL, 4, 33);

            DXGI_OUTDUPL_FRAME_INFO fi{};
            ComPtr<IDXGIResource> res;
            HRESULT hr = impl_->dup->AcquireNextFrame(waitMs, &fi, &res);

            if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
                // Static screen: emit a zero-copy heartbeat every 500ms so MP4 seeking & rate control stay smooth.
                if (hasFirstFrame && (ptsHns - lastSubmitHns) >= 5'000'000LL) {
                    if (!impl_->SubmitSlot(lastEncodedSlot, ptsHns, targetStepHns, nextDiscontinuity)) {
                        failed_.store(true);
                        break;
                    }
                    lastSubmitHns = ptsHns;
                    nextDiscontinuity = false;
                }
                continue;
            }
            if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
                Log(L"gpu_recorder: DXGI lost during recording hr=0x%08X", (unsigned)hr);
                failed_.store(true);
                break;
            }
            if (FAILED(hr)) {
                Sleep(4);
                continue;
            }

            bool cursorTouchedCrop = false;
            if (impl_->cfg.drawCursor && fi.LastMouseUpdateTime.QuadPart > 0) {
                RECT oldCur{impl_->cursorPos.x, impl_->cursorPos.y,
                            impl_->cursorPos.x + impl_->cursorW, impl_->cursorPos.y + impl_->cursorH};
                bool wasIn = impl_->cursorVisible && RectsIntersect(oldCur, cropRect);
                impl_->cursorVisible = fi.PointerPosition.Visible != FALSE;
                impl_->cursorPos = fi.PointerPosition.Position;
                if (fi.PointerShapeBufferSize > 0) {
                    shapeBuf.resize(fi.PointerShapeBufferSize);
                    UINT req = 0;
                    DXGI_OUTDUPL_POINTER_SHAPE_INFO sinfo{};
                    if (SUCCEEDED(impl_->dup->GetFramePointerShape((UINT)shapeBuf.size(), shapeBuf.data(), &req, &sinfo))) {
                        int cw = 0, ch = 0;
                        if (BuildCursorBgra(shapeBuf, sinfo, cursorBgra, cw, ch))
                            impl_->UpdateCursorTexture(cursorBgra, cw, ch);
                    }
                }
                RECT newCur{impl_->cursorPos.x, impl_->cursorPos.y,
                            impl_->cursorPos.x + impl_->cursorW, impl_->cursorPos.y + impl_->cursorH};
                bool nowIn = impl_->cursorVisible && RectsIntersect(newCur, cropRect);
                cursorTouchedCrop = wasIn || nowIn;
            }

            bool contentTouchedCrop = !hasFirstFrame;
            if (!contentTouchedCrop && fi.LastPresentTime.QuadPart > 0) {
                // Dirty-rect optimization: if screen updates happened outside our crop RECT, skip GPU blt & encode!
                UINT dirtyBytes = 0;
                HRESULT dhr = impl_->dup->GetFrameDirtyRects(0, nullptr, &dirtyBytes);
                if (dhr == DXGI_ERROR_MORE_DATA && dirtyBytes > 0) {
                    dirtyBuf.resize(dirtyBytes / sizeof(RECT));
                    if (SUCCEEDED(impl_->dup->GetFrameDirtyRects(dirtyBytes, dirtyBuf.data(), &dirtyBytes))) {
                        for (const RECT& dr : dirtyBuf) {
                            if (RectsIntersect(dr, cropRect)) {
                                contentTouchedCrop = true;
                                break;
                            }
                        }
                    } else {
                        contentTouchedCrop = true;
                    }
                } else {
                    contentTouchedCrop = true;
                }
            }

            if (!contentTouchedCrop && !cursorTouchedCrop) {
                impl_->dup->ReleaseFrame();
                if (hasFirstFrame && (ptsHns - lastSubmitHns) >= 5'000'000LL) {
                    if (!impl_->SubmitSlot(lastEncodedSlot, ptsHns, targetStepHns, nextDiscontinuity)) {
                        failed_.store(true);
                        break;
                    }
                    lastSubmitHns = ptsHns;
                    nextDiscontinuity = false;
                }
                continue;
            }

            // Pace frames to target FPS (avoid over-encoding on 144Hz/240Hz monitors).
            QueryPerformanceCounter(&now);
            ptsHns = std::max<LONGLONG>(0, toHns(now) - pausedTotalHns);
            if (hasFirstFrame && (ptsHns - lastSubmitHns) < (targetStepHns * 85 / 100)) {
                // Still copy into cropBgra if content changed? No, next Present will have it; release immediately.
                impl_->dup->ReleaseFrame();
                continue;
            }

            LARGE_INTEGER t0{};
            QueryPerformanceCounter(&t0);

            ComPtr<ID3D11Texture2D> desktopTex;
            bool copied = false;
            if (res && SUCCEEDED(res.As(&desktopTex)) && desktopTex) {
                D3D11_BOX box{(UINT)impl_->cropX, (UINT)impl_->cropY, 0,
                              (UINT)(impl_->cropX + impl_->cropW), (UINT)(impl_->cropY + impl_->cropH), 1};
                impl_->ctx->CopySubresourceRegion(impl_->cropBgra.Get(), 0, 0, 0, 0, desktopTex.Get(), 0, &box);
                copied = true;
            }
            // Release DWM lock IMMEDIATELY before VideoProcessorBlt + WriteSample!
            impl_->dup->ReleaseFrame();
            if (!copied) continue;

            impl_->ConvertCropToNv12(slot);
            LONGLONG durHns = hasFirstFrame ? std::clamp<LONGLONG>(ptsHns - lastSubmitHns, 10'000LL, 5'000'000LL)
                                            : targetStepHns;
            if (!impl_->SubmitSlot(slot, ptsHns, durHns, nextDiscontinuity)) {
                failed_.store(true);
                break;
            }
            lastEncodedSlot = slot;
            slot = (slot + 1) % kRingSize;
            lastSubmitHns = ptsHns;
            hasFirstFrame = true;
            nextDiscontinuity = false;

            // Adaptive GPU-load throttle: if 3D load stalls VideoProcessor/NVENC, step down FPS smoothly.
            if (impl_->cfg.adaptiveThrottle) {
                LARGE_INTEGER t1{};
                QueryPerformanceCounter(&t1);
                double ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart;
                double budgetMs = 1000.0 / std::max(1, effectiveFps);
                if (ms > budgetMs * 0.85) {
                    consecutiveFast = 0;
                    if (++consecutiveSlow >= 5 && effectiveFps > 24) {
                        effectiveFps = std::max(24, effectiveFps / 2);
                        consecutiveSlow = 0;
                        Log(L"gpu_recorder: GPU busy (%.1fms/frame), stepping capture down to %dfps", ms, effectiveFps);
                    }
                } else if (ms < 8.0 && effectiveFps < impl_->cfg.fps) {
                    consecutiveSlow = 0;
                    if (++consecutiveFast >= 30) {
                        effectiveFps = impl_->cfg.fps;
                        consecutiveFast = 0;
                    }
                } else {
                    consecutiveSlow = 0;
                }
            }
        }

        impl_->Shutdown(hasFirstFrame && !failed_.load());
        if (SUCCEEDED(tcom)) CoUninitialize();
        active_.store(false);
    });
    return true;
}

void Recorder::SetPaused(bool paused) {
    paused_.store(paused, std::memory_order_relaxed);
}

bool Recorder::Stop() {
    stopReq_.store(true, std::memory_order_relaxed);
    if (worker_.joinable()) worker_.join();
    bool ok = !failed_.load();
    impl_.reset();
    return ok;
}

}  // namespace gpu_recorder
