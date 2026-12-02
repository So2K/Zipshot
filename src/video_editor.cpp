#include "video_editor.h"
#include "common.h"
#include <dwmapi.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <regex>
#include <sstream>
#include <thread>
#include <vector>

// Pro native Win32 video editor:
// - Instant window open (<15 ms), live playback (Space, looped [In..Out]), frame step (,/.)
// - Async filmstrip + audio waveform overlay right on the timeline
// - Visual trim handles (In / Out), interactive crop with aspect presets (Free / 16:9 / 9:16 / 1:1)
// - Speed (0.5x..2x with synced atempo audio), 90° rotation, 1-click Mute, copy frame as PNG (F)
// - Target-size presets: Auto (0.1s lossless stream copy when possible, else NVENC/x264),
//   <= 8 MB (Discord), <= 25 MB (Telegram/Nitro), and high-quality palette GIF export!

bool IsVideoFile(const std::wstring& path) {
    const wchar_t* ext = PathFindExtensionW(path.c_str());
    return !_wcsicmp(ext, L".mp4") || !_wcsicmp(ext, L".mkv") || !_wcsicmp(ext, L".webm") ||
           !_wcsicmp(ext, L".mov") || !_wcsicmp(ext, L".avi");
}

namespace {

std::atomic_uint g_exportJobs{0};

const COLORREF kBg = RGB(24, 24, 28), kBar = RGB(34, 34, 40), kBtn = RGB(50, 50, 58), kBtnHover = RGB(66, 66, 78),
               kAccent = RGB(0, 138, 255), kAccentHover = RGB(30, 156, 255), kGreen = RGB(38, 138, 76),
               kAmber = RGB(178, 108, 28), kPurple = RGB(126, 76, 210), kBorder = RGB(56, 56, 66),
               kText = RGB(236, 238, 240), kDim = RGB(152, 155, 162);

constexpr UINT WM_VE_PROBED = WM_APP + 20;
constexpr UINT WM_VE_FRAME = WM_APP + 21;
constexpr UINT WM_VE_STRIP = WM_APP + 22;
constexpr UINT WM_VE_EXPORTED = WM_APP + 23;
constexpr UINT WM_VE_WAVEFORM = WM_APP + 24;
constexpr UINT WM_VE_PLAYFRAME = WM_APP + 25;
constexpr UINT WM_VE_PLAYSTOP = WM_APP + 26;
constexpr UINT WM_VE_SNAPSHOT = WM_APP + 27;
constexpr UINT_PTR kTimerSeek = 1;
constexpr int kStripCount = 14;
constexpr int kWaveBins = 200;

static constexpr double kSpeeds[] = {0.5, 0.75, 1.0, 1.25, 1.5, 2.0};
enum ExportPreset { P_Auto = 0, P_Discord8, P_Discord25, P_Gif, P_Count };
enum AspectPreset { A_Free = 0, A_16_9, A_9_16, A_1_1, A_Count };

struct VideoMeta {
    int w = 0, h = 0;
    double duration = 0;
    double fps = 30.0;
    bool hasAudio = false;
    bool valid = false;
};

struct FrameData {
    int w = 0, h = 0;
    double time = 0;
    uint64_t gen = 0;
    std::vector<uint32_t> px;
};

struct StripData {
    int tw = 0, th = 0, count = 0;
    std::vector<uint32_t> px;
};

struct WaveData {
    std::vector<float> peaks;
};

std::wstring QuoteArg(const std::wstring& s) {
    std::wstring out = L"\"";
    size_t slashes = 0;
    for (wchar_t ch : s) {
        if (ch == L'\\') { ++slashes; continue; }
        out.append(slashes * (ch == L'"' ? 2 : 1), L'\\');
        slashes = 0;
        if (ch == L'"') out += L'\\';
        out += ch;
    }
    out.append(slashes * 2, L'\\');
    return out + L"\"";
}

bool RunCaptureBytes(const std::wstring& exe, const std::vector<std::wstring>& args, std::string& out, DWORD timeoutMs,
                     bool mergeStderr = false) {
    out.clear();
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 256 * 1024)) return false;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul != INVALID_HANDLE_VALUE ? nul : nullptr;
    si.hStdOutput = wr;
    si.hStdError = mergeStderr ? wr : (nul != INVALID_HANDLE_VALUE ? nul : nullptr);
    std::wstring cmd = QuoteArg(exe);
    for (const auto& a : args) cmd += L" " + QuoteArg(a);
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
                             nullptr, nullptr, &si, &pi);
    CloseHandle(wr);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) { CloseHandle(rd); return false; }

    ULONGLONG t0 = GetTickCount64();
    bool ended = false;
    char buf[65536];
    for (;;) {
        if (GetTickCount64() - t0 > timeoutMs) {
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 2000);
            CloseHandle(rd);
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
            return false;
        }
        DWORD avail = 0;
        if (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail) {
            DWORD got = 0;
            if (ReadFile(rd, buf, std::min<DWORD>(avail, sizeof(buf)), &got, nullptr) && got) {
                out.append(buf, got);
                continue;
            }
        }
        if (ended) break;
        ended = WaitForSingleObject(pi.hProcess, 10) == WAIT_OBJECT_0;
    }
    CloseHandle(rd);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return code == 0;
}

double ParseDouble(const std::string& s) {
    double v = 0;
    auto r = std::from_chars(s.data(), s.data() + s.size(), v);
    return r.ec == std::errc() && std::isfinite(v) ? v : 0;
}

double ParseRate(const std::string& s) {
    size_t sl = s.find('/');
    if (sl == std::string::npos) return ParseDouble(s);
    double n = ParseDouble(s.substr(0, sl)), d = ParseDouble(s.substr(sl + 1));
    return d > 0 ? n / d : 0;
}

std::wstring FindFfprobe(const std::wstring& ffmpeg) {
    size_t slash = ffmpeg.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        std::wstring p = ffmpeg.substr(0, slash) + L"\\ffprobe.exe";
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
    }
    wchar_t buf[MAX_PATH]{};
    if (SearchPathW(nullptr, L"ffprobe.exe", nullptr, MAX_PATH, buf, nullptr)) return buf;
    return {};
}

VideoMeta ProbeVideo(const std::wstring& ffmpeg, const std::wstring& file) {
    VideoMeta m;
    std::wstring probe = FindFfprobe(ffmpeg);
    std::string text;
    if (!probe.empty() &&
        RunCaptureBytes(probe, {L"-v", L"error", L"-show_entries", L"stream=codec_type,width,height,duration,avg_frame_rate,r_frame_rate:format=duration",
                                L"-of", L"default", file},
                        text, 15000)) {
        std::istringstream ss(text);
        std::string line, sec, type;
        int sw = 0, sh = 0;
        double sd = 0, fd = 0, avgFps = 0, rFps = 0;
        while (std::getline(ss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line == "[STREAM]") { sec = "s"; type.clear(); sw = sh = 0; sd = 0; avgFps = rFps = 0; continue; }
            if (line == "[FORMAT]") { sec = "f"; continue; }
            if (line == "[/STREAM]") {
                if (type == "video" && !m.w) {
                    m.w = sw; m.h = sh;
                    if (sd > 0) m.duration = sd;
                    double f = (avgFps >= 1.0 && avgFps <= 240.0) ? avgFps : (rFps >= 1.0 && rFps <= 240.0 ? rFps : 30.0);
                    m.fps = f;
                } else if (type == "audio") {
                    m.hasAudio = true;
                }
                continue;
            }
            size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string k = line.substr(0, eq), v = line.substr(eq + 1);
            if (sec == "s") {
                if (k == "codec_type") type = v;
                else if (k == "width") sw = (int)ParseDouble(v);
                else if (k == "height") sh = (int)ParseDouble(v);
                else if (k == "duration") sd = ParseDouble(v);
                else if (k == "avg_frame_rate") avgFps = ParseRate(v);
                else if (k == "r_frame_rate") rFps = ParseRate(v);
            } else if (sec == "f" && k == "duration") fd = ParseDouble(v);
        }
        if (m.duration <= 0) m.duration = fd;
        m.valid = m.w > 0 && m.h > 0 && m.duration > 0;
        if (m.valid) return m;
    }
    RunCaptureBytes(ffmpeg, {L"-hide_banner", L"-i", file}, text, 15000, true);
    std::smatch sm;
    if (std::regex_search(text, sm, std::regex("Duration: ([0-9]+):([0-9]+):([0-9.]+)")))
        m.duration = ParseDouble(sm[1]) * 3600 + ParseDouble(sm[2]) * 60 + ParseDouble(sm[3]);
    if (text.find("Audio:") != std::string::npos) m.hasAudio = true;
    if (std::regex_search(text, sm, std::regex("Video:.*? ([1-9][0-9]{1,4})x([1-9][0-9]{1,4})"))) {
        m.w = (int)ParseDouble(sm[1]);
        m.h = (int)ParseDouble(sm[2]);
    }
    if (std::regex_search(text, sm, std::regex("([0-9]+(?:\\.[0-9]+)?) fps"))) {
        double f = ParseDouble(sm[1]);
        if (f >= 1.0 && f <= 240.0) m.fps = f;
    }
    m.valid = m.w > 0 && m.h > 0 && m.duration > 0;
    return m;
}

std::wstring FmtSec(double sec) {
    if (sec < 0) sec = 0;
    int totalTenths = (int)std::lround(sec * 10.0);
    int mins = totalTenths / 600;
    int secs = (totalTenths / 10) % 60;
    int tenths = totalTenths % 10;
    wchar_t b[32];
    swprintf_s(b, L"%02d:%02d.%d", mins, secs, tenths);
    return b;
}

std::wstring FmtSecArg(double sec) {
    wchar_t b[32];
    swprintf_s(b, L"%.3f", std::max(0.0, sec));
    return b;
}

std::wstring RotateFilter(int deg) {
    if (deg == 90) return L"transpose=1";
    if (deg == 180) return L"transpose=1,transpose=1";
    if (deg == 270) return L"transpose=2";
    return L"";
}

bool DecodeFrameAt(const std::wstring& ffmpeg, const std::wstring& file, double t, int targetW, int targetH, int rotateDeg, FrameData& out) {
    if (targetW < 2 || targetH < 2) return false;
    std::string raw;
    std::wstring vf;
    std::wstring rot = RotateFilter(rotateDeg);
    if (!rot.empty()) vf += rot + L",";
    vf += L"scale=" + std::to_wstring(targetW) + L":" + std::to_wstring(targetH) + L":flags=fast_bilinear";
    if (!RunCaptureBytes(ffmpeg, {L"-hide_banner", L"-loglevel", L"error", L"-ss", FmtSecArg(t), L"-i", file,
                                  L"-frames:v", L"1", L"-vf", vf, L"-f", L"rawvideo", L"-pix_fmt", L"bgra", L"pipe:1"},
                         raw, 10000))
        return false;
    size_t need = (size_t)targetW * targetH * 4;
    if (raw.size() < need) return false;
    out.w = targetW;
    out.h = targetH;
    out.time = t;
    out.px.resize((size_t)targetW * targetH);
    memcpy(out.px.data(), raw.data(), need);
    for (uint32_t& p : out.px) p |= 0xFF000000u;
    return true;
}

bool DecodeStrip(const std::wstring& ffmpeg, const std::wstring& file, double duration, int tw, int th, int count, StripData& out) {
    if (duration <= 0 || tw < 4 || th < 4 || count < 1) return false;
    double fps = (double)count / std::max(0.1, duration);
    wchar_t vf[160];
    swprintf_s(vf, L"fps=%.6f,scale=%d:%d:flags=fast_bilinear", fps, tw, th);
    std::string raw;
    if (!RunCaptureBytes(ffmpeg, {L"-hide_banner", L"-loglevel", L"error", L"-i", file, L"-vf", vf,
                                  L"-frames:v", std::to_wstring(count), L"-f", L"rawvideo", L"-pix_fmt", L"bgra", L"pipe:1"},
                         raw, 20000))
        return false;
    size_t frameBytes = (size_t)tw * th * 4;
    int got = (int)(raw.size() / frameBytes);
    if (got <= 0) return false;
    out.tw = tw;
    out.th = th;
    out.count = got;
    out.px.resize((size_t)tw * th * got);
    memcpy(out.px.data(), raw.data(), (size_t)got * frameBytes);
    for (uint32_t& p : out.px) p |= 0xFF000000u;
    return true;
}

bool DecodeWaveform(const std::wstring& ffmpeg, const std::wstring& file, int bins, std::vector<float>& outPeaks) {
    outPeaks.clear();
    if (bins < 8) return false;
    std::string raw;
    if (!RunCaptureBytes(ffmpeg, {L"-hide_banner", L"-loglevel", L"error", L"-i", file,
                                  L"-vn", L"-ac", L"1", L"-ar", L"4000", L"-f", L"s16le", L"pipe:1"},
                         raw, 15000))
        return false;
    size_t samples = raw.size() / 2;
    if (samples < 16) return false;
    const auto* pcm = (const int16_t*)raw.data();
    outPeaks.assign((size_t)bins, 0.0f);
    float maxPeak = 1e-4f;
    for (int i = 0; i < bins; ++i) {
        size_t s0 = (size_t)((uint64_t)i * samples / (uint64_t)bins);
        size_t s1 = std::max(s0 + 1, (size_t)((uint64_t)(i + 1) * samples / (uint64_t)bins));
        s1 = std::min(s1, samples);
        int peak = 0;
        for (size_t s = s0; s < s1; ++s) {
            int v = pcm[s] == -32768 ? 32767 : std::abs((int)pcm[s]);
            if (v > peak) peak = v;
        }
        float norm = (float)peak / 32767.0f;
        outPeaks[i] = norm;
        if (norm > maxPeak) maxPeak = norm;
    }
    if (maxPeak > 0.05f) {
        for (float& v : outPeaks) v = std::clamp(v / maxPeak, 0.0f, 1.0f);
    }
    return true;
}

std::wstring MakeEditCopyPath(const std::wstring& src, const wchar_t* ext = L".mp4") {
    size_t slash = src.find_last_of(L"\\/"), dot = src.find_last_of(L'.');
    size_t end = dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash) ? dot : src.size();
    std::wstring stem = src.substr(0, end) + L"_edit";
    for (int i = 0; i < 10000; ++i) {
        std::wstring cand = stem + (i ? L" (" + std::to_wstring(i) + L")" : L"") + ext;
        if (GetFileAttributesW(cand.c_str()) == INVALID_FILE_ATTRIBUTES) return cand;
    }
    return {};
}

enum BtnId {
    B_None = 0,
    B_Play,
    B_Mute,
    B_SetIn,
    B_SetOut,
    B_Snapshot,
    B_OpenPlayer,
    B_Speed,
    B_Rotate,
    B_Aspect,
    B_ResetCrop,
    B_Preset,
    B_SaveCopy,
    B_Replace,
};

enum DragKind {
    D_None = 0,
    D_Playhead,
    D_TrimIn,
    D_TrimOut,
    D_CropL,
    D_CropR,
    D_CropT,
    D_CropB,
    D_CropTL,
    D_CropTR,
    D_CropBL,
    D_CropBR,
    D_CropMove,
};

struct ExportResult {
    bool ok = false;
    bool replaced = false;
    double elapsedMs = 0;
    std::wstring outPath;
    std::wstring error;
};

struct VideoEditor {
    HWND hwnd = nullptr;
    UINT dpi = 96;
    HFONT font = nullptr, bold = nullptr;
    std::wstring path, ffmpeg;
    VideoMeta meta;

    // Edit state
    double trimIn = 0.0, trimOut = 0.0, playhead = 0.0;
    bool muteAudio = false;
    int speedIdx = 2;             // 1.0x
    int rotateDeg = 0;            // 0, 90, 180, 270
    int aspectPreset = A_Free;    // Free, 16:9, 9:16, 1:1
    int exportPreset = P_Auto;    // Auto, <=8MB, <=25MB, GIF
    double cropL = 0.0, cropT = 0.0, cropR = 1.0, cropB = 1.0;

    // Preview, filmstrip & waveform
    HBITMAP frameBmp = nullptr;
    int fw = 0, fh = 0;
    HBITMAP stripBmp = nullptr;
    int sw = 0, sh = 0, sCount = 0;
    std::vector<float> waveform;

    // Live playback state
    bool playing = false;
    std::shared_ptr<std::atomic_bool> playStop;
    std::atomic_uint64_t playGen{0};

    // Async state
    std::atomic_uint64_t seekGen{0};
    std::shared_ptr<std::atomic_bool> alive = std::make_shared<std::atomic_bool>(true);
    bool seeking = false, hasPendingSeek = false, exporting = false;
    double pendingSeekTime = 0.0;
    std::wstring status;

    // UI interaction
    int hoverBtn = B_None;
    DragKind drag = D_None;
    POINT dragStart{};
    double dragL = 0, dragT = 0, dragR = 1, dragB = 1;

    int S(int v) const { return MulDiv(v, (int)dpi, 96); }
    int RotatedW() const { return (rotateDeg == 90 || rotateDeg == 270) ? meta.h : meta.w; }
    int RotatedH() const { return (rotateDeg == 90 || rotateDeg == 270) ? meta.w : meta.h; }
    double Speed() const { return kSpeeds[std::clamp(speedIdx, 0, (int)std::size(kSpeeds) - 1)]; }

    bool HasCrop() const { return cropL > 0.002 || cropT > 0.002 || cropR < 0.998 || cropB < 0.998; }
    bool HasTrim() const { return meta.valid && (trimIn > 0.02 || trimOut < meta.duration - 0.02); }
    bool NeedsReencode() const {
        return HasCrop() || rotateDeg != 0 || speedIdx != 2 || exportPreset != P_Auto;
    }

    void CropPixels(int& x, int& y, int& w, int& h) const {
        int rw = RotatedW(), rh = RotatedH();
        if (!meta.valid || rw <= 0 || rh <= 0) { x = y = w = h = 0; return; }
        x = std::clamp((int)std::lround(cropL * rw) & ~1, 0, std::max(0, rw - 16));
        y = std::clamp((int)std::lround(cropT * rh) & ~1, 0, std::max(0, rh - 16));
        int rx = std::clamp((int)std::lround(cropR * rw) & ~1, x + 16, rw);
        int by = std::clamp((int)std::lround(cropB * rh) & ~1, y + 16, rh);
        w = std::max(16, (rx - x) & ~1);
        h = std::max(16, (by - y) & ~1);
        if (x + w > rw) x = std::max(0, (rw - w) & ~1);
        if (y + h > rh) y = std::max(0, (rh - h) & ~1);
    }

    void ApplyAspectPreset(int preset) {
        aspectPreset = preset;
        if (preset == A_Free || !meta.valid) return;
        double targetRatio = preset == A_16_9 ? (16.0 / 9.0) : preset == A_9_16 ? (9.0 / 16.0) : 1.0;
        double rw = (double)RotatedW(), rh = (double)RotatedH();
        if (rw <= 0 || rh <= 0) return;
        double curRatio = rw / rh;
        double wNorm = 1.0, hNorm = 1.0;
        if (curRatio > targetRatio) {
            wNorm = targetRatio / curRatio;
        } else {
            hNorm = curRatio / targetRatio;
        }
        cropL = (1.0 - wNorm) * 0.5;
        cropR = cropL + wNorm;
        cropT = (1.0 - hNorm) * 0.5;
        cropB = cropT + hNorm;
    }

    // Layout rects (2-row sleek top bar + preview + timeline with waveform)
    RECT TopBarRect() const { RECT rc; GetClientRect(hwnd, &rc); return {0, 0, rc.right, S(78)}; }
    RECT BottomBarRect() const { RECT rc; GetClientRect(hwnd, &rc); return {0, rc.bottom - S(116), rc.right, rc.bottom}; }
    RECT TimelineRect() const {
        RECT b = BottomBarRect();
        return {S(18), b.top + S(28), b.right - S(18), b.top + S(86)};
    }
    RECT VideoAreaRect() const {
        RECT rc;
        GetClientRect(hwnd, &rc);
        return {S(16), TopBarRect().bottom + S(10), rc.right - S(16), BottomBarRect().top - S(10)};
    }
    RECT VideoRect() const {
        RECT a = VideoAreaRect();
        int aw = std::max(1, (int)(a.right - a.left)), ah = std::max(1, (int)(a.bottom - a.top));
        int vw = meta.valid ? std::max(1, RotatedW()) : 16;
        int vh = meta.valid ? std::max(1, RotatedH()) : 9;
        double k = std::min((double)aw / vw, (double)ah / vh);
        int dw = std::max(1, (int)(vw * k)), dh = std::max(1, (int)(vh * k));
        int x = a.left + (aw - dw) / 2, y = a.top + (ah - dh) / 2;
        return {x, y, x + dw, y + dh};
    }
    RECT CropScreenRect() const {
        RECT v = VideoRect();
        int vw = v.right - v.left, vh = v.bottom - v.top;
        return {v.left + (int)std::lround(cropL * vw), v.top + (int)std::lround(cropT * vh),
                v.left + (int)std::lround(cropR * vw), v.top + (int)std::lround(cropB * vh)};
    }

    struct Button { int id; RECT r; std::wstring text; COLORREF bg; bool enabled; };
    std::vector<Button> Buttons() const {
        RECT top = TopBarRect();
        int y1 = S(7), y2 = S(42), h = S(28), gap = S(7);
        std::vector<Button> v;

        // Row 1: Transport & primary actions
        int x = S(14);
        auto add1 = [&](int id, std::wstring txt, int w, COLORREF bg, bool en = true) {
            v.push_back({id, {x, y1, x + S(w), y1 + h}, std::move(txt), bg, en});
            x += S(w) + gap;
        };
        add1(B_Play, playing ? Tr(L"⏸ Пауза", L"⏸ Pause") : Tr(L"▶ Играть", L"▶ Play"),
             92, playing ? kAmber : kAccent, meta.valid && !exporting);
        if (meta.hasAudio) {
            add1(B_Mute, muteAudio ? Tr(L"🔇 Без звука", L"🔇 Muted") : Tr(L"🔊 Звук", L"🔊 Audio"),
                 104, muteAudio ? kAmber : kGreen, !exporting);
        } else {
            add1(B_Mute, Tr(L"Нет аудио", L"No audio"), 88, kBtn, false);
        }
        add1(B_SetIn, Tr(L"[ Начало (I)", L"[ In (I)"), 96, kBtn, meta.valid && !exporting);
        add1(B_SetOut, Tr(L"Конец ] (O)", L"Out ] (O)"), 96, kBtn, meta.valid && !exporting);
        add1(B_Snapshot, Tr(L"📷 Кадр (F)", L"📷 Frame (F)"), 96, kBtn, meta.valid && !exporting);
        add1(B_OpenPlayer, Tr(L"Плеер", L"Player"), 68, kBtn, !exporting);

        int rx = top.right - S(14);
        auto addR1 = [&](int id, std::wstring txt, int w, COLORREF bg, bool en = true) {
            v.push_back({id, {rx - S(w), y1, rx, y1 + h}, std::move(txt), bg, en});
            rx -= S(w) + gap;
        };
        std::wstring saveTxt = exporting ? Tr(L"Экспорт...", L"Exporting...")
            : exportPreset == P_Gif ? Tr(L"Сохранить GIF", L"Save GIF")
            : Tr(L"Сохранить копию", L"Save copy");
        addR1(B_SaveCopy, saveTxt, 144, kAccent, meta.valid && !exporting);
        addR1(B_Replace, Tr(L"Заменить", L"Replace"), 88, kBtn, meta.valid && !exporting && exportPreset != P_Gif);

        // Row 2: Transform & compression presets
        int x2 = S(14);
        auto add2 = [&](int id, std::wstring txt, int w, COLORREF bg, bool en = true) {
            v.push_back({id, {x2, y2, x2 + S(w), y2 + h}, std::move(txt), bg, en});
            x2 += S(w) + gap;
        };
        wchar_t spdBuf[32];
        swprintf_s(spdBuf, L"%s %.2gx", Tr(L"Скорость:", L"Speed:"), Speed());
        add2(B_Speed, spdBuf, 118, speedIdx != 2 ? kPurple : kBtn, meta.valid && !exporting);

        wchar_t rotBuf[32];
        swprintf_s(rotBuf, L"↻ %d° (R)", rotateDeg);
        add2(B_Rotate, rotBuf, 92, rotateDeg != 0 ? kPurple : kBtn, meta.valid && !exporting);

        const wchar_t* aspNames[] = {
            Tr(L"Кроп: Своб.", L"Crop: Free"), L"Кроп: 16:9", L"Кроп: 9:16", L"Кроп: 1:1"
        };
        add2(B_Aspect, aspNames[aspectPreset], 106, aspectPreset != A_Free ? kPurple : kBtn, meta.valid && !exporting);
        add2(B_ResetCrop, Tr(L"Сброс (C)", L"Reset (C)"), 86, kBtn, HasCrop() && !exporting);

        const wchar_t* preNames[] = {
            Tr(L"Формат: Авто MP4", L"Mode: Auto MP4"),
            Tr(L"Размер: ≤ 8 МБ", L"Target: ≤ 8 MB"),
            Tr(L"Размер: ≤ 25 МБ", L"Target: ≤ 25 MB"),
            Tr(L"Формат: GIF 15fps", L"Mode: GIF 15fps"),
        };
        add2(B_Preset, preNames[exportPreset], 144, exportPreset != P_Auto ? kGreen : kBtn, meta.valid && !exporting);

        return v;
    }

    int TimeToX(double t) const {
        RECT tl = TimelineRect();
        if (!meta.valid || meta.duration <= 0) return tl.left;
        double f = std::clamp(t / meta.duration, 0.0, 1.0);
        return tl.left + (int)std::lround(f * (tl.right - tl.left));
    }
    double XToTime(int x) const {
        RECT tl = TimelineRect();
        if (!meta.valid || tl.right <= tl.left) return 0;
        double f = std::clamp((double)(x - tl.left) / (tl.right - tl.left), 0.0, 1.0);
        return f * meta.duration;
    }

    void StopPlayback() {
        if (playStop) playStop->store(true, std::memory_order_relaxed);
        playStop.reset();
        if (playing) {
            playing = false;
            ++playGen;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }

    void StartPlayback() {
        if (!meta.valid || exporting) return;
        StopPlayback();
        if (playhead < trimIn || playhead >= trimOut - 0.05) playhead = trimIn;
        playing = true;
        uint64_t gen = ++playGen;
        auto stopFlag = std::make_shared<std::atomic_bool>(false);
        playStop = stopFlag;

        RECT v = VideoRect();
        int rw = std::max(2, RotatedW()), rh = std::max(2, RotatedH());
        int maxW = std::clamp<int>(v.right - v.left, 160, 960);
        int maxH = std::clamp<int>(v.bottom - v.top, 90, 540);
        double k = std::min({1.0, (double)maxW / rw, (double)maxH / rh});
        int tw = std::max(2, ((int)std::lround(rw * k)) & ~1);
        int th = std::max(2, ((int)std::lround(rh * k)) & ~1);

        double startT = playhead, tIn = trimIn, tOut = trimOut, spd = Speed();
        int rot = rotateDeg;
        HWND h = hwnd;
        std::wstring ff = ffmpeg, p = path;
        auto aliveFlag = alive;

        std::thread([aliveFlag, stopFlag, h, ff, p, tw, th, rot, startT, tIn, tOut, spd, gen] {
            constexpr double kPlayFps = 24.0;
            const size_t frameBytes = (size_t)tw * th * 4;
            double curStart = startT;

            while (!stopFlag->load(std::memory_order_relaxed) && aliveFlag->load(std::memory_order_relaxed)) {
                double segDur = std::max(0.1, tOut - curStart);
                std::wstring vf;
                std::wstring rf = RotateFilter(rot);
                if (!rf.empty()) vf += rf + L",";
                vf += L"fps=24,scale=" + std::to_wstring(tw) + L":" + std::to_wstring(th) + L":flags=fast_bilinear";

                SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
                HANDLE rd = nullptr, wr = nullptr;
                if (!CreatePipe(&rd, &wr, &sa, 1024 * 1024)) break;
                SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
                HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
                STARTUPINFOW si{sizeof(si)};
                si.dwFlags = STARTF_USESTDHANDLES;
                si.hStdInput = nul != INVALID_HANDLE_VALUE ? nul : nullptr;
                si.hStdOutput = wr;
                si.hStdError = nul != INVALID_HANDLE_VALUE ? nul : nullptr;

                std::vector<std::wstring> args = {
                    L"-hide_banner", L"-loglevel", L"error",
                    L"-ss", FmtSecArg(curStart), L"-t", FmtSecArg(segDur),
                    L"-i", p, L"-vf", vf,
                    L"-f", L"rawvideo", L"-pix_fmt", L"bgra", L"pipe:1"
                };
                std::wstring cmd = QuoteArg(ff);
                for (const auto& a : args) cmd += L" " + QuoteArg(a);
                PROCESS_INFORMATION pi{};
                BOOL ok = CreateProcessW(ff.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                                         CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, nullptr, &si, &pi);
                CloseHandle(wr);
                if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
                if (!ok) { CloseHandle(rd); break; }

                LARGE_INTEGER fq{}, q0{};
                QueryPerformanceFrequency(&fq);
                QueryPerformanceCounter(&q0);
                std::vector<uint8_t> buf(frameBytes);
                int frameIdx = 0;

                while (!stopFlag->load(std::memory_order_relaxed) && aliveFlag->load(std::memory_order_relaxed)) {
                    size_t gotTotal = 0;
                    while (gotTotal < frameBytes && !stopFlag->load(std::memory_order_relaxed)) {
                        DWORD got = 0;
                        if (!ReadFile(rd, buf.data() + gotTotal, (DWORD)(frameBytes - gotTotal), &got, nullptr) || got == 0) {
                            gotTotal = 0;
                            break;
                        }
                        gotTotal += got;
                    }
                    if (gotTotal < frameBytes) break;

                    double mediaTime = std::min(tOut, curStart + frameIdx / kPlayFps);
                    double targetWall = (frameIdx / kPlayFps) / spd;
                    LARGE_INTEGER qNow{};
                    QueryPerformanceCounter(&qNow);
                    double elapsed = (double)(qNow.QuadPart - q0.QuadPart) / (double)fq.QuadPart;
                    if (targetWall > elapsed + 0.002) {
                        DWORD ms = (DWORD)std::min(200.0, (targetWall - elapsed) * 1000.0);
                        if (ms > 0) Sleep(ms);
                    }
                    if (stopFlag->load(std::memory_order_relaxed) || !aliveFlag->load(std::memory_order_relaxed)) break;

                    auto* fd = new FrameData;
                    fd->w = tw;
                    fd->h = th;
                    fd->time = mediaTime;
                    fd->gen = gen;
                    fd->px.resize((size_t)tw * th);
                    memcpy(fd->px.data(), buf.data(), frameBytes);
                    for (uint32_t& px : fd->px) px |= 0xFF000000u;
                    if (!IsWindow(h) || !PostMessageW(h, WM_VE_PLAYFRAME, 0, (LPARAM)fd)) {
                        delete fd;
                        break;
                    }
                    ++frameIdx;
                }
                TerminateProcess(pi.hProcess, 0);
                WaitForSingleObject(pi.hProcess, 500);
                CloseHandle(rd);
                CloseHandle(pi.hProcess);
                CloseHandle(pi.hThread);

                // Loop smoothly back to trimIn!
                curStart = tIn;
                if (frameIdx == 0) break;
            }
            if (aliveFlag->load(std::memory_order_relaxed) && IsWindow(h)) {
                PostMessageW(h, WM_VE_PLAYSTOP, (WPARAM)gen, 0);
            }
        }).detach();
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void RequestSeek(double t, bool immediate = false) {
        if (!meta.valid) return;
        StopPlayback();
        playhead = std::clamp(t, 0.0, meta.duration);
        InvalidateRect(hwnd, nullptr, FALSE);
        if (immediate) {
            KillTimer(hwnd, kTimerSeek);
            LaunchSeek();
        } else {
            SetTimer(hwnd, kTimerSeek, 45, nullptr);
        }
    }

    void LaunchSeek() {
        if (!meta.valid) return;
        if (seeking) {
            hasPendingSeek = true;
            pendingSeekTime = playhead;
            return;
        }
        seeking = true;
        hasPendingSeek = false;
        uint64_t gen = ++seekGen;
        double t = playhead;
        RECT v = VideoRect();
        int rw = std::max(2, RotatedW()), rh = std::max(2, RotatedH());
        int maxW = std::clamp<int>(v.right - v.left, 160, 1280);
        int maxH = std::clamp<int>(v.bottom - v.top, 90, 720);
        double k = std::min({1.0, (double)maxW / rw, (double)maxH / rh});
        int tw = std::max(2, ((int)std::lround(rw * k)) & ~1);
        int th = std::max(2, ((int)std::lround(rh * k)) & ~1);
        int rot = rotateDeg;
        HWND h = hwnd;
        std::wstring ff = ffmpeg, p = path;
        auto aliveFlag = alive;
        std::thread([aliveFlag, h, ff, p, t, tw, th, rot, gen] {
            auto* f = new FrameData;
            f->gen = gen;
            DecodeFrameAt(ff, p, t, tw, th, rot, *f);
            if (aliveFlag->load() && IsWindow(h)) {
                if (!PostMessageW(h, WM_VE_FRAME, 0, (LPARAM)f)) delete f;
            } else {
                delete f;
            }
        }).detach();
    }

    void CopyCurrentFrame() {
        if (!meta.valid || exporting) return;
        StopPlayback();
        status = Tr(L"Копирую кадр в полном качестве...", L"Copying full-res frame...");
        InvalidateRect(hwnd, nullptr, FALSE);
        double t = playhead;
        int rot = rotateDeg;
        int cx = 0, cy = 0, cw = RotatedW(), ch = RotatedH();
        bool doCrop = HasCrop();
        if (doCrop) CropPixels(cx, cy, cw, ch);
        int rw = RotatedW(), rh = RotatedH();
        HWND h = hwnd;
        std::wstring ff = ffmpeg, p = path;
        auto aliveFlag = alive;
        std::thread([aliveFlag, h, ff, p, t, rot, doCrop, cx, cy, cw, ch, rw, rh] {
            std::wstring vf;
            std::wstring rf = RotateFilter(rot);
            if (!rf.empty()) vf += rf + L",";
            int outW = doCrop ? cw : rw;
            int outH = doCrop ? ch : rh;
            if (doCrop) {
                vf += L"crop=" + std::to_wstring(cw) + L":" + std::to_wstring(ch) + L":" +
                      std::to_wstring(cx) + L":" + std::to_wstring(cy);
            } else {
                vf += L"null";
            }
            std::string raw;
            bool ok = RunCaptureBytes(ff, {L"-hide_banner", L"-loglevel", L"error", L"-ss", FmtSecArg(t), L"-i", p,
                                           L"-frames:v", L"1", L"-vf", vf, L"-f", L"rawvideo", L"-pix_fmt", L"bgra", L"pipe:1"},
                                      raw, 10000);
            auto* img = new Image;
            if (ok && raw.size() >= (size_t)outW * outH * 4) {
                img->w = outW;
                img->h = outH;
                img->alpha = false;
                img->px.resize((size_t)outW * outH);
                memcpy(img->px.data(), raw.data(), (size_t)outW * outH * 4);
                for (uint32_t& px : img->px) px |= 0xFF000000u;
            }
            if (aliveFlag->load() && IsWindow(h)) {
                if (!PostMessageW(h, WM_VE_SNAPSHOT, 0, (LPARAM)img)) delete img;
            } else {
                delete img;
            }
        }).detach();
    }

    void StartExport(bool replaceOriginal) {
        if (!meta.valid || exporting) return;
        StopPlayback();
        exporting = true;
        bool needCrop = HasCrop();
        bool needTrim = HasTrim();
        int preset = exportPreset;
        if (preset == P_Gif) replaceOriginal = false;
        double spd = Speed();
        int rot = rotateDeg;
        bool streamCopy = !NeedsReencode();

        status = preset == P_Gif
            ? Tr(L"Экспорт анимированного GIF (палитра)...", L"Exporting animated GIF (palette)...")
            : streamCopy
                ? Tr(L"Мгновенный экспорт без перекодирования...", L"Instant lossless stream copy...")
                : Tr(L"Экспорт видео (NVENC / x264)...", L"Exporting video (NVENC / x264)...");
        InvalidateRect(hwnd, nullptr, FALSE);

        int cx = 0, cy = 0, cw = RotatedW(), ch = RotatedH();
        CropPixels(cx, cy, cw, ch);
        double tIn = trimIn, tOut = trimOut;
        bool mute = muteAudio && meta.hasAudio;
        bool hasAudio = meta.hasAudio;
        std::wstring src = path, ff = ffmpeg;
        HWND h = hwnd;
        auto aliveFlag = alive;
        ++g_exportJobs;

        std::thread([aliveFlag, h, src, ff, replaceOriginal, needCrop, needTrim, streamCopy, preset, spd, rot, cx, cy, cw, ch, tIn, tOut, mute, hasAudio] {
            LARGE_INTEGER fq{}, q0{}, q1{};
            QueryPerformanceFrequency(&fq);
            QueryPerformanceCounter(&q0);
            auto* res = new ExportResult;
            res->replaced = replaceOriginal;

            const wchar_t* ext = PathFindExtensionW(src.c_str());
            std::wstring outExt = preset == P_Gif ? L".gif" : ((ext && *ext) ? ext : L".mp4");
            bool isMp4Family = _wcsicmp(outExt.c_str(), L".mp4") == 0 || _wcsicmp(outExt.c_str(), L".mov") == 0 ||
                               _wcsicmp(outExt.c_str(), L".m4v") == 0;
            std::wstring target = replaceOriginal
                ? (src + L".ve_tmp" + outExt)
                : MakeEditCopyPath(src, preset == P_Gif ? L".gif" : L".mp4");
            if (!replaceOriginal && preset != P_Gif) isMp4Family = true;

            if (target.empty()) {
                res->error = Tr(L"Не удалось выбрать имя выходного файла.", L"Could not choose output filename.");
            } else {
                DeleteFileW(target.c_str());
                auto buildBase = [&]() {
                    std::vector<std::wstring> a = {L"-hide_banner", L"-loglevel", L"error", L"-y"};
                    if (needTrim) {
                        a.push_back(L"-ss"); a.push_back(FmtSecArg(tIn));
                        a.push_back(L"-to"); a.push_back(FmtSecArg(tOut));
                    }
                    a.push_back(L"-i"); a.push_back(src);
                    return a;
                };

                bool ok = false;
                std::string errOut;

                if (preset == P_Gif) {
                    std::wstring chain;
                    std::wstring rf = RotateFilter(rot);
                    if (!rf.empty()) chain += rf + L",";
                    if (needCrop) chain += L"crop=" + std::to_wstring(cw) + L":" + std::to_wstring(ch) + L":" +
                                           std::to_wstring(cx) + L":" + std::to_wstring(cy) + L",";
                    if (std::abs(spd - 1.0) > 0.01) {
                        wchar_t sp[48];
                        swprintf_s(sp, L"setpts=PTS/%.4f,", spd);
                        chain += sp;
                    }
                    chain += L"fps=15,scale='min(720,iw)':-1:flags=lanczos,split[s0][s1];[s0]palettegen=stats_mode=diff[p];[s1][p]paletteuse=dither=bayer:bayer_scale=5";
                    auto a = buildBase();
                    a.push_back(L"-vf"); a.push_back(chain);
                    a.push_back(L"-loop"); a.push_back(L"0");
                    a.push_back(target);
                    ok = RunCaptureBytes(ff, a, errOut, 300000, true);
                } else if (streamCopy) {
                    auto a = buildBase();
                    a.push_back(L"-map"); a.push_back(L"0:v:0");
                    if (mute) {
                        a.push_back(L"-an");
                    } else {
                        a.push_back(L"-map"); a.push_back(L"0:a?");
                        a.push_back(L"-c:a"); a.push_back(L"copy");
                    }
                    a.push_back(L"-c:v"); a.push_back(L"copy");
                    a.push_back(L"-avoid_negative_ts"); a.push_back(L"make_zero");
                    if (isMp4Family) { a.push_back(L"-movflags"); a.push_back(L"+faststart"); }
                    a.push_back(target);
                    ok = RunCaptureBytes(ff, a, errOut, 120000, true);
                } else {
                    std::wstring vf;
                    std::wstring rf = RotateFilter(rot);
                    if (!rf.empty()) vf += rf + L",";
                    if (needCrop) vf += L"crop=" + std::to_wstring(cw) + L":" + std::to_wstring(ch) + L":" +
                                        std::to_wstring(cx) + L":" + std::to_wstring(cy) + L",";
                    if (std::abs(spd - 1.0) > 0.01) {
                        wchar_t sp[48];
                        swprintf_s(sp, L"setpts=PTS/%.4f,", spd);
                        vf += sp;
                    }
                    vf += L"format=yuv420p";

                    int targetKbps = 0;
                    int audioKbps = (hasAudio && !mute) ? 96 : 0;
                    if (preset == P_Discord8 || preset == P_Discord25) {
                        double targetMB = (preset == P_Discord8) ? 7.6 : 24.0;
                        double outDur = std::max(0.5, (tOut - tIn) / spd);
                        double totalKbps = (targetMB * 8192.0) / outDur;
                        targetKbps = std::clamp((int)(totalKbps - audioKbps), 220, 12000);
                    }

                    auto runEnc = [&](const std::vector<std::wstring>& vEnc) {
                        auto a = buildBase();
                        a.push_back(L"-vf"); a.push_back(vf);
                        a.push_back(L"-map"); a.push_back(L"0:v:0");
                        for (const auto& x : vEnc) a.push_back(x);
                        if (mute || !hasAudio) {
                            a.push_back(L"-an");
                        } else if (std::abs(spd - 1.0) > 0.01 || targetKbps > 0) {
                            a.push_back(L"-map"); a.push_back(L"0:a?");
                            if (std::abs(spd - 1.0) > 0.01) {
                                wchar_t af[48];
                                swprintf_s(af, L"atempo=%.4f", spd);
                                a.push_back(L"-af"); a.push_back(af);
                            }
                            a.push_back(L"-c:a"); a.push_back(L"aac");
                            a.push_back(L"-b:a"); a.push_back(targetKbps > 0 ? L"96k" : L"128k");
                        } else {
                            a.push_back(L"-map"); a.push_back(L"0:a?");
                            a.push_back(L"-c:a"); a.push_back(L"copy");
                        }
                        if (isMp4Family) { a.push_back(L"-movflags"); a.push_back(L"+faststart"); }
                        a.push_back(target);
                        return RunCaptureBytes(ff, a, errOut, 300000, true);
                    };

                    if (targetKbps > 0) {
                        std::wstring bv = std::to_wstring(targetKbps) + L"k";
                        std::wstring mr = std::to_wstring((int)(targetKbps * 1.25)) + L"k";
                        std::wstring bs = std::to_wstring(targetKbps * 2) + L"k";
                        ok = runEnc({L"-c:v", L"h264_nvenc", L"-preset", L"p4", L"-rc", L"vbr", L"-b:v", bv, L"-maxrate", mr, L"-bufsize", bs});
                        if (!ok) {
                            DeleteFileW(target.c_str());
                            ok = runEnc({L"-c:v", L"libx264", L"-preset", L"veryfast", L"-b:v", bv, L"-maxrate", mr, L"-bufsize", bs});
                        }
                    } else {
                        ok = runEnc({L"-c:v", L"h264_nvenc", L"-preset", L"p4", L"-rc", L"vbr", L"-cq", L"20", L"-b:v", L"0"});
                        if (!ok) {
                            DeleteFileW(target.c_str());
                            ok = runEnc({L"-c:v", L"libx264", L"-preset", L"veryfast", L"-crf", L"18"});
                        }
                    }
                }

                if (ok && GetFileAttributesW(target.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    if (replaceOriginal) {
                        if (MoveFileExW(target.c_str(), src.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                            res->ok = true;
                            res->outPath = src;
                        } else {
                            DeleteFileW(target.c_str());
                            res->error = Tr(L"Не удалось заменить файл (возможно, он открыт в плеере).",
                                            L"Could not replace file (it may be open in a player).");
                        }
                    } else {
                        res->ok = true;
                        res->outPath = target;
                    }
                } else {
                    DeleteFileW(target.c_str());
                    res->error = Tr(L"FFmpeg не смог сохранить видео.", L"FFmpeg could not save the video.");
                }
            }
            QueryPerformanceCounter(&q1);
            res->elapsedMs = fq.QuadPart ? (q1.QuadPart - q0.QuadPart) * 1000.0 / fq.QuadPart : 0;
            --g_exportJobs;

            if (aliveFlag->load() && IsWindow(h)) {
                if (!PostMessageW(h, WM_VE_EXPORTED, 0, (LPARAM)res)) delete res;
            } else {
                if (res->ok) {
                    std::wstring p = res->outPath;
                    RunOnMain([p] {
                        CopyFileToClipboard(p);
                        MainWindowNotifyCapture(p);
                    });
                }
                delete res;
            }
        }).detach();
    }

    DragKind HitTest(POINT p) const {
        if (!meta.valid) return D_None;
        RECT tl = TimelineRect();
        if (p.y >= tl.top - S(10) && p.y <= tl.bottom + S(10) && p.x >= tl.left - S(12) && p.x <= tl.right + S(12)) {
            int inX = TimeToX(trimIn), outX = TimeToX(trimOut);
            if (std::abs(p.x - inX) <= S(10)) return D_TrimIn;
            if (std::abs(p.x - outX) <= S(10)) return D_TrimOut;
            return D_Playhead;
        }
        RECT cr = CropScreenRect();
        int pad = S(9);
        bool onL = std::abs(p.x - cr.left) <= pad, onR = std::abs(p.x - cr.right) <= pad;
        bool onT = std::abs(p.y - cr.top) <= pad, onB = std::abs(p.y - cr.bottom) <= pad;
        bool inX = p.x >= cr.left - pad && p.x <= cr.right + pad;
        bool inY = p.y >= cr.top - pad && p.y <= cr.bottom + pad;
        if (onL && onT) return D_CropTL;
        if (onR && onT) return D_CropTR;
        if (onL && onB) return D_CropBL;
        if (onR && onB) return D_CropBR;
        if (onL && inY) return D_CropL;
        if (onR && inY) return D_CropR;
        if (onT && inX) return D_CropT;
        if (onB && inX) return D_CropB;
        if (HasCrop() && PtInRect(&cr, p)) return D_CropMove;
        return D_None;
    }

    int HitButton(POINT p) const {
        for (const auto& b : Buttons())
            if (b.enabled && PtInRect(&b.r, p)) return b.id;
        return B_None;
    }

    void FillC(HDC dc, RECT r, COLORREF c) const {
        SetDCBrushColor(dc, c);
        FillRect(dc, &r, (HBRUSH)GetStockObject(DC_BRUSH));
    }

    void FrameC(HDC dc, RECT r, COLORREF c, int t = 1) const {
        FillC(dc, {r.left, r.top, r.right, r.top + t}, c);
        FillC(dc, {r.left, r.bottom - t, r.right, r.bottom}, c);
        FillC(dc, {r.left, r.top, r.left + t, r.bottom}, c);
        FillC(dc, {r.right - t, r.top, r.right, r.bottom}, c);
    }

    void FillAlpha(HDC dc, RECT r, COLORREF c, BYTE alpha) const {
        if (r.right <= r.left || r.bottom <= r.top) return;
        static void* bits = nullptr;
        static HBITMAP px = CreateDib(1, 1, &bits);
        static HDC mem = CreateCompatibleDC(nullptr);
        static HGDIOBJ initSel = px && mem ? SelectObject(mem, px) : nullptr;
        (void)initSel;
        if (!px || !bits || !mem) return;
        *(uint32_t*)bits = 0xFF000000u | (GetRValue(c) << 16) | (GetGValue(c) << 8) | GetBValue(c);
        BLENDFUNCTION bf{AC_SRC_OVER, 0, alpha, 0};
        AlphaBlend(dc, r.left, r.top, r.right - r.left, r.bottom - r.top, mem, 0, 0, 1, 1, bf);
    }

    void Paint(HDC wdc) {
        RECT rc;
        GetClientRect(hwnd, &rc);
        if (rc.right <= 0 || rc.bottom <= 0) return;
        HDC dc = CreateCompatibleDC(wdc);
        HBITMAP bmp = CreateCompatibleBitmap(wdc, rc.right, rc.bottom);
        HGDIOBJ ob = SelectObject(dc, bmp);
        HGDIOBJ of = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        FillC(dc, rc, kBg);

        // 2-row top toolbar
        RECT top = TopBarRect();
        FillC(dc, top, kBar);
        FillC(dc, {0, top.bottom - 1, rc.right, top.bottom}, kBorder);
        for (const auto& b : Buttons()) {
            COLORREF bg = !b.enabled ? RGB(42, 42, 48)
                        : b.id == hoverBtn ? (b.bg == kAccent ? kAccentHover : kBtnHover)
                                           : b.bg;
            SetDCBrushColor(dc, bg);
            SetDCPenColor(dc, b.bg == kAccent ? kAccent : kBorder);
            HGDIOBJ ob2 = SelectObject(dc, GetStockObject(DC_BRUSH));
            HGDIOBJ op2 = SelectObject(dc, GetStockObject(DC_PEN));
            RoundRect(dc, b.r.left, b.r.top, b.r.right, b.r.bottom, S(6), S(6));
            SelectObject(dc, ob2);
            SelectObject(dc, op2);
            SelectObject(dc, (b.bg == kAccent || b.bg == kGreen || b.bg == kPurple) ? bold : font);
            SetTextColor(dc, b.enabled ? kText : kDim);
            RECT tr = b.r;
            DrawTextW(dc, b.text.c_str(), -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        }

        // Video preview
        RECT vr = VideoRect();
        FillC(dc, vr, RGB(12, 12, 15));
        if (frameBmp && fw > 0 && fh > 0) {
            HDC mdc = CreateCompatibleDC(wdc);
            HGDIOBJ old = SelectObject(mdc, frameBmp);
            SetStretchBltMode(dc, HALFTONE);
            SetBrushOrgEx(dc, 0, 0, nullptr);
            StretchBlt(dc, vr.left, vr.top, vr.right - vr.left, vr.bottom - vr.top, mdc, 0, 0, fw, fh, SRCCOPY);
            SelectObject(mdc, old);
            DeleteDC(mdc);
        } else {
            SelectObject(dc, font);
            SetTextColor(dc, kDim);
            DrawTextW(dc, Tr(L"Загрузка кадра...", L"Loading frame..."), -1, &vr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }

        // Interactive crop overlay
        if (meta.valid) {
            RECT cr = CropScreenRect();
            if (HasCrop()) {
                FillAlpha(dc, {vr.left, vr.top, vr.right, cr.top}, RGB(0, 0, 0), 150);
                FillAlpha(dc, {vr.left, cr.bottom, vr.right, vr.bottom}, RGB(0, 0, 0), 150);
                FillAlpha(dc, {vr.left, cr.top, cr.left, cr.bottom}, RGB(0, 0, 0), 150);
                FillAlpha(dc, {cr.right, cr.top, vr.right, cr.bottom}, RGB(0, 0, 0), 150);
            }
            FrameC(dc, cr, HasCrop() ? kAccent : RGB(190, 195, 205), HasCrop() ? 2 : 1);
            int hs = S(6);
            POINT corners[4] = {{cr.left, cr.top}, {cr.right, cr.top}, {cr.left, cr.bottom}, {cr.right, cr.bottom}};
            for (POINT c : corners) {
                RECT hr{c.x - hs, c.y - hs, c.x + hs, c.y + hs};
                FillC(dc, hr, RGB(255, 255, 255));
                FrameC(dc, hr, kAccent, 1);
            }
            int cx, cy, cw, ch;
            CropPixels(cx, cy, cw, ch);
            wchar_t badge[128];
            if (exportPreset == P_Gif) swprintf_s(badge, L" %d × %d  (GIF 15fps) ", cw, ch);
            else if (NeedsReencode()) swprintf_s(badge, L" %d × %d  (%.2gx • NVENC/x264) ", cw, ch, Speed());
            else swprintf_s(badge, L" %d × %d  (stream copy) ", RotatedW(), RotatedH());
            SIZE ts{};
            SelectObject(dc, bold);
            GetTextExtentPoint32W(dc, badge, (int)wcslen(badge), &ts);
            RECT br{cr.left + S(6), cr.top + S(6), cr.left + S(6) + ts.cx + S(6), cr.top + S(6) + ts.cy + S(4)};
            FillAlpha(dc, br, RGB(18, 18, 22), 205);
            SetTextColor(dc, NeedsReencode() ? RGB(120, 200, 255) : RGB(140, 235, 160));
            DrawTextW(dc, badge, -1, &br, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }

        // Bottom timeline bar
        RECT bot = BottomBarRect();
        FillC(dc, bot, kBar);
        FillC(dc, {0, bot.top, rc.right, bot.top + 1}, kBorder);

        RECT tl = TimelineRect();
        FillC(dc, tl, RGB(18, 18, 22));
        if (stripBmp && sw > 0 && sh > 0 && sCount > 0) {
            HDC mdc = CreateCompatibleDC(wdc);
            HGDIOBJ old = SelectObject(mdc, stripBmp);
            SetStretchBltMode(dc, HALFTONE);
            int tlW = tl.right - tl.left, tlH = tl.bottom - tl.top;
            for (int i = 0; i < sCount; ++i) {
                int x0 = tl.left + i * tlW / sCount;
                int x1 = tl.left + (i + 1) * tlW / sCount;
                StretchBlt(dc, x0, tl.top, x1 - x0, tlH, mdc, 0, i * sh, sw, sh, SRCCOPY);
            }
            SelectObject(mdc, old);
            DeleteDC(mdc);
        }

        // Audio waveform overlay along bottom half of timeline!
        if (!waveform.empty() && tl.right > tl.left) {
            int tlW = tl.right - tl.left;
            int tlH = tl.bottom - tl.top;
            int waveMaxH = std::max(8, (int)(tlH * 0.55));
            COLORREF wCol = muteAudio ? RGB(130, 130, 140) : RGB(60, 195, 255);
            BYTE wAlpha = muteAudio ? 85 : 145;
            size_t n = waveform.size();
            for (size_t i = 0; i < n; ++i) {
                int x0 = (int)tl.left + (int)(i * tlW / n);
                int x1 = std::max<int>(x0 + 1, (int)tl.left + (int)((i + 1) * tlW / n) - 1);
                int bh = std::max(2, (int)std::lround(waveform[i] * waveMaxH));
                FillAlpha(dc, {x0, tl.bottom - bh, x1, tl.bottom}, wCol, wAlpha);
            }
        }

        if (meta.valid) {
            int inX = TimeToX(trimIn), outX = TimeToX(trimOut), curX = TimeToX(playhead);
            if (inX > tl.left) FillAlpha(dc, {tl.left, tl.top, inX, tl.bottom}, RGB(0, 0, 0), 175);
            if (outX < tl.right) FillAlpha(dc, {outX, tl.top, tl.right, tl.bottom}, RGB(0, 0, 0), 175);
            FrameC(dc, {inX, tl.top, outX, tl.bottom}, kAccent, 2);
            int hw = S(6);
            FillC(dc, {inX - hw, tl.top - S(2), inX + hw / 2, tl.bottom + S(2)}, kAccent);
            FillC(dc, {outX - hw / 2, tl.top - S(2), outX + hw, tl.bottom + S(2)}, kAccent);
            FillC(dc, {curX - 1, tl.top - S(5), curX + 2, tl.bottom + S(5)}, RGB(255, 255, 255));

            SelectObject(dc, font);
            SetTextColor(dc, kText);
            double selDur = std::max(0.0, trimOut - trimIn);
            double outDur = selDur / Speed();
            std::wstring timeLine = FmtSec(playhead) + L"   |   " + FmtSec(trimIn) + L" — " + FmtSec(trimOut) +
                                    L"  (" + FmtSec(outDur) + L" / " + FmtSec(meta.duration) + L")";
            RECT tInfo{tl.left, bot.top + S(5), tl.right, tl.top - S(3)};
            DrawTextW(dc, timeLine.c_str(), -1, &tInfo, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

            std::wstring modeHint = exportPreset == P_Gif
                ? Tr(L"Анимированный GIF (адаптивная палитра)", L"Animated GIF (adaptive palette)")
                : exportPreset == P_Discord8 ? Tr(L"Сжатие под ≤ 8 МБ (Discord / Telegram)", L"Compress to ≤ 8 MB (Discord / Telegram)")
                : exportPreset == P_Discord25 ? Tr(L"Сжатие под ≤ 25 МБ", L"Compress to ≤ 25 MB")
                : NeedsReencode() ? Tr(L"Быстрый аппаратный экспорт (NVENC / x264)", L"Fast hardware export (NVENC / x264)")
                : Tr(L"⚡ Без перекодирования (мгновенно)", L"⚡ Lossless stream copy (instant)");
            SetTextColor(dc, NeedsReencode() ? RGB(120, 200, 255) : RGB(130, 230, 150));
            DrawTextW(dc, modeHint.c_str(), -1, &tInfo, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        }

        SelectObject(dc, font);
        SetTextColor(dc, kDim);
        RECT sRect{tl.left, tl.bottom + S(5), tl.right, bot.bottom - S(4)};
        std::wstring hint = !status.empty() ? status
            : Tr(L"Space играть/пауза  •  ,/. шаг по кадрам  •  I/O начало/конец  •  R поворот  •  F кадр в буфер  •  Enter сохранить",
                 L"Space play/pause  •  ,/. frame step  •  I/O in/out  •  R rotate  •  F copy frame  •  Enter save");
        DrawTextW(dc, hint.c_str(), -1, &sRect, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

        BitBlt(wdc, 0, 0, rc.right, rc.bottom, dc, 0, 0, SRCCOPY);
        SelectObject(dc, of);
        SelectObject(dc, ob);
        DeleteObject(bmp);
        DeleteDC(dc);
    }

    ~VideoEditor() {
        StopPlayback();
        alive->store(false);
        if (frameBmp) DeleteObject(frameBmp);
        if (stripBmp) DeleteObject(stripBmp);
        if (font) DeleteObject(font);
        if (bold) DeleteObject(bold);
    }
};

LRESULT CALLBACK VideoEditorProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto* ve = (VideoEditor*)GetWindowLongPtrW(h, GWLP_USERDATA);
    if (m == WM_NCCREATE) {
        ve = (VideoEditor*)((CREATESTRUCTW*)l)->lpCreateParams;
        ve->hwnd = h;
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)ve);
        return DefWindowProcW(h, m, w, l);
    }
    if (!ve) return DefWindowProcW(h, m, w, l);
    switch (m) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        ve->Paint(dc);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_SIZE:
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_TIMER:
        if (w == kTimerSeek) {
            KillTimer(h, kTimerSeek);
            ve->LaunchSeek();
        }
        return 0;
    case WM_VE_PROBED: {
        auto* pm = (VideoMeta*)l;
        if (pm) {
            ve->meta = *pm;
            delete pm;
        }
        if (!ve->meta.valid) {
            ve->status = Tr(L"Не удалось прочитать видеофайл.", L"Could not read video file.");
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        ve->trimIn = 0.0;
        ve->trimOut = ve->meta.duration;
        ve->playhead = 0.0;
        ve->waveform.clear();
        ve->RequestSeek(0.0, true);

        double dur = ve->meta.duration;
        int tw = 160;
        int th = std::clamp((int)std::lround(160.0 * ve->meta.h / std::max(1, ve->meta.w)) & ~1, 40, 120);
        std::wstring ff = ve->ffmpeg, p = ve->path;
        auto aliveFlag = ve->alive;
        std::thread([aliveFlag, h, ff, p, dur, tw, th] {
            auto* sd = new StripData;
            if (DecodeStrip(ff, p, dur, tw, th, kStripCount, *sd) && aliveFlag->load() && IsWindow(h)) {
                if (!PostMessageW(h, WM_VE_STRIP, 0, (LPARAM)sd)) delete sd;
            } else {
                delete sd;
            }
        }).detach();

        if (ve->meta.hasAudio) {
            std::thread([aliveFlag, h, ff, p] {
                auto* wd = new WaveData;
                if (DecodeWaveform(ff, p, kWaveBins, wd->peaks) && aliveFlag->load() && IsWindow(h)) {
                    if (!PostMessageW(h, WM_VE_WAVEFORM, 0, (LPARAM)wd)) delete wd;
                } else {
                    delete wd;
                }
            }).detach();
        }
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_VE_FRAME: {
        ve->seeking = false;
        auto* fd = (FrameData*)l;
        if (fd) {
            if (fd->gen == ve->seekGen.load() && fd->w > 0 && fd->h > 0) {
                void* bits = nullptr;
                HBITMAP hb = CreateDib(fd->w, fd->h, &bits);
                if (hb && bits) {
                    memcpy(bits, fd->px.data(), fd->px.size() * 4);
                    if (ve->frameBmp) DeleteObject(ve->frameBmp);
                    ve->frameBmp = hb;
                    ve->fw = fd->w;
                    ve->fh = fd->h;
                    InvalidateRect(h, nullptr, FALSE);
                } else if (hb) {
                    DeleteObject(hb);
                }
            }
            delete fd;
        }
        if (ve->hasPendingSeek) {
            ve->playhead = std::clamp(ve->pendingSeekTime, 0.0, ve->meta.duration);
            ve->LaunchSeek();
        }
        return 0;
    }
    case WM_VE_PLAYFRAME: {
        auto* fd = (FrameData*)l;
        if (fd) {
            if (ve->playing && fd->gen == ve->playGen.load() && fd->w > 0 && fd->h > 0) {
                void* bits = nullptr;
                HBITMAP hb = CreateDib(fd->w, fd->h, &bits);
                if (hb && bits) {
                    memcpy(bits, fd->px.data(), fd->px.size() * 4);
                    if (ve->frameBmp) DeleteObject(ve->frameBmp);
                    ve->frameBmp = hb;
                    ve->fw = fd->w;
                    ve->fh = fd->h;
                    ve->playhead = std::clamp(fd->time, 0.0, ve->meta.duration);
                    InvalidateRect(h, nullptr, FALSE);
                } else if (hb) {
                    DeleteObject(hb);
                }
            }
            delete fd;
        }
        return 0;
    }
    case WM_VE_PLAYSTOP: {
        if ((uint64_t)w == ve->playGen.load() && ve->playing) {
            ve->playing = false;
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    }
    case WM_VE_STRIP: {
        auto* sd = (StripData*)l;
        if (sd) {
            if (sd->tw > 0 && sd->th > 0 && sd->count > 0) {
                void* bits = nullptr;
                HBITMAP hb = CreateDib(sd->tw, sd->th * sd->count, &bits);
                if (hb && bits) {
                    memcpy(bits, sd->px.data(), sd->px.size() * 4);
                    if (ve->stripBmp) DeleteObject(ve->stripBmp);
                    ve->stripBmp = hb;
                    ve->sw = sd->tw;
                    ve->sh = sd->th;
                    ve->sCount = sd->count;
                    InvalidateRect(h, nullptr, FALSE);
                } else if (hb) {
                    DeleteObject(hb);
                }
            }
            delete sd;
        }
        return 0;
    }
    case WM_VE_WAVEFORM: {
        auto* wd = (WaveData*)l;
        if (wd) {
            ve->waveform = std::move(wd->peaks);
            delete wd;
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    }
    case WM_VE_SNAPSHOT: {
        auto* img = (Image*)l;
        if (img) {
            if (!img->empty()) {
                CopyImageToClipboard(*img);
                PlayUiSound(S_Action);
                ve->status = Tr(L"Текущий кадр скопирован в буфер обмена!", L"Current frame copied to clipboard!");
            } else {
                PlayUiSound(S_Error);
                ve->status = Tr(L"Не удалось извлечь кадр.", L"Could not extract frame.");
            }
            delete img;
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    }
    case WM_VE_EXPORTED: {
        auto* res = (ExportResult*)l;
        ve->exporting = false;
        if (res) {
            if (res->ok) {
                wchar_t msg[160];
                swprintf_s(msg, Tr(L"Готово за %.2f с: %s", L"Done in %.2f s: %s"),
                           res->elapsedMs / 1000.0, PathFindFileNameW(res->outPath.c_str()));
                ve->status = msg;
                CopyFileToClipboard(res->outPath);
                PlayUiSound(S_TaskDone);
                MainWindowNotifyCapture(res->outPath);
                ShowToast(nullptr, res->outPath, Tr(L"Видео сохранено", L"Video saved"));
                if (res->replaced) {
                    DeleteFileW((res->outPath + L".cursor.json").c_str());
                    ve->cropL = ve->cropT = 0.0;
                    ve->cropR = ve->cropB = 1.0;
                    ve->muteAudio = false;
                    ve->speedIdx = 2;
                    ve->rotateDeg = 0;
                    ve->aspectPreset = A_Free;
                    std::wstring ff = ve->ffmpeg, p = ve->path;
                    auto aliveFlag = ve->alive;
                    std::thread([aliveFlag, h, ff, p] {
                        auto* pm = new VideoMeta(ProbeVideo(ff, p));
                        if (aliveFlag->load() && IsWindow(h)) {
                            if (!PostMessageW(h, WM_VE_PROBED, 0, (LPARAM)pm)) delete pm;
                        } else {
                            delete pm;
                        }
                    }).detach();
                }
            } else {
                ve->status = res->error;
                PlayUiSound(S_Error);
            }
            delete res;
        }
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_SETCURSOR:
        if (LOWORD(l) == HTCLIENT) {
            POINT p;
            GetCursorPos(&p);
            ScreenToClient(h, &p);
            if (ve->HitButton(p) != B_None) { SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE; }
            DragKind k = ve->drag != D_None ? ve->drag : ve->HitTest(p);
            LPCWSTR cur = IDC_ARROW;
            if (k == D_TrimIn || k == D_TrimOut || k == D_CropL || k == D_CropR) cur = IDC_SIZEWE;
            else if (k == D_CropT || k == D_CropB) cur = IDC_SIZENS;
            else if (k == D_CropTL || k == D_CropBR) cur = IDC_SIZENWSE;
            else if (k == D_CropTR || k == D_CropBL) cur = IDC_SIZENESW;
            else if (k == D_CropMove) cur = IDC_SIZEALL;
            else if (k == D_Playhead) cur = IDC_HAND;
            SetCursor(LoadCursorW(nullptr, cur));
            return TRUE;
        }
        break;
    case WM_MOUSEMOVE: {
        POINT p{(short)LOWORD(l), (short)HIWORD(l)};
        if (ve->drag != D_None) {
            if (ve->drag == D_Playhead) {
                ve->RequestSeek(ve->XToTime(p.x));
            } else if (ve->drag == D_TrimIn) {
                double t = std::clamp(ve->XToTime(p.x), 0.0, std::max(0.0, ve->trimOut - 0.1));
                ve->trimIn = t;
                ve->RequestSeek(t);
            } else if (ve->drag == D_TrimOut) {
                double t = std::clamp(ve->XToTime(p.x), std::min(ve->meta.duration, ve->trimIn + 0.1), ve->meta.duration);
                ve->trimOut = t;
                ve->RequestSeek(t);
            } else {
                ve->aspectPreset = A_Free;
                RECT vr = ve->VideoRect();
                double vw = std::max(1L, vr.right - vr.left), vh = std::max(1L, vr.bottom - vr.top);
                double nx = std::clamp((p.x - vr.left) / vw, 0.0, 1.0);
                double ny = std::clamp((p.y - vr.top) / vh, 0.0, 1.0);
                const double minFrac = 0.05;
                if (ve->drag == D_CropMove) {
                    double dx = (p.x - ve->dragStart.x) / vw, dy = (p.y - ve->dragStart.y) / vh;
                    double cw = ve->dragR - ve->dragL, ch = ve->dragB - ve->dragT;
                    ve->cropL = std::clamp(ve->dragL + dx, 0.0, 1.0 - cw);
                    ve->cropT = std::clamp(ve->dragT + dy, 0.0, 1.0 - ch);
                    ve->cropR = ve->cropL + cw;
                    ve->cropB = ve->cropT + ch;
                } else {
                    if (ve->drag == D_CropL || ve->drag == D_CropTL || ve->drag == D_CropBL) ve->cropL = std::min(nx, ve->cropR - minFrac);
                    if (ve->drag == D_CropR || ve->drag == D_CropTR || ve->drag == D_CropBR) ve->cropR = std::max(nx, ve->cropL + minFrac);
                    if (ve->drag == D_CropT || ve->drag == D_CropTL || ve->drag == D_CropTR) ve->cropT = std::min(ny, ve->cropB - minFrac);
                    if (ve->drag == D_CropB || ve->drag == D_CropBL || ve->drag == D_CropBR) ve->cropB = std::max(ny, ve->cropT + minFrac);
                }
                InvalidateRect(h, nullptr, FALSE);
            }
            return 0;
        }
        int hb = ve->HitButton(p);
        if (hb != ve->hoverBtn) {
            ve->hoverBtn = hb;
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONDOWN: {
        if (ve->exporting) return 0;
        POINT p{(short)LOWORD(l), (short)HIWORD(l)};
        int btn = ve->HitButton(p);
        if (btn != B_None) {
            if (btn == B_Play) { if (ve->playing) ve->StopPlayback(); else ve->StartPlayback(); }
            else if (btn == B_Mute) { ve->muteAudio = !ve->muteAudio; InvalidateRect(h, nullptr, FALSE); }
            else if (btn == B_ResetCrop) { ve->cropL = ve->cropT = 0; ve->cropR = ve->cropB = 1; ve->aspectPreset = A_Free; InvalidateRect(h, nullptr, FALSE); }
            else if (btn == B_SetIn) { ve->trimIn = std::min(ve->playhead, std::max(0.0, ve->trimOut - 0.1)); InvalidateRect(h, nullptr, FALSE); }
            else if (btn == B_SetOut) { ve->trimOut = std::max(ve->playhead, std::min(ve->meta.duration, ve->trimIn + 0.1)); InvalidateRect(h, nullptr, FALSE); }
            else if (btn == B_Snapshot) ve->CopyCurrentFrame();
            else if (btn == B_Speed) {
                bool wasPlaying = ve->playing;
                ve->StopPlayback();
                ve->speedIdx = (ve->speedIdx + 1) % (int)std::size(kSpeeds);
                if (wasPlaying) ve->StartPlayback();
                InvalidateRect(h, nullptr, FALSE);
            } else if (btn == B_Rotate) {
                ve->StopPlayback();
                ve->rotateDeg = (ve->rotateDeg + 90) % 360;
                ve->cropL = ve->cropT = 0; ve->cropR = ve->cropB = 1; ve->aspectPreset = A_Free;
                ve->RequestSeek(ve->playhead, true);
            } else if (btn == B_Aspect) {
                ve->ApplyAspectPreset((ve->aspectPreset + 1) % A_Count);
                InvalidateRect(h, nullptr, FALSE);
            } else if (btn == B_Preset) {
                ve->exportPreset = (ve->exportPreset + 1) % P_Count;
                InvalidateRect(h, nullptr, FALSE);
            } else if (btn == B_OpenPlayer) {
                bool opened = false;
                if (IsProcessElevated()) {
                    std::wstring arg = L"\"" + ve->path + L"\"";
                    opened = (INT_PTR)ShellExecuteW(nullptr, nullptr, L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL) > 32;
                }
                if (!opened) ShellExecuteW(h, L"open", ve->path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            } else if (btn == B_SaveCopy) ve->StartExport(false);
            else if (btn == B_Replace) ve->StartExport(true);
            return 0;
        }
        ve->drag = ve->HitTest(p);
        if (ve->drag != D_None) {
            ve->dragStart = p;
            ve->dragL = ve->cropL; ve->dragT = ve->cropT; ve->dragR = ve->cropR; ve->dragB = ve->cropB;
            SetCapture(h);
            if (ve->drag == D_Playhead) ve->RequestSeek(ve->XToTime(p.x));
        }
        return 0;
    }
    case WM_CAPTURECHANGED:
        if ((HWND)l != h && ve->drag != D_None) ve->drag = D_None;
        return 0;
    case WM_DPICHANGED: {
        ve->dpi = HIWORD(w);
        if (ve->font) DeleteObject(ve->font);
        if (ve->bold) DeleteObject(ve->bold);
        ve->font = CreateFontW(-ve->S(13), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        ve->bold = CreateFontW(-ve->S(13), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        if (l) {
            const RECT* nr = (const RECT*)l;
            SetWindowPos(h, nullptr, nr->left, nr->top, nr->right - nr->left, nr->bottom - nr->top, SWP_NOZORDER | SWP_NOACTIVATE);
        }
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    }
    case WM_LBUTTONUP:
        if (ve->drag != D_None) {
            bool wasSeek = ve->drag == D_Playhead || ve->drag == D_TrimIn || ve->drag == D_TrimOut;
            ve->drag = D_None;
            ReleaseCapture();
            if (wasSeek) ve->RequestSeek(ve->playhead, true);
        }
        return 0;
    case WM_KEYDOWN: {
        bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (w == VK_ESCAPE) { DestroyWindow(h); return 0; }
        if (ve->exporting) return 0;
        if (w == VK_SPACE) { if (ve->playing) ve->StopPlayback(); else ve->StartPlayback(); return 0; }
        if (w == VK_RETURN || (ctrl && w == 'S')) { ve->StartExport(ctrl && shift); return 0; }
        if (w == 'M' && ve->meta.hasAudio) { ve->muteAudio = !ve->muteAudio; InvalidateRect(h, nullptr, FALSE); return 0; }
        if (w == 'I' && ve->meta.valid) { ve->trimIn = std::min(ve->playhead, std::max(0.0, ve->trimOut - 0.1)); InvalidateRect(h, nullptr, FALSE); return 0; }
        if (w == 'O' && ve->meta.valid) { ve->trimOut = std::max(ve->playhead, std::min(ve->meta.duration, ve->trimIn + 0.1)); InvalidateRect(h, nullptr, FALSE); return 0; }
        if (w == 'C') { ve->cropL = ve->cropT = 0; ve->cropR = ve->cropB = 1; ve->aspectPreset = A_Free; InvalidateRect(h, nullptr, FALSE); return 0; }
        if (w == 'R' && ve->meta.valid) {
            ve->StopPlayback();
            ve->rotateDeg = (ve->rotateDeg + 90) % 360;
            ve->cropL = ve->cropT = 0; ve->cropR = ve->cropB = 1; ve->aspectPreset = A_Free;
            ve->RequestSeek(ve->playhead, true);
            return 0;
        }
        if (w == 'F' && ve->meta.valid) { ve->CopyCurrentFrame(); return 0; }
        if (w == VK_OEM_COMMA || w == VK_OEM_PERIOD) {
            double step = 1.0 / std::max(1.0, ve->meta.fps);
            ve->RequestSeek(ve->playhead + (w == VK_OEM_PERIOD ? step : -step), true);
            return 0;
        }
        if (w == VK_LEFT || w == VK_RIGHT) {
            double step = shift ? 1.0 : 0.25;
            ve->RequestSeek(ve->playhead + (w == VK_RIGHT ? step : -step), true);
            return 0;
        }
        return 0;
    }
    case WM_NCDESTROY:
        SetWindowLongPtrW(h, GWLP_USERDATA, 0);
        delete ve;
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

}  // namespace

bool VideoEditorBusy() { return g_exportJobs.load() != 0; }

void OpenVideoEditor(const std::wstring& path) {
    if (path.empty() || GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    std::wstring ff = FindFFmpeg();
    if (ff.empty()) {
        ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return;
    }
    static bool reg = false;
    if (!reg) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = VideoEditorProc;
        wc.hInstance = g_inst;
        wc.hIcon = g_icon;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"ZipshotVideoEditor";
        RegisterClassW(&wc);
        reg = true;
    }
    auto* ve = new VideoEditor;
    ve->path = path;
    ve->ffmpeg = ff;

    POINT cp{};
    GetCursorPos(&cp);
    HMONITOR mon = MonitorFromPoint(cp, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    ve->dpi = MonitorDpi(mon);

    LOGFONTW lf{};
    wcscpy_s(lf.lfFaceName, L"Segoe UI");
    lf.lfQuality = CLEARTYPE_QUALITY;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfHeight = -MulDiv(9, (int)ve->dpi, 72);
    ve->font = CreateFontIndirectW(&lf);
    lf.lfWeight = FW_SEMIBOLD;
    ve->bold = CreateFontIndirectW(&lf);

    RECT wa = mi.rcWork;
    int ww = std::min<int>(ve->S(1060), (wa.right - wa.left) * 90 / 100);
    int wh = std::min<int>(ve->S(720), (wa.bottom - wa.top) * 90 / 100);
    int x = wa.left + ((wa.right - wa.left) - ww) / 2;
    int y = wa.top + ((wa.bottom - wa.top) - wh) / 2;

    std::wstring title = std::wstring(L"Zipshot — ") + PathFindFileNameW(path.c_str());
    HWND h = CreateWindowExW(0, L"ZipshotVideoEditor", title.c_str(), WS_OVERLAPPEDWINDOW, x, y, ww, wh,
                             nullptr, nullptr, g_inst, ve);
    if (!h) { delete ve; return; }
    BOOL dark = TRUE;
    DwmSetWindowAttribute(h, 20, &dark, sizeof(dark));
    ShowWindow(h, SW_SHOW);
    SetForegroundWindow(h);

    auto aliveFlag = ve->alive;
    std::thread([aliveFlag, h, ff, path] {
        auto* pm = new VideoMeta(ProbeVideo(ff, path));
        if (aliveFlag->load() && IsWindow(h)) {
            if (!PostMessageW(h, WM_VE_PROBED, 0, (LPARAM)pm)) delete pm;
        } else {
            delete pm;
        }
    }).detach();
}
