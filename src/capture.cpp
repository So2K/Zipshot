#include "common.h"
#include <dwmapi.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <mutex>

using Microsoft::WRL::ComPtr;

Image Image::crop(RECT r) const {
    Image o;
    r.left = std::max<LONG>(r.left, 0);
    r.top = std::max<LONG>(r.top, 0);
    r.right = std::min<LONG>(r.right, w);
    r.bottom = std::min<LONG>(r.bottom, h);
    if (r.right <= r.left || r.bottom <= r.top) return o;
    o.w = r.right - r.left;
    o.h = r.bottom - r.top;
    o.alpha = alpha;
    o.px.resize((size_t)o.w * o.h);
    for (int y = 0; y < o.h; ++y)
        memcpy(&o.px[(size_t)y * o.w], &px[(size_t)(y + r.top) * w + r.left], (size_t)o.w * 4);
    return o;
}

RECT VirtualScreen() {
    RECT r;
    r.left = GetSystemMetrics(SM_XVIRTUALSCREEN);
    r.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    r.right = r.left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
    r.bottom = r.top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
    return r;
}

HBITMAP CreateDib(int w, int h, void** bits) {
    if (bits) *bits = nullptr;
    if (w <= 0 || h <= 0) return nullptr;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    return CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, bits, nullptr, 0);
}

static void DrawCursor(HDC dc, POINT origin) {
    CURSORINFO ci{sizeof(ci)};
    if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor) return;
    ICONINFO ii{};
    if (!GetIconInfo(ci.hCursor, &ii)) return;
    DrawIconEx(dc, ci.ptScreenPos.x - (int)ii.xHotspot - origin.x, ci.ptScreenPos.y - (int)ii.yHotspot - origin.y,
               ci.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
}

// ---------- Desktop Duplication: the GPU hands over the composed desktop, ~10x faster than BitBlt ----------

namespace {

struct DdaOutput {
    ComPtr<IDXGIOutput1> out;
    ComPtr<IDXGIOutputDuplication> dup;
    ComPtr<ID3D11Texture2D> staging;
    UINT stagingW = 0, stagingH = 0;
};

struct DdaAdapter {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    std::vector<DdaOutput> outputs;
};
ComPtr<IDXGIFactory1> g_ddaFactory;
std::vector<DdaAdapter> g_dda;

// Fast opaque copy (2 pixels per iteration, auto-vectorizes to SSE2/AVX2).
inline void CopyRowOpaque(uint32_t* dst, const uint32_t* src, int count) {
    int x = 0;
    const uint64_t mask = 0xFF000000FF000000ull;
    for (; x + 1 < count; x += 2) {
        uint64_t v;
        memcpy(&v, src + x, sizeof(v));
        v |= mask;
        memcpy(dst + x, &v, sizeof(v));
    }
    if (x < count) dst[x] = src[x] | 0xFF000000u;
}

inline uint8_t Float16ToSrgb8(uint16_t h) {
    // IEEE 754 binary16 -> float -> scRGB (1.0 = 80 nits) -> clamped sRGB [0..255].
    uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x3FFu;
    uint32_t bits = 0;
    if (exp == 0) {
        if (mant) {
            exp = 127 - 15 + 1;
            while (!(mant & 0x400u)) { mant <<= 1; --exp; }
            bits = sign | (exp << 23) | ((mant & 0x3FFu) << 13);
        }
    } else if (exp == 31) {
        bits = sign | 0x7F800000u;
    } else {
        bits = sign | ((exp + 127 - 15) << 23) | (mant << 13);
    }
    float v = 0.0f;
    memcpy(&v, &bits, sizeof(v));
    if (!(v > 0.0f)) return 0;
    if (v >= 1.0f) return 255;
    float s = v <= 0.0031308f ? v * 12.92f : 1.055f * powf(v, 1.0f / 2.4f) - 0.055f;
    return (uint8_t)std::clamp((int)(s * 255.0f + 0.5f), 0, 255);
}

void InitDda() {
    if (!g_dda.empty() && g_ddaFactory && g_ddaFactory->IsCurrent()) return;
    g_dda.clear();
    g_ddaFactory.Reset();
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&g_ddaFactory)))) return;
    ComPtr<IDXGIAdapter1> a;
    for (UINT ai = 0; SUCCEEDED(g_ddaFactory->EnumAdapters1(ai, &a)); ++ai, a.Reset()) {
        DdaAdapter da;
        ComPtr<IDXGIOutput> o;
        for (UINT oi = 0; SUCCEEDED(a->EnumOutputs(oi, &o)); ++oi, o.Reset()) {
            ComPtr<IDXGIOutput1> o1;
            DXGI_OUTPUT_DESC d{};
            if (FAILED(o->GetDesc(&d))) continue;
            if (d.AttachedToDesktop && d.Rotation <= DXGI_MODE_ROTATION_IDENTITY && SUCCEEDED(o.As(&o1)))
                da.outputs.push_back({o1, {}, {}, 0, 0});
        }
        if (da.outputs.empty()) continue;
        if (FAILED(D3D11CreateDevice(a.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                     D3D11_SDK_VERSION, &da.dev, nullptr, &da.ctx)))
            continue;
        ComPtr<IDXGIDevice> dxgiDev;
        if (SUCCEEDED(da.dev.As(&dxgiDev))) dxgiDev->SetGPUThreadPriority(7);
        g_dda.push_back(std::move(da));
    }
}

// GDI copy of one part of the desktop into img (fallback when desktop is completely static on cold DDA).
void GdiGrabInto(Image& img, RECT r, RECT part) {
    int pw = part.right - part.left, ph = part.bottom - part.top;
    if (pw <= 0 || ph <= 0) return;
    HDC screen = GetDC(nullptr);
    if (!screen) return;
    void* bits = nullptr;
    HBITMAP bmp = CreateDib(pw, ph, &bits);
    if (!bmp || !bits) {
        if (bmp) DeleteObject(bmp);
        ReleaseDC(nullptr, screen);
        return;
    }
    HDC mem = CreateCompatibleDC(screen);
    HGDIOBJ old = SelectObject(mem, bmp);
    BitBlt(mem, 0, 0, pw, ph, screen, part.left, part.top, SRCCOPY);
    GdiFlush();
    for (int y = 0; y < ph; ++y) {
        const uint32_t* s = (const uint32_t*)bits + (size_t)y * pw;
        uint32_t* t = &img.px[(size_t)(y + part.top - r.top) * img.w + (part.left - r.left)];
        CopyRowOpaque(t, s, pw);
    }
    SelectObject(mem, old);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    DeleteObject(bmp);
}

enum class Grab { Ok, Gdi, DeviceLost };

// Copies the part of one output that intersects r into img.
// Keeps `slot.dup` warm until `ReleaseCaptureStaging()` so back-to-back captures take <2ms,
// and sizes `slot.staging` strictly to `(pw, ph)` + releases it in `TrimMemory()` so 0 MB is pinned when idle!
Grab GrabOutput(DdaAdapter& da, DdaOutput& slot, RECT r, const DXGI_OUTPUT_DESC& d, Image& img) {
    RECT part;
    if (!IntersectRect(&part, &r, &d.DesktopCoordinates)) return Grab::Ok;
    if (!slot.dup) {
        HRESULT dhr = slot.out->DuplicateOutput(da.dev.Get(), &slot.dup);
        if (dhr == E_ACCESSDENIED || dhr == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE || dhr == DXGI_ERROR_SESSION_DISCONNECTED)
            return Grab::Gdi;
        if (FAILED(dhr)) return Grab::DeviceLost;
    }

    LARGE_INTEGER freq{}, t0{}, now{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    DXGI_OUTDUPL_FRAME_INFO fi{};
    ComPtr<IDXGIResource> res;
    HRESULT hr = E_FAIL;
    // Tight 18ms total wait budget; skip pointer-only updates (`LastPresentTime == 0`).
    for (;;) {
        QueryPerformanceCounter(&now);
        double elapsedMs = (double)(now.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart;
        if (elapsedMs >= 18.0) { hr = DXGI_ERROR_WAIT_TIMEOUT; break; }
        UINT waitMs = (UINT)std::clamp((int)(18.0 - elapsedMs), 1, 18);
        hr = slot.dup->AcquireNextFrame(waitMs, &fi, &res);
        if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
            slot.dup.Reset();
            return hr == DXGI_ERROR_ACCESS_LOST ? Grab::Gdi : Grab::DeviceLost;
        }
        if (FAILED(hr)) break;
        if (fi.LastPresentTime.QuadPart != 0 && res) break;
        // Mouse-only update: desktop surface is unpopulated, release and keep waiting within budget.
        res.Reset();
        slot.dup->ReleaseFrame();
    }
    if (FAILED(hr) || !res || fi.LastPresentTime.QuadPart == 0) return Grab::Gdi;

    ComPtr<ID3D11Texture2D> tex;
    if (FAILED(res.As(&tex)) || !tex) {
        slot.dup->ReleaseFrame();
        return Grab::Gdi;
    }
    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    UINT pw = (UINT)(part.right - part.left), ph = (UINT)(part.bottom - part.top);
    bool ok = false;
    if (td.Format == DXGI_FORMAT_B8G8R8A8_UNORM || td.Format == DXGI_FORMAT_R10G10B10A2_UNORM ||
        td.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
        D3D11_TEXTURE2D_DESC curSd{};
        if (slot.staging) slot.staging->GetDesc(&curSd);
        if (!slot.staging || slot.stagingW < pw || slot.stagingH < ph || curSd.Format != td.Format) {
            D3D11_TEXTURE2D_DESC sd{};
            sd.Width = pw;
            sd.Height = ph;
            sd.MipLevels = 1;
            sd.ArraySize = 1;
            sd.Format = td.Format;
            sd.SampleDesc.Count = 1;
            sd.Usage = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            slot.staging.Reset();
            if (SUCCEEDED(da.dev->CreateTexture2D(&sd, nullptr, &slot.staging))) {
                slot.stagingW = sd.Width;
                slot.stagingH = sd.Height;
            }
        }
        if (slot.staging) {
            UINT bx0 = (UINT)std::clamp<LONG>(part.left - d.DesktopCoordinates.left, 0, (LONG)td.Width);
            UINT by0 = (UINT)std::clamp<LONG>(part.top - d.DesktopCoordinates.top, 0, (LONG)td.Height);
            UINT bx1 = std::min(td.Width, bx0 + pw);
            UINT by1 = std::min(td.Height, by0 + ph);
            if (bx1 > bx0 && by1 > by0) {
                D3D11_BOX box{bx0, by0, 0, bx1, by1, 1};
                da.ctx->CopySubresourceRegion(slot.staging.Get(), 0, 0, 0, 0, tex.Get(), 0, &box);
                D3D11_MAPPED_SUBRESOURCE m{};
                if (SUCCEEDED(da.ctx->Map(slot.staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                    UINT copyW = bx1 - bx0, copyH = by1 - by0;
                    for (UINT y = 0; y < copyH; ++y) {
                        const BYTE* row = (const BYTE*)m.pData + (size_t)y * m.RowPitch;
                        uint32_t* t = &img.px[(size_t)(y + part.top - r.top) * img.w + (part.left - r.left)];
                        if (td.Format == DXGI_FORMAT_B8G8R8A8_UNORM) {
                            CopyRowOpaque(t, (const uint32_t*)row, (int)copyW);
                        } else if (td.Format == DXGI_FORMAT_R10G10B10A2_UNORM) {
                            const auto* s10 = (const uint32_t*)row;
                            for (UINT x = 0; x < copyW; ++x) {
                                uint32_t p = s10[x];
                                uint32_t rr = ((p & 0x3FFu) * 255u + 511u) / 1023u;
                                uint32_t gg = (((p >> 10) & 0x3FFu) * 255u + 511u) / 1023u;
                                uint32_t bb = (((p >> 20) & 0x3FFu) * 255u + 511u) / 1023u;
                                t[x] = 0xFF000000u | (rr << 16) | (gg << 8) | bb;
                            }
                        } else {
                            const auto* s16 = (const uint16_t*)row;
                            for (UINT x = 0; x < copyW; ++x) {
                                uint8_t rr = Float16ToSrgb8(s16[x * 4 + 0]);
                                uint8_t gg = Float16ToSrgb8(s16[x * 4 + 1]);
                                uint8_t bb = Float16ToSrgb8(s16[x * 4 + 2]);
                                t[x] = 0xFF000000u | ((uint32_t)rr << 16) | ((uint32_t)gg << 8) | bb;
                            }
                        }
                    }
                    da.ctx->Unmap(slot.staging.Get(), 0);
                    ok = true;
                }
            }
        }
    }
    tex.Reset();
    res.Reset();
    slot.dup->ReleaseFrame();
    return ok ? Grab::Ok : Grab::Gdi;
}

bool CaptureDda(RECT r, Image& img) {
    InitDda();
    if (g_dda.empty()) return false;
    img.w = r.right - r.left;
    img.h = r.bottom - r.top;
    img.px.assign((size_t)img.w * img.h, 0xFF000000u);
    std::vector<RECT> covered;
    for (auto& da : g_dda) {
        for (auto& slot : da.outputs) {
            DXGI_OUTPUT_DESC od{};
            if (FAILED(slot.out->GetDesc(&od))) {
                g_dda.clear();
                return false;
            }
            covered.push_back(od.DesktopCoordinates);
            Grab res = GrabOutput(da, slot, r, od, img);
            if (res == Grab::DeviceLost) {
                g_dda.clear();  // topology/device changed: rebuild next time, use GDI now
                return false;
            }
            if (res == Grab::Gdi) {
                RECT part;
                if (IntersectRect(&part, &r, &od.DesktopCoordinates)) GdiGrabInto(img, r, part);
            }
        }
        // Release pinned host staging buffers immediately after the grab so idle RAM stays near 0!
        for (auto& slot : da.outputs) {
            slot.staging.Reset();
            slot.stagingW = slot.stagingH = 0;
        }
        da.ctx->Flush();
    }
    // Monitors no duplication output covers (driver without DDA support): GDI.
    struct Ctx { std::vector<RECT>* covered; Image* img; RECT r; } ctx{&covered, &img, r};
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR, HDC, LPRECT mr, LPARAM lp) -> BOOL {
        auto* c = (Ctx*)lp;
        for (const RECT& cv : *c->covered)
            if (EqualRect(&cv, mr)) return TRUE;
        RECT part;
        if (IntersectRect(&part, mr, &c->r)) GdiGrabInto(*c->img, c->r, part);
        return TRUE;
    }, (LPARAM)&ctx);
    return true;
}

// Draws the cursor onto an already captured image via a small bounds-checked GDI patch.
void OverlayCursor(Image& img, RECT r) {
    CURSORINFO ci{sizeof(ci)};
    if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING) || !ci.hCursor) return;
    ICONINFO ii{};
    if (!GetIconInfo(ci.hCursor, &ii)) return;
    BITMAP bm{};
    int cw = 64, ch = 64;
    if (ii.hbmColor && GetObjectW(ii.hbmColor, sizeof(bm), &bm)) {
        cw = std::max(32, (int)bm.bmWidth);
        ch = std::max(32, (int)bm.bmHeight);
    } else if (ii.hbmMask && GetObjectW(ii.hbmMask, sizeof(bm), &bm)) {
        cw = std::max(32, (int)bm.bmWidth);
        ch = std::max(32, (int)(bm.bmHeight / 2));
    }
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    cw = std::min(cw + 16, 256);
    ch = std::min(ch + 16, 256);

    RECT curScreen{ci.ptScreenPos.x - (int)ii.xHotspot, ci.ptScreenPos.y - (int)ii.yHotspot,
                   ci.ptScreenPos.x - (int)ii.xHotspot + cw, ci.ptScreenPos.y - (int)ii.yHotspot + ch};
    RECT inter{};
    if (!IntersectRect(&inter, &curScreen, &r)) return;

    RECT patch{curScreen.left - r.left, curScreen.top - r.top, curScreen.right - r.left, curScreen.bottom - r.top};
    void* bits = nullptr;
    HBITMAP bmp = CreateDib(cw, ch, &bits);
    if (!bmp || !bits) { if (bmp) DeleteObject(bmp); return; }
    auto* p = (uint32_t*)bits;
    for (int y = 0; y < ch; ++y)
        for (int x = 0; x < cw; ++x) {
            int ix = patch.left + x, iy = patch.top + y;
            p[y * cw + x] = (ix >= 0 && iy >= 0 && ix < img.w && iy < img.h) ? img.px[(size_t)iy * img.w + ix] : 0;
        }
    HDC mem = CreateCompatibleDC(nullptr);
    HGDIOBJ old = SelectObject(mem, bmp);
    DrawIconEx(mem, 0, 0, ci.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
    GdiFlush();
    for (int y = 0; y < ch; ++y)
        for (int x = 0; x < cw; ++x) {
            int ix = patch.left + x, iy = patch.top + y;
            if (ix >= 0 && iy >= 0 && ix < img.w && iy < img.h) img.px[(size_t)iy * img.w + ix] = p[y * cw + x] | 0xFF000000u;
        }
    SelectObject(mem, old);
    DeleteDC(mem);
    DeleteObject(bmp);
}

}  // namespace

// Pre-faulted "ballast" the size of two virtual-screen images (see InitCaptureResidency in app.cpp).
// Held while idle; freed right before a grab so the image allocation takes free pages instantly.
namespace {
std::mutex g_ballastMu;
void* g_ballast = nullptr;
size_t g_ballastBytes = 0;
}  // namespace

size_t ArmCaptureBallast() {
    std::lock_guard<std::mutex> lk(g_ballastMu);
    if (g_ballast) return g_ballastBytes;
    RECT vs = VirtualScreen();
    size_t px = (size_t)std::max<LONG>(vs.right - vs.left, 1) * (size_t)std::max<LONG>(vs.bottom - vs.top, 1);
    size_t bytes = std::min<size_t>(px * 4 * 2, (size_t)512 << 20);
    void* p = VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!p) return 0;
    volatile BYTE* b = (volatile BYTE*)p;
    for (size_t i = 0; i < bytes; i += 4096) b[i] = 1;  // fault every page in now, while idle
    g_ballast = p;
    g_ballastBytes = bytes;
    return bytes;
}

void ReleaseCaptureBallast() {
    std::lock_guard<std::mutex> lk(g_ballastMu);
    if (!g_ballast) return;
    VirtualFree(g_ballast, 0, MEM_RELEASE);
    g_ballast = nullptr;
    g_ballastBytes = 0;
}

void ReleaseCaptureStaging() {
    for (auto& da : g_dda) {
        for (auto& slot : da.outputs) {
            slot.staging.Reset();
            slot.stagingW = slot.stagingH = 0;
            slot.dup.Reset();
        }
        if (da.ctx) {
            da.ctx->ClearState();
            da.ctx->Flush();
        }
    }
}

void ShutdownCaptureDda() {
    g_dda.clear();
    g_ddaFactory.Reset();
}

Image CaptureRect(RECT r, bool cursor) {
    Image img;
    int w = r.right - r.left, h = r.bottom - r.top;
    if (w <= 0 || h <= 0) return img;
    ReleaseCaptureBallast();  // hand the pre-faulted pages to the image allocation below
    if (CaptureDda(r, img)) {
        if (cursor) OverlayCursor(img, r);
        return img;
    }
    img = {};
    Log(L"capture: DDA unavailable, using GDI");
    HDC screen = GetDC(nullptr);
    if (!screen) return img;
    void* bits = nullptr;
    HBITMAP bmp = CreateDib(w, h, &bits);
    if (!bmp || !bits) {
        if (bmp) DeleteObject(bmp);
        ReleaseDC(nullptr, screen);
        return img;
    }
    HDC mem = CreateCompatibleDC(screen);
    HGDIOBJ old = SelectObject(mem, bmp);
    BitBlt(mem, 0, 0, w, h, screen, r.left, r.top, SRCCOPY);
    if (cursor) DrawCursor(mem, {r.left, r.top});
    GdiFlush();
    img.w = w;
    img.h = h;
    img.px.resize((size_t)w * h);
    const uint32_t* src = (const uint32_t*)bits;
    uint32_t* dst = img.px.data();
    CopyRowOpaque(dst, src, w * h);
    SelectObject(mem, old);
    DeleteDC(mem);
    ReleaseDC(nullptr, screen);
    DeleteObject(bmp);
    return img;
}

static bool IsIgnoredWindowClass(HWND hwnd) {
    wchar_t cls[64]{};
    if (!GetClassNameW(hwnd, cls, (int)std::size(cls))) return false;
    static const wchar_t* const kSkip[] = {
        L"Progman", L"WorkerW", L"SysShadow", L"tooltips_class32", L"MSCTFIME UI", L"IME",
        L"EdgeUiInputTopWndClass", L"EdgeUiInputWndClass", L"DummyDWMListenerWindow",
        L"NarratorHelperWindow", L"Shell_InputSwitchTopLevelWindow", L"TaskListThumbnailWnd",
        L"ForegroundStaging",
    };
    for (const wchar_t* s : kSkip)
        if (_wcsicmp(cls, s) == 0) return true;
    return false;
}

static BOOL CALLBACK EnumWin(HWND hwnd, LPARAM lp) {
    auto* out = (std::vector<WindowRect>*)lp;
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId()) return TRUE;
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) return TRUE;
    LONG style = GetWindowLongW(hwnd, GWL_STYLE);
    LONG ex = GetWindowLongW(hwnd, GWL_EXSTYLE);
    if (ex & WS_EX_TRANSPARENT) return TRUE;
    if (ex & WS_EX_LAYERED) {
        BYTE alpha = 255;
        DWORD flags = 0;
        if (GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &flags) && (flags & LWA_ALPHA) && alpha == 0) return TRUE;
    }
    if (IsIgnoredWindowClass(hwnd)) return TRUE;
    RECT rgnBox{};
    if (GetWindowRgnBox(hwnd, &rgnBox) == NULLREGION) return TRUE;
    // Skip untitled non-activating or frameless layered tool windows (invisible/ghost helper squares).
    if ((ex & WS_EX_TOOLWINDOW) && GetWindowTextLengthW(hwnd) == 0) {
        if ((ex & WS_EX_NOACTIVATE) || ((ex & WS_EX_LAYERED) && !(style & (WS_CAPTION | WS_THICKFRAME)))) return TRUE;
    }
    RECT r{};
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r)))) GetWindowRect(hwnd, &r);
    RECT vs = VirtualScreen(), clipped{};
    if (!IntersectRect(&clipped, &r, &vs)) return TRUE;
    if (clipped.right - clipped.left < 24 || clipped.bottom - clipped.top < 24) return TRUE;
    out->push_back({hwnd, r});
    return TRUE;
}

std::vector<WindowRect> VisibleWindows() {
    std::vector<WindowRect> v;
    EnumWindows(EnumWin, (LPARAM)&v);
    return v;
}

std::vector<RECT> VisibleWindowRects() {
    std::vector<RECT> v;
    for (auto& w : VisibleWindows()) v.push_back(w.rect);
    return v;
}

// Deepest visible child control of `top` under `pt` (ShareX "detect controls"), in screen coords.
bool ControlRectAt(HWND top, POINT pt, RECT& out) {
    HWND cur = top, found = nullptr;
    for (int depth = 0; depth < 16; ++depth) {
        POINT cp = pt;
        ScreenToClient(cur, &cp);
        HWND child = ChildWindowFromPointEx(cur, cp, CWP_SKIPINVISIBLE | CWP_SKIPTRANSPARENT | CWP_SKIPDISABLED);
        if (!child || child == cur) break;
        if (GetWindowLongW(child, GWL_EXSTYLE) & WS_EX_TRANSPARENT) break;
        found = cur = child;
    }
    if (!found) return false;
    GetWindowRect(found, &out);
    return out.right - out.left >= 32 && out.bottom - out.top >= 32;
}
