#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <atomic>
#include <memory>
#include <string>
#include <thread>

namespace gpu_recorder {

struct Config {
    RECT region{};
    RECT monitor{};
    int fps = 30;
    int quality = 75;          // 1..100 (mapped from CRF/CQ)
    int maxHeight = 1080;      // 0 = native, else GPU-downscale preserving aspect (e.g. 1080 for Telegram/mpv)
    bool drawCursor = true;
    bool adaptiveThrottle = true;  // step down FPS if GPU 3D load stalls VideoProcessor/encoder
    bool syntheticMotion = false;  // self-test mode: render QPC-timed motion directly into cropBgra
    bool forceGdi = false;         // cross-monitor region: capture virtual desktop via GDI, encode on GPU NVENC
    LONGLONG syncStartQpc = 0;     // shared QPC epoch for multi-cam frame-accurate synchronization
};

// Native zero-copy screen recorder:
//   DXGI Desktop Duplication (VRAM) -> Dirty-Rect Skip -> ID3D11VideoProcessor (GPU Crop + BT.709 BGRA->NV12)
//   -> 4-slot NV12 VRAM Ring -> IMFDXGIDeviceManager -> Verified Hardware H.264 MFT (NVENC/AMF/QSV) -> MP4.
// Never reads pixels back to CPU RAM. Rejects silent Media Foundation CPU fallback so caller can cascade.
class Recorder {
public:
    Recorder();
    ~Recorder();

    bool Start(const std::wstring& outMp4Path, const Config& cfg);
    void SetPaused(bool paused);
    bool Stop();  // blocks until MP4 is finalized
    bool Active() const { return active_.load(std::memory_order_relaxed); }
    bool Failed() const { return failed_.load(std::memory_order_relaxed); }
    int OutWidth() const { return outW_.load(std::memory_order_relaxed); }
    int OutHeight() const { return outH_.load(std::memory_order_relaxed); }
    std::wstring EncoderName() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::atomic_bool active_{false};
    std::atomic_bool paused_{false};
    std::atomic_bool stopReq_{false};
    std::atomic_bool failed_{false};
    std::atomic_int outW_{0};
    std::atomic_int outH_{0};
    std::thread worker_;
};

// Quick helper to convert x264/NVENC CQ (0..51, lower=better) to Media Foundation quality (1..100, higher=better).
int CqToMfQuality(int cq);

}  // namespace gpu_recorder
