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
#include <dwmapi.h>
#include <mmsystem.h>
#include <strmif.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <future>
#include <mutex>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace gpu_recorder {

int CqToMfQuality(int cq) {
    // Map x264/NVENC CQ (0=best..51=worst, typical 18..28) -> MF quality (100=best..1=worst, typical 65..85).
    cq = std::clamp(cq, 0, 51);
    return std::clamp(100 - (cq * 100) / 51, 35, 98);
}

namespace {

constexpr int kRingSize = 8;

struct TimerPeriodGuard {
    bool active = false;
    TimerPeriodGuard() { active = (timeBeginPeriod(1) == TIMERR_NOERROR); }
    ~TimerPeriodGuard() { if (active) timeEndPeriod(1); }
};

void WaitUntilQpc(HANDLE timer, LONGLONG freq, LONGLONG targetQpc, const std::atomic<bool>& stopReq) {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    LONGLONG remTicks = targetQpc - now.QuadPart;
    if (remTicks <= 0) return;

    // Sleep via high-resolution waitable timer until 0.6 ms before target, then spin-wait for <50 us precision.
    LONGLONG remHns = (remTicks * 10'000'000LL) / freq;
    if (timer && remHns > 8'000LL) {
        LARGE_INTEGER due{};
        due.QuadPart = -(remHns - 6'000LL);
        if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
            WaitForSingleObject(timer, 25);
        }
    } else if (remHns > 20'000LL) {
        Sleep((DWORD)((remHns - 10'000LL) / 10'000LL));
    }

    while (!stopReq.load(std::memory_order_relaxed)) {
        QueryPerformanceCounter(&now);
        if (now.QuadPart >= targetQpc) break;
        YieldProcessor();
    }
}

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

void ComputeSmartBitrate(int outW, int outH, int fps, int quality, UINT32& outMean, UINT32& outMax) {
    // Sub-linear pixel-rate curve tuned for crisp, lightweight H.264 High+CABAC screen/game clips:
    // 1080p30 @ default CQ 23 -> ~4.5 Mbps avg / 8.0 Mbps peak (~10-20 MB/min desktop, razor-sharp edges).
    // 1080p60 @ default CQ 23 -> ~7.2 Mbps avg / 12.5 Mbps peak.
    const double pxPerSec = (double)outW * (double)outH * (double)std::max(1, fps);
    const double refPxPerSec = 1920.0 * 1080.0 * 30.0;
    const double scale = std::pow(std::max(0.05, pxPerSec / refPxPerSec), 0.72);
    // quality is 35..98 (default cq=23 -> quality=55 -> qMul=1.0).
    const double qMul = std::clamp(0.55 + (double)(quality - 35) * 0.0225, 0.55, 1.85);
    const double mean = 4'500'000.0 * scale * qMul;
    outMean = (UINT32)std::clamp(mean, 1'000'000.0, 14'000'000.0);
    outMax = (UINT32)std::clamp(mean * 1.75, 2'000'000.0, 22'000'000.0);
}

void ConfigureCodecApi(ICodecAPI* api, UINT32 meanBitrate, UINT32 maxBitrate, int quality, int fps) {
    if (!api) return;
    VARIANT v{};
    v.vt = VT_BOOL;
    v.boolVal = VARIANT_TRUE;
    api->SetValue(&CODECAPI_AVLowLatencyMode, &v);

    v.vt = VT_BOOL;
    v.boolVal = VARIANT_TRUE;
    api->SetValue(&CODECAPI_AVEncH264CABACEnable, &v);  // 15-20% smaller files at identical quality

    v.vt = VT_UI4;
    v.ulVal = 0;  // No B-frames: zero reorder lag, clean monotonic PTS==DTS
    api->SetValue(&CODECAPI_AVEncMPVDefaultBPictureCount, &v);

    // PeakConstrainedVBR: strictly caps spikes (no 20Mbps bloat!) while dropping to ~200kbps on static screens.
    v.vt = VT_UI4;
    v.ulVal = eAVEncCommonRateControlMode_PeakConstrainedVBR;
    if (FAILED(api->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v))) {
        v.ulVal = eAVEncCommonRateControlMode_UnconstrainedVBR;
        api->SetValue(&CODECAPI_AVEncCommonRateControlMode, &v);
    }

    v.vt = VT_UI4;
    v.ulVal = meanBitrate;
    api->SetValue(&CODECAPI_AVEncCommonMeanBitRate, &v);

    v.vt = VT_UI4;
    v.ulVal = maxBitrate;
    api->SetValue(&CODECAPI_AVEncCommonMaxBitRate, &v);

    v.vt = VT_UI4;
    v.ulVal = maxBitrate;  // 1-second VBV buffer for smooth Telegram/mpv/browser decode
    api->SetValue(&CODECAPI_AVEncCommonBufferSize, &v);

    v.vt = VT_UI4;
    v.ulVal = (ULONG)std::clamp(quality, 1, 100);
    api->SetValue(&CODECAPI_AVEncCommonQuality, &v);

    v.vt = VT_UI4;
    v.ulVal = 65;  // Higher quality NVENC motion estimation with zero CPU overhead
    api->SetValue(&CODECAPI_AVEncCommonQualityVsSpeed, &v);

    v.vt = VT_UI4;
    v.ulVal = (ULONG)std::max(1, fps * 2);  // Keyframe every 2s for instant Telegram/mpv seeking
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
    int outW = 0, outH = 0;
    UINT32 meanBitrate = 3'500'000, maxBitrate = 6'000'000;

    // D3D11 + DXGI
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<IDXGIOutput1> foundOutput;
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

    // GDI capture fallback when DXGI Desktop Duplication returns E_ACCESSDENIED (still hardware NVENC encoded!)
    bool useGdi = false;
    HDC gdiScreen = nullptr;
    HDC gdiMem = nullptr;
    HBITMAP gdiBmp = nullptr;
    HGDIOBJ gdiOld = nullptr;
    void* gdiBits = nullptr;
    std::vector<uint32_t> synthBuf;

    void RenderSyntheticFrame(double elapsedSec) {
        if (!cropBgra || cropW <= 0 || cropH <= 0) return;
        const size_t total = (size_t)cropW * cropH;
        if (synthBuf.size() != total) synthBuf.resize(total);
        const double speedPxPerSec = 360.0;
        const int barW = 44;
        const int travelW = std::max(1, cropW - barW - 40);
        double phase = std::fmod(std::max(0.0, elapsedSec) * speedPxPerSec, 2.0 * travelW);
        double bx = (phase <= travelW) ? (20.0 + phase) : (20.0 + 2.0 * travelW - phase);
        int ix = (int)std::lround(bx);
        uint32_t* px = synthBuf.data();
        for (int py = 0; py < cropH; ++py) {
            uint32_t* row = px + (size_t)py * cropW;
            bool rowGrid = (py % 40 == 0);
            for (int px_i = 0; px_i < cropW; ++px_i) {
                row[px_i] = (rowGrid || (px_i % 40 == 0)) ? 0xFF282C34u : 0xFF14161Au;
            }
        }
        int y0 = cropH / 5, y1 = cropH - cropH / 5;
        for (int py = y0; py < y1; ++py) {
            uint32_t* row = px + (size_t)py * cropW;
            for (int dx = 0; dx < barW; ++dx) {
                int cx = ix + dx;
                if (cx >= 0 && cx < cropW) {
                    row[cx] = (dx >= 4 && dx < barW - 4) ? 0xFFFFFFFFu : 0xFF00FF80u;
                }
            }
        }
        ctx->UpdateSubresource(cropBgra.Get(), 0, nullptr, px, (UINT)(cropW * 4), 0);
    }

    // Media Foundation
    bool mfStarted = false;
    UINT resetToken = 0;
    ComPtr<IMFDXGIDeviceManager> dxgiMgr;
    ComPtr<IMFSinkWriter> writer;
    DWORD streamIdx = 0;

    bool InitGdiFallback() {
        gdiScreen = GetDC(nullptr);
        if (!gdiScreen) return false;
        gdiBmp = CreateDib(cropW, cropH, &gdiBits);
        if (!gdiBmp || !gdiBits) {
            ReleaseDC(nullptr, gdiScreen);
            gdiScreen = nullptr;
            return false;
        }
        gdiMem = CreateCompatibleDC(gdiScreen);
        if (!gdiMem) {
            DeleteObject(gdiBmp);
            gdiBmp = nullptr;
            ReleaseDC(nullptr, gdiScreen);
            gdiScreen = nullptr;
            return false;
        }
        gdiOld = SelectObject(gdiMem, gdiBmp);
        useGdi = true;
        return true;
    }

    bool GrabGdiToCropBgra() {
        if (!gdiScreen || !gdiMem || !gdiBits || !cropBgra) return false;
        if (!BitBlt(gdiMem, 0, 0, cropW, cropH, gdiScreen, cfg.region.left, cfg.region.top, SRCCOPY)) return true;
        if (cfg.drawCursor) {
            CURSORINFO ci{sizeof(ci)};
            if (GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) && ci.hCursor) {
                ICONINFO ii{};
                int hx = 0, hy = 0;
                if (GetIconInfo(ci.hCursor, &ii)) {
                    hx = (int)ii.xHotspot;
                    hy = (int)ii.yHotspot;
                    if (ii.hbmMask) DeleteObject(ii.hbmMask);
                    if (ii.hbmColor) DeleteObject(ii.hbmColor);
                }
                int cx = ci.ptScreenPos.x - cfg.region.left - hx;
                int cy = ci.ptScreenPos.y - cfg.region.top - hy;
                if (cx > -128 && cy > -128 && cx < cropW + 128 && cy < cropH + 128) {
                    DrawIconEx(gdiMem, cx, cy, ci.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
                }
            }
        }
        GdiFlush();
        ctx->UpdateSubresource(cropBgra.Get(), 0, nullptr, gdiBits, (UINT)(cropW * 4), 0);
        return true;
    }

    bool InitD3DAndDup() {
        ComPtr<IDXGIFactory1> fac;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) return false;

        ComPtr<IDXGIAdapter1> foundAdapter;
        ComPtr<IDXGIAdapter1> firstAdapter;
        ComPtr<IDXGIOutput1> firstOutput;
        foundOutput.Reset();
        for (UINT ai = 0;; ++ai) {
            ComPtr<IDXGIAdapter1> ad;
            if (fac->EnumAdapters1(ai, &ad) == DXGI_ERROR_NOT_FOUND) break;
            for (UINT oi = 0;; ++oi) {
                ComPtr<IDXGIOutput> out;
                if (ad->EnumOutputs(oi, &out) == DXGI_ERROR_NOT_FOUND) break;
                if (!firstAdapter) {
                    ComPtr<IDXGIOutput1> out1;
                    if (SUCCEEDED(out.As(&out1))) {
                        firstAdapter = ad;
                        firstOutput = out1;
                    }
                }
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
        if ((!foundAdapter || !foundOutput) && (cfg.forceGdi || cfg.syntheticMotion)) {
            foundAdapter = firstAdapter;
            foundOutput = firstOutput;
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

        if (!cfg.syntheticMotion) {
            if (cfg.forceGdi) {
                Log(L"gpu_recorder: cross-monitor region, using GDI -> GPU NVENC path");
                if (!InitGdiFallback()) return false;
            } else {
                hr = foundOutput->DuplicateOutput(dev.Get(), &dup);
                if (FAILED(hr) || !dup) {
                    Log(L"gpu_recorder: DuplicateOutput failed hr=0x%08X, using GDI -> GPU NVENC path", (unsigned)hr);
                    if (!InitGdiFallback()) return false;
                }
            }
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
        cd.OutputWidth = (UINT)outW;
        cd.OutputHeight = (UINT)outH;
        cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;
        if (FAILED(vdev->CreateVideoProcessorEnumerator(&cd, &vpe))) {
            cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
            if (FAILED(vdev->CreateVideoProcessorEnumerator(&cd, &vpe))) return false;
        }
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

        // 4-slot VRAM NV12 ring buffer at output resolution (GPU-scaled if MaxHeight < cropH).
        D3D11_TEXTURE2D_DESC nd{};
        nd.Width = (UINT)outW;
        nd.Height = (UINT)outH;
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
        if (FAILED(MFCreateAttributes(&attr, 7))) return false;
        attr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        attr->SetUnknown(MF_SINK_WRITER_D3D_MANAGER, dxgiMgr.Get());
        attr->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, TRUE);
        attr->SetUINT32(MF_LOW_LATENCY, TRUE);
        attr->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);

        if (FAILED(MFCreateSinkWriterFromURL(outPath.c_str(), nullptr, attr.Get(), &writer)) || !writer)
            return false;

        ComputeSmartBitrate(outW, outH, cfg.fps, cfg.quality, meanBitrate, maxBitrate);

        // Output H.264 stream type (High profile, BT.709 VUI, clean CFR metadata)
        ComPtr<IMFMediaType> outType;
        if (FAILED(MFCreateMediaType(&outType))) return false;
        outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        outType->SetUINT32(MF_MT_AVG_BITRATE, meanBitrate);
        outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        outType->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        outType->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        outType->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        outType->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        MFSetAttributeSize(outType.Get(), MF_MT_FRAME_SIZE, (UINT32)outW, (UINT32)outH);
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
        inType->SetUINT32(MF_MT_DEFAULT_STRIDE, (UINT32)outW);
        inType->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        inType->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        inType->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        inType->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        MFSetAttributeSize(inType.Get(), MF_MT_FRAME_SIZE, (UINT32)outW, (UINT32)outH);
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
                    if (SUCCEEDED(mft.As(&api))) ConfigureCodecApi(api.Get(), meanBitrate, maxBitrate, cfg.quality, cfg.fps);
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
            ConfigureCodecApi(svcApi.Get(), meanBitrate, maxBitrate, cfg.quality, cfg.fps);
        }

        if (FAILED(writer->BeginWriting())) return false;
        Log(L"gpu_recorder: %s CFR VRAM pipeline active (%dx%d -> %dx%d @ %dfps, %.1f/%.1f Mbps, encoder='%s')",
            useGdi ? L"gdi->gpu" : L"zero-copy", cropW, cropH, outW, outH, cfg.fps, meanBitrate / 1e6, maxBitrate / 1e6, encoderName.c_str());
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
        RECT srcFull{0, 0, cropW, cropH};
        RECT dstFull{0, 0, outW, outH};
        vctx->VideoProcessorSetStreamSourceRect(vp.Get(), 0, TRUE, &srcFull);
        vctx->VideoProcessorSetStreamDestRect(vp.Get(), 0, TRUE, &dstFull);
        vctx->VideoProcessorSetOutputTargetRect(vp.Get(), TRUE, &dstFull);

        D3D11_VIDEO_PROCESSOR_STREAM streams[2]{};
        UINT streamCount = 1;
        streams[0].Enable = TRUE;
        streams[0].pInputSurface = bgraInView.Get();

        if (!useGdi && cfg.drawCursor && cursorVisible && cursorHasShape && cursorInView) {
            int cx = cursorPos.x - cropX;
            int cy = cursorPos.y - cropY;
            RECT cDst{cx, cy, cx + cursorW, cy + cursorH};
            RECT clipped{};
            if (IntersectRect(&clipped, &cDst, &srcFull)) {
                RECT cSrc{clipped.left - cx, clipped.top - cy, clipped.right - cx, clipped.bottom - cy};
                RECT scaledDst{
                    MulDiv(clipped.left, outW, cropW),
                    MulDiv(clipped.top, outH, cropH),
                    std::max(MulDiv(clipped.left, outW, cropW) + 1, MulDiv(clipped.right, outW, cropW)),
                    std::max(MulDiv(clipped.top, outH, cropH) + 1, MulDiv(clipped.bottom, outH, cropH)),
                };
                vctx->VideoProcessorSetStreamSourceRect(vp.Get(), 1, TRUE, &cSrc);
                vctx->VideoProcessorSetStreamDestRect(vp.Get(), 1, TRUE, &scaledDst);
                vctx->VideoProcessorSetStreamAlpha(vp.Get(), 1, TRUE, 1.0f);
                streams[1].Enable = TRUE;
                streams[1].pInputSurface = cursorInView.Get();
                streamCount = 2;
            }
        }
        vctx->VideoProcessorBlt(vp.Get(), nv12OutViews[slot].Get(), 0, streamCount, streams);
        ctx->Flush();
    }

    void SeedCursorFromSystem() {
        if (!cfg.drawCursor || useGdi || cfg.syntheticMotion) return;
        CURSORINFO ci{sizeof(ci)};
        if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor) return;
        ICONINFO ii{};
        if (!GetIconInfo(ci.hCursor, &ii)) return;
        BITMAP bm{};
        int w = 32, h = 32;
        if (ii.hbmColor && GetObjectW(ii.hbmColor, sizeof(bm), &bm) && bm.bmWidth > 0 && bm.bmHeight > 0) {
            w = std::min<int>(bm.bmWidth, 256);
            h = std::min<int>(bm.bmHeight, 256);
        } else if (ii.hbmMask && GetObjectW(ii.hbmMask, sizeof(bm), &bm) && bm.bmWidth > 0 && bm.bmHeight >= 2) {
            w = std::min<int>(bm.bmWidth, 256);
            h = std::min<int>(bm.bmHeight / 2, 256);
        }
        int hx = (int)ii.xHotspot, hy = (int)ii.yHotspot;
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
        if (ii.hbmMask) DeleteObject(ii.hbmMask);

        void *kb = nullptr, *wb = nullptr;
        HBITMAP kbmp = CreateDib(w, h, &kb), wbmp = CreateDib(w, h, &wb);
        HDC dc = CreateCompatibleDC(nullptr);
        if (kbmp && wbmp && kb && wb && dc) {
            HGDIOBJ old = SelectObject(dc, kbmp);
            PatBlt(dc, 0, 0, w, h, BLACKNESS);
            DrawIconEx(dc, 0, 0, ci.hCursor, w, h, 0, nullptr, DI_NORMAL);
            SelectObject(dc, wbmp);
            PatBlt(dc, 0, 0, w, h, WHITENESS);
            DrawIconEx(dc, 0, 0, ci.hCursor, w, h, 0, nullptr, DI_NORMAL);
            GdiFlush();
            SelectObject(dc, old);

            std::vector<uint32_t> px((size_t)w * h);
            const auto* K = (const uint32_t*)kb;
            const auto* W = (const uint32_t*)wb;
            for (size_t i = 0; i < px.size(); ++i) {
                int d = 0;
                for (int sh : {0, 8, 16}) d = std::max(d, (int)((W[i] >> sh) & 255) - (int)((K[i] >> sh) & 255));
                uint32_t a = (uint32_t)std::clamp(255 - d, 0, 255);
                uint32_t r = a ? std::min(255u, ((K[i] >> 16) & 255u) * 255u / a) : 0;
                uint32_t g = a ? std::min(255u, ((K[i] >> 8) & 255u) * 255u / a) : 0;
                uint32_t b = a ? std::min(255u, (K[i] & 255u) * 255u / a) : 0;
                px[i] = (a << 24) | (r << 16) | (g << 8) | b;
            }
            UpdateCursorTexture(px, w, h);
            cursorVisible = true;
            cursorPos = {ci.ptScreenPos.x - cfg.monitor.left - hx, ci.ptScreenPos.y - cfg.monitor.top - hy};
        }
        if (dc) DeleteDC(dc);
        if (kbmp) DeleteObject(kbmp);
        if (wbmp) DeleteObject(wbmp);
    }

    // Guarantees `cropBgra` holds valid desktop pixels at t=0 even when the desktop is 100% static!
    bool SeedInitialFrame() {
        if (cfg.syntheticMotion) {
            RenderSyntheticFrame(0.0);
            return true;
        }
        if (useGdi) return GrabGdiToCropBgra();
        DXGI_OUTDUPL_FRAME_INFO fi{};
        ComPtr<IDXGIResource> res;
        if (dup && SUCCEEDED(dup->AcquireNextFrame(24, &fi, &res))) {
            bool got = false;
            if (cfg.drawCursor) {
                if (fi.LastMouseUpdateTime.QuadPart > 0) {
                    cursorVisible = fi.PointerPosition.Visible != FALSE;
                    cursorPos = fi.PointerPosition.Position;
                }
                if (fi.PointerShapeBufferSize > 0) {
                    std::vector<uint8_t> shapeBuf(fi.PointerShapeBufferSize);
                    UINT req = 0;
                    DXGI_OUTDUPL_POINTER_SHAPE_INFO sinfo{};
                    if (SUCCEEDED(dup->GetFramePointerShape((UINT)shapeBuf.size(), shapeBuf.data(), &req, &sinfo))) {
                        std::vector<uint32_t> cBgra;
                        int cw = 0, ch = 0;
                        if (BuildCursorBgra(shapeBuf, sinfo, cBgra, cw, ch))
                            UpdateCursorTexture(cBgra, cw, ch);
                    }
                }
            }
            if (fi.LastPresentTime.QuadPart != 0 && res) {
                ComPtr<ID3D11Texture2D> desktopTex;
                if (SUCCEEDED(res.As(&desktopTex)) && desktopTex) {
                    D3D11_TEXTURE2D_DESC td{};
                    desktopTex->GetDesc(&td);
                    UINT bx0 = (UINT)std::clamp<LONG>(cropX, 0, (LONG)td.Width);
                    UINT by0 = (UINT)std::clamp<LONG>(cropY, 0, (LONG)td.Height);
                    UINT bx1 = std::min(td.Width, bx0 + (UINT)cropW);
                    UINT by1 = std::min(td.Height, by0 + (UINT)cropH);
                    if (bx1 > bx0 && by1 > by0) {
                        D3D11_BOX box{bx0, by0, 0, bx1, by1, 1};
                        ctx->CopySubresourceRegion(cropBgra.Get(), 0, 0, 0, 0, desktopTex.Get(), 0, &box);
                        got = true;
                    }
                }
            }
            dup->ReleaseFrame();
            if (cfg.drawCursor && !cursorHasShape) SeedCursorFromSystem();
            if (got) return true;
        }
        if (cfg.drawCursor && !cursorHasShape) SeedCursorFromSystem();
        // Static desktop fallback: seed initial cropBgra once via GDI BitBlt -> UpdateSubresource.
        HDC screen = GetDC(nullptr);
        if (!screen) return false;
        void* bits = nullptr;
        HBITMAP bmp = CreateDib(cropW, cropH, &bits);
        if (!bmp || !bits) {
            if (bmp) DeleteObject(bmp);
            ReleaseDC(nullptr, screen);
            return false;
        }
        HDC mem = CreateCompatibleDC(screen);
        HGDIOBJ old = SelectObject(mem, bmp);
        BitBlt(mem, 0, 0, cropW, cropH, screen, cfg.region.left, cfg.region.top, SRCCOPY);
        GdiFlush();
        auto* px = (uint32_t*)bits;
        size_t total = (size_t)cropW * cropH;
        for (size_t i = 0; i < total; ++i) px[i] |= 0xFF000000u;
        ctx->UpdateSubresource(cropBgra.Get(), 0, nullptr, px, (UINT)(cropW * 4), 0);
        SelectObject(mem, old);
        DeleteDC(mem);
        ReleaseDC(nullptr, screen);
        DeleteObject(bmp);
        return true;
    }

    ~Impl() { Shutdown(false); }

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
        foundOutput.Reset();
        ctx.Reset();
        dev.Reset();
        if (gdiMem) {
            if (gdiOld) SelectObject(gdiMem, gdiOld);
            DeleteDC(gdiMem);
            gdiMem = nullptr;
            gdiOld = nullptr;
        }
        if (gdiBmp) {
            DeleteObject(gdiBmp);
            gdiBmp = nullptr;
            gdiBits = nullptr;
        }
        if (gdiScreen) {
            ReleaseDC(nullptr, gdiScreen);
            gdiScreen = nullptr;
        }
        useGdi = false;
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
    if (worker_.joinable()) worker_.join();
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

    // Optional zero-cost GPU downscale (ID3D11VideoProcessor) so 2K/4K captures stay H.264 Level 4.1
    // and play smoothly in Telegram, Discord, mobile, and mpv with 2-3x smaller files.
    impl->outW = impl->cropW;
    impl->outH = impl->cropH;
    if (cfg.maxHeight > 0 && impl->cropH > cfg.maxHeight) {
        impl->outH = std::max(16, cfg.maxHeight & ~1);
        impl->outW = std::max(16, ((int)std::llround((double)impl->cropW * impl->outH / impl->cropH)) & ~1);
    }
    outW_.store(impl->outW, std::memory_order_relaxed);
    outH_.store(impl->outH, std::memory_order_relaxed);

    impl_ = std::move(impl);
    std::promise<bool> readyPromise;
    auto readyFuture = readyPromise.get_future();

    try {
        worker_ = std::thread([this, ready = std::move(readyPromise)]() mutable {
            const HRESULT tcom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            bool initOk = impl_->InitD3DAndDup() && impl_->InitMediaFoundation() && impl_->SeedInitialFrame();
            if (!initOk) {
                impl_->Shutdown(false);
                DeleteFileW(impl_->outPath.c_str());
                if (SUCCEEDED(tcom)) CoUninitialize();
                ready.set_value(false);
                return;
            }
            active_.store(true, std::memory_order_relaxed);
            ready.set_value(true);
            TimerPeriodGuard timerPeriod;
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

            HANDLE hiResTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            if (!hiResTimer) hiResTimer = CreateWaitableTimerW(nullptr, FALSE, nullptr);

            // Dedicated encode/mux thread decouples NVENC + MP4 disk flushes from capture pacing!
            struct QueuedFrame {
                int slot = 0;
                LONGLONG ptsHns = 0;
                LONGLONG durHns = 0;
                bool discontinuity = false;
            };
            std::mutex qMu;
            std::condition_variable qCv;
            std::deque<QueuedFrame> queue;
            bool slotBusy[kRingSize]{};
            bool encodeDone = false;
            std::atomic<int> encodedFrames{0};

            std::thread encodeThread([&]() {
                const HRESULT ecom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
                for (;;) {
                    QueuedFrame qf{};
                    {
                        std::unique_lock<std::mutex> lk(qMu);
                        qCv.wait(lk, [&]() { return !queue.empty() || encodeDone; });
                        if (queue.empty() && encodeDone) break;
                        qf = queue.front();
                        queue.pop_front();
                    }
                    bool ok = impl_->SubmitSlot(qf.slot, qf.ptsHns, qf.durHns, qf.discontinuity);
                    {
                        std::lock_guard<std::mutex> lk(qMu);
                        slotBusy[qf.slot] = false;
                    }
                    qCv.notify_all();
                    if (!ok) {
                        failed_.store(true);
                        break;
                    }
                    encodedFrames.fetch_add(1, std::memory_order_relaxed);
                }
                if (SUCCEEDED(ecom)) CoUninitialize();
            });

            LARGE_INTEGER freq{}, qpcStart{};
            QueryPerformanceFrequency(&freq);
            if (impl_->cfg.syncStartQpc > 0) {
                // Multi-cam synchronized epoch: every camera locks to the exact same CFR frame grid.
                qpcStart.QuadPart = impl_->cfg.syncStartQpc;
            } else if (!impl_->cfg.syntheticMotion && !impl_->useGdi) {
                // Phase-lock capture grid +1.5 ms after DWM VSync so every pacing tick lands right after a fresh frame.
                DwmFlush();
                QueryPerformanceCounter(&qpcStart);
                qpcStart.QuadPart += (freq.QuadPart * 15) / 10'000;
            } else {
                QueryPerformanceCounter(&qpcStart);
            }

            const int targetFps = std::clamp(impl_->cfg.fps, 1, 120);
            int64_t frameIndex = 0;
            int nextSlot = 0;
            LONGLONG pausedTotalTicks = 0;
            LONGLONG pauseBeganTicks = 0;
            bool wasPaused = false;
            bool nextDiscontinuity = false;

            RECT cropRect{impl_->cropX, impl_->cropY, impl_->cropX + impl_->cropW, impl_->cropY + impl_->cropH};
            std::vector<RECT> dirtyBuf;
            std::vector<DXGI_OUTDUPL_MOVE_RECT> moveBuf;
            std::vector<uint8_t> shapeBuf;
            std::vector<uint32_t> cursorBgra;

            auto drainDda = [&]() -> bool {
                // Drain all queued DXGI frames right at the pacing boundary so cropBgra holds the freshest frame!
                // If no frame is immediately pending on try 0, grant DWM a 2ms micro-grace to catch a slightly jittered VSync.
                bool gotAny = false;
                for (int tries = 0; tries < 8; ++tries) {
                    DXGI_OUTDUPL_FRAME_INFO fi{};
                    ComPtr<IDXGIResource> res;
                    UINT timeoutMs = (tries == 0 && !gotAny) ? 0 : 0;
                    HRESULT hr = impl_->dup ? impl_->dup->AcquireNextFrame(timeoutMs, &fi, &res) : DXGI_ERROR_ACCESS_LOST;
                    if (hr == DXGI_ERROR_WAIT_TIMEOUT && tries == 0 && !gotAny && impl_->dup) {
                        hr = impl_->dup->AcquireNextFrame(2, &fi, &res);
                    }
                    if (hr == DXGI_ERROR_WAIT_TIMEOUT) break;
                    if (hr == DXGI_ERROR_ACCESS_LOST) {
                        impl_->dup.Reset();
                        if (impl_->foundOutput) impl_->foundOutput->DuplicateOutput(impl_->dev.Get(), &impl_->dup);
                        break;
                    }
                    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
                        Log(L"gpu_recorder: DXGI device removed hr=0x%08X", (unsigned)hr);
                        failed_.store(true);
                        return false;
                    }
                    if (FAILED(hr)) break;
                    gotAny = true;

                    if (impl_->cfg.drawCursor && (fi.LastMouseUpdateTime.QuadPart > 0 || fi.PointerShapeBufferSize > 0)) {
                        if (fi.LastMouseUpdateTime.QuadPart > 0) {
                            impl_->cursorVisible = fi.PointerPosition.Visible != FALSE;
                            impl_->cursorPos = fi.PointerPosition.Position;
                        }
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
                    }

                    bool contentTouchedCrop = false;
                    if (fi.LastPresentTime.QuadPart > 0) {
                        UINT moveBytes = 0;
                        HRESULT mhr = impl_->dup->GetFrameMoveRects(0, nullptr, &moveBytes);
                        if (mhr == DXGI_ERROR_MORE_DATA && moveBytes > 0) {
                            moveBuf.resize(moveBytes / sizeof(DXGI_OUTDUPL_MOVE_RECT));
                            if (SUCCEEDED(impl_->dup->GetFrameMoveRects(moveBytes, moveBuf.data(), &moveBytes))) {
                                for (const auto& mr : moveBuf) {
                                    if (RectsIntersect(mr.DestinationRect, cropRect)) {
                                        contentTouchedCrop = true;
                                        break;
                                    }
                                }
                            } else {
                                contentTouchedCrop = true;
                            }
                        }
                        if (!contentTouchedCrop) {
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
                            } else if (moveBytes == 0) {
                                contentTouchedCrop = true;
                            }
                        }
                    }

                    if (contentTouchedCrop && res) {
                        ComPtr<ID3D11Texture2D> desktopTex;
                        if (SUCCEEDED(res.As(&desktopTex)) && desktopTex) {
                            D3D11_TEXTURE2D_DESC td{};
                            desktopTex->GetDesc(&td);
                            UINT bx0 = (UINT)std::clamp<LONG>(impl_->cropX, 0, (LONG)td.Width);
                            UINT by0 = (UINT)std::clamp<LONG>(impl_->cropY, 0, (LONG)td.Height);
                            UINT bx1 = std::min(td.Width, bx0 + (UINT)impl_->cropW);
                            UINT by1 = std::min(td.Height, by0 + (UINT)impl_->cropH);
                            if (bx1 > bx0 && by1 > by0) {
                                D3D11_BOX box{bx0, by0, 0, bx1, by1, 1};
                                impl_->ctx->CopySubresourceRegion(impl_->cropBgra.Get(), 0, 0, 0, 0, desktopTex.Get(), 0, &box);
                            }
                        }
                    }
                    impl_->dup->ReleaseFrame();
                }
                return true;
            };

            while (!stopReq_.load(std::memory_order_relaxed) && !failed_.load(std::memory_order_relaxed)) {
                const bool isPaused = paused_.load(std::memory_order_relaxed);
                if (isPaused) {
                    if (!wasPaused) {
                        LARGE_INTEGER now{};
                        QueryPerformanceCounter(&now);
                        wasPaused = true;
                        pauseBeganTicks = now.QuadPart;
                    }
                    Sleep(15);
                    continue;
                }
                if (wasPaused) {
                    LARGE_INTEGER now{};
                    QueryPerformanceCounter(&now);
                    pausedTotalTicks += (now.QuadPart - pauseBeganTicks);
                    wasPaused = false;
                    nextDiscontinuity = true;
                }

                // Exact drift-free CFR grid: targetQpc = qpcStart + pausedTotal + frameIndex * freq / targetFps
                const LONGLONG targetQpc = qpcStart.QuadPart + pausedTotalTicks +
                                           (LONGLONG)(((__int64)frameIndex * freq.QuadPart) / targetFps);
                WaitUntilQpc(hiResTimer, freq.QuadPart, targetQpc, stopReq_);
                if (stopReq_.load(std::memory_order_relaxed)) break;

                if (impl_->cfg.syntheticMotion) {
                    LARGE_INTEGER now{};
                    QueryPerformanceCounter(&now);
                    double elapsedSec = (double)(now.QuadPart - qpcStart.QuadPart - pausedTotalTicks) / (double)freq.QuadPart;
                    impl_->RenderSyntheticFrame(elapsedSec);
                } else if (impl_->useGdi) {
                    impl_->GrabGdiToCropBgra();
                } else {
                    if (!drainDda()) break;
                }

                // Acquire an exclusive free NV12 ring slot (never overwrite a surface still queued for NVENC).
                {
                    std::unique_lock<std::mutex> lk(qMu);
                    while (slotBusy[nextSlot] && !stopReq_.load(std::memory_order_relaxed) && !failed_.load(std::memory_order_relaxed)) {
                        qCv.wait_for(lk, std::chrono::milliseconds(5));
                    }
                    if (stopReq_.load(std::memory_order_relaxed) || failed_.load(std::memory_order_relaxed)) break;
                }

                impl_->ConvertCropToNv12(nextSlot);

                // Exact drift-free 100ns timestamps (30fps -> 333333, 333333, 333334 -> exact 30/1 avg_frame_rate!).
                const LONGLONG ptsHns = (frameIndex * 10'000'000LL) / targetFps;
                const LONGLONG nextPtsHns = ((frameIndex + 1) * 10'000'000LL) / targetFps;
                const LONGLONG durHns = nextPtsHns - ptsHns;

                {
                    std::lock_guard<std::mutex> lk(qMu);
                    slotBusy[nextSlot] = true;
                    queue.push_back({nextSlot, ptsHns, durHns, nextDiscontinuity});
                }
                qCv.notify_one();

                nextDiscontinuity = false;
                nextSlot = (nextSlot + 1) % kRingSize;
                ++frameIndex;
            }

            {
                std::lock_guard<std::mutex> lk(qMu);
                encodeDone = true;
            }
            qCv.notify_all();
            if (encodeThread.joinable()) encodeThread.join();
            if (hiResTimer) CloseHandle(hiResTimer);

            // Always finalize MP4 moov atom if at least 1 frame was encoded, even if DXGI stopped mid-session!
            const int totalEncoded = encodedFrames.load();
            impl_->Shutdown(totalEncoded > 0);
            if (totalEncoded > 0) failed_.store(false);
            if (SUCCEEDED(tcom)) CoUninitialize();
            active_.store(false);
        });
    } catch (...) {
        impl_.reset();
        return false;
    }

    if (!readyFuture.get()) {
        if (worker_.joinable()) worker_.join();
        impl_.reset();
        return false;
    }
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
