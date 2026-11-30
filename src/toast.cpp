#include "common.h"
#include "video_editor.h"
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <wrl/client.h>
#include <algorithm>

// Small "captured" popup in the bottom-right corner.
// Left click: editor (images) / open file (video), middle: show in folder, right: close (and copy path as text for videos).
// Dragging it drops the saved file into any app (Telegram, Discord, Explorer, a browser...).

using Microsoft::WRL::ComPtr;

namespace {

struct Toast {
    HWND hwnd = nullptr;
    bool isImage = false;
    ImagePtr unsavedImg;  // Only kept when `path.empty()` (AfterSave=false); otherwise 0 MB retained!
    std::wstring path;
    HDC dc = nullptr;
    HBITMAP bmp = nullptr;
    HGDIOBJ old = nullptr;
    int w = 0, h = 0;
    int alpha = 255;
    bool hovering = false;
    bool armed = false, dragging = false;
    int fadeStep = 11;  // alpha per 30 ms tick
    POINT down{};
    ~Toast() {
        if (dc) { SelectObject(dc, old); DeleteDC(dc); }
        if (bmp) DeleteObject(bmp);
    }
};

Toast* g_toast = nullptr;
constexpr UINT_PTR kTimerHide = 1, kTimerFade = 2;

void CloseToast() {
    if (g_toast && !g_toast->dragging) DestroyWindow(g_toast->hwnd);
}

// Shell drag of the file: the shell supplies CF_HDROP, file contents and the thumbnail drag image.
bool DragFile(HWND h, const std::wstring& path) {
    PIDLIST_ABSOLUTE pidl = nullptr;
    if (FAILED(SHParseDisplayName(path.c_str(), nullptr, &pidl, 0, nullptr))) return false;
    ComPtr<IShellItem> item;
    HRESULT hr = SHCreateItemFromIDList(pidl, IID_PPV_ARGS(&item));
    CoTaskMemFree(pidl);
    ComPtr<IDataObject> data;
    if (FAILED(hr) || FAILED(item->BindToHandler(nullptr, BHID_DataObject, IID_PPV_ARGS(&data)))) return false;
    DWORD effect = 0;
    hr = SHDoDragDrop(h, data.Get(), nullptr, DROPEFFECT_COPY | DROPEFFECT_LINK, &effect);
    if (FAILED(hr)) Log(L"toast: drag failed 0x%08X", hr);
    return hr == DRAGDROP_S_DROP;
}

LRESULT CALLBACK ToastProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto* t = (Toast*)GetWindowLongPtrW(h, GWLP_USERDATA);
    if (!t && m != WM_NCCREATE) return DefWindowProcW(h, m, w, l);
    switch (m) {
    case WM_NCCREATE:
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW*)l)->lpCreateParams);
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        BitBlt(dc, 0, 0, t->w, t->h, t->dc, 0, 0, SRCCOPY);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_MOUSEMOVE:
        if (t->armed && !t->dragging && !t->path.empty()) {
            POINT p{(short)LOWORD(l), (short)HIWORD(l)};
            if (std::abs(p.x - t->down.x) > GetSystemMetrics(SM_CXDRAG) || std::abs(p.y - t->down.y) > GetSystemMetrics(SM_CYDRAG)) {
                ReleaseCapture();
                t->armed = false;
                t->dragging = true;
                KillTimer(h, kTimerHide);
                KillTimer(h, kTimerFade);
                Toast* cur = t;
                ShowWindow(h, SW_HIDE);  // out of the way of the drop target; the shell shows the thumbnail
                bool dropped = DragFile(h, cur->path);
                if (!IsWindow(h)) return 0;  // Toast may have been destroyed during nested OLE loop
                cur->dragging = false;
                if (dropped || g_toast != cur) {
                    DestroyWindow(h);
                } else {
                    ShowWindow(h, SW_SHOWNOACTIVATE);
                    SetTimer(h, kTimerHide, 1500, nullptr);
                }
                return 0;
            }
        }
        if (!t->hovering) {
            t->hovering = true;
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, h, 0};
            TrackMouseEvent(&tme);
            KillTimer(h, kTimerHide);
            KillTimer(h, kTimerFade);
            t->alpha = 255;
            SetLayeredWindowAttributes(h, 0, 255, LWA_ALPHA);
        }
        return 0;
    case WM_MOUSELEAVE:
        if (t->dragging) return 0;
        t->hovering = false;
        SetTimer(h, kTimerHide, 1500, nullptr);
        return 0;
    case WM_TIMER:
        if (t->dragging) return 0;
        if (w == kTimerHide) {
            KillTimer(h, kTimerHide);
            SetTimer(h, kTimerFade, 30, nullptr);
        } else if (w == kTimerFade) {
            t->alpha -= t->fadeStep;
            if (t->alpha <= 0) DestroyWindow(h);
            else SetLayeredWindowAttributes(h, 0, (BYTE)t->alpha, LWA_ALPHA);
        }
        return 0;
    case WM_LBUTTONDOWN:
        t->armed = true;
        t->down = {(short)LOWORD(l), (short)HIWORD(l)};
        SetCapture(h);
        return 0;
    case WM_LBUTTONUP: {
        if (!t->armed) {
            ReleaseCapture();
            return 0;
        }
        t->armed = false;
        ReleaseCapture();
        bool isImg = t->isImage;
        ImagePtr unsaved = t->unsavedImg;
        std::wstring path = t->path;
        DestroyWindow(h);
        if (!path.empty()) {
            bool opened = false;
            if (IsProcessElevated()) {
                // Elevated processes cannot activate UWP/Store apps (Photos, Media Player) via direct ShellExecuteW("open");
                // routing through explorer.exe delegates to the user's normal-privilege desktop shell.
                std::wstring arg = L"\"" + path + L"\"";
                opened = (INT_PTR)ShellExecuteW(nullptr, nullptr, L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL) > 32;
            }
            if (!opened) ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        } else if (isImg && unsaved) {
            OpenEditor(unsaved, path);
        }
        return 0;
    }
    case WM_MBUTTONUP: {
        std::wstring path = t->path;
        DestroyWindow(h);
        if (!path.empty()) {
            std::wstring args = L"/select,\"" + path + L"\"";
            ShellExecuteW(nullptr, nullptr, L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
        }
        return 0;
    }
    case WM_RBUTTONUP: {
        bool isVideo = !t->isImage;
        std::wstring path = t->path;
        DestroyWindow(h);
        if (isVideo && !path.empty()) {
            CopyTextToClipboard(path);
            PlayUiSound(S_Action);
        }
        return 0;
    }
    case WM_NCDESTROY:
        if (g_toast == t) g_toast = nullptr;
        delete t;
        TrimMemory();
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

}  // namespace

void ShowToast(ImagePtr img, const std::wstring& path, const std::wstring& title) {
    CloseToast();
    static bool reg = false;
    if (!reg) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = ToastProc;
        wc.hInstance = g_inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_HAND);
        wc.lpszClassName = L"ZipshotToast";
        RegisterClassW(&wc);
        reg = true;
    }
    POINT cp;
    GetCursorPos(&cp);
    HMONITOR mon = MonitorFromPoint(cp, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    float ui = MonitorDpi(mon) / 96.0f;

    auto* t = new Toast;
    t->isImage = (img && !img->empty());
    if (t->isImage && path.empty()) t->unsavedImg = img;
    t->path = path;
    int cap = (int)(26 * ui);
    int tw = 0, th = 0;
    if (t->isImage) {
        float s = std::min({1.0f, 400 * ui / img->w, 300 * ui / img->h});
        tw = std::max(1, (int)(img->w * s));
        th = std::max(1, (int)(img->h * s));
    }
    t->w = std::max(tw, (int)(300 * ui));
    t->h = th + cap;
    HDC sdc = GetDC(nullptr);
    void* bits = nullptr;
    t->bmp = CreateDib(t->w, t->h, &bits);
    if (!t->bmp || !bits) {
        ReleaseDC(nullptr, sdc);
        delete t;
        return;
    }
    t->dc = CreateCompatibleDC(sdc);
    ReleaseDC(nullptr, sdc);
    t->old = SelectObject(t->dc, t->bmp);
    RECT all{0, 0, t->w, t->h};
    HBRUSH bg = CreateSolidBrush(RGB(30, 30, 34));
    FillRect(t->dc, &all, bg);
    DeleteObject(bg);
    if (tw > 0 && th > 0) {
        // Downsample directly into `bits` with alpha compositing over RGB(30,30,34) — ZERO full-res GDI DIB allocation!
        auto* dstBase = (uint32_t*)bits;
        int ox = (t->w - tw) / 2;
        for (int dy = 0; dy < th; ++dy) {
            int sy0 = (int)((int64_t)dy * img->h / th);
            int sy1 = std::max(sy0 + 1, (int)(((int64_t)(dy + 1) * img->h) / th));
            sy1 = std::min(sy1, img->h);
            int stepY = std::max(1, (sy1 - sy0) / 4);
            uint32_t* dstRow = dstBase + (size_t)dy * t->w + ox;
            for (int dx = 0; dx < tw; ++dx) {
                int sx0 = (int)((int64_t)dx * img->w / tw);
                int sx1 = std::max(sx0 + 1, (int)(((int64_t)(dx + 1) * img->w) / tw));
                sx1 = std::min(sx1, img->w);
                int stepX = std::max(1, (sx1 - sx0) / 4);
                uint64_t sr = 0, sg = 0, sb = 0, cnt = 0;
                for (int sy = sy0; sy < sy1; sy += stepY) {
                    const uint32_t* sRow = img->px.data() + (size_t)sy * img->w;
                    for (int sx = sx0; sx < sx1; sx += stepX) {
                        uint32_t p = sRow[sx];
                        uint32_t a = img->alpha ? (p >> 24) : 255u;
                        uint32_t r = (p >> 16) & 255u, g = (p >> 8) & 255u, b = p & 255u;
                        sr += (r * a + 30u * (255u - a)) / 255u;
                        sg += (g * a + 30u * (255u - a)) / 255u;
                        sb += (b * a + 34u * (255u - a)) / 255u;
                        ++cnt;
                    }
                }
                if (cnt) dstRow[dx] = 0xFF000000u | ((uint32_t)(sr / cnt) << 16) | ((uint32_t)(sg / cnt) << 8) | (uint32_t)(sb / cnt);
            }
        }
    }
    img.reset();  // Drop caller's reference immediately before window show!
    HFONT f = CreateFontW((int)(-13 * ui), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    HGDIOBJ of = SelectObject(t->dc, f);
    SetBkMode(t->dc, TRANSPARENT);
    SetTextColor(t->dc, RGB(230, 230, 230));
    RECT tr{(int)(8 * ui), th, t->w - (int)(8 * ui), t->h};
    std::wstring text = path.empty() ? title : (title + L"  •  " + PathFindFileNameW(path.c_str()));
    DrawTextW(t->dc, text.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(t->dc, of);
    DeleteObject(f);
    HBRUSH border = CreateSolidBrush(RGB(70, 70, 80));
    FrameRect(t->dc, &all, border);
    DeleteObject(border);

    int margin = (int)(12 * ui);
    int x = mi.rcWork.right - t->w - margin, y = mi.rcWork.bottom - t->h - margin;
    t->hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED, L"ZipshotToast", L"",
                              WS_POPUP, x, y, t->w, t->h, nullptr, nullptr, g_inst, t);
    if (!t->hwnd) { delete t; return; }
    // Keep the popup out of our own recordings and screenshots of the region.
    SetWindowDisplayAffinity(t->hwnd, WDA_EXCLUDEFROMCAPTURE);
    SetLayeredWindowAttributes(t->hwnd, 0, 255, LWA_ALPHA);
    g_toast = t;
    ShowWindow(t->hwnd, SW_SHOWNOACTIVATE);
    // ShareX ToastWindowDuration / ToastWindowFadeDuration (imported into zipshot.ini).
    auto secs = [](const wchar_t* key, double def) {
        wchar_t buf[32];
        GetPrivateProfileStringW(L"main", key, L"", buf, 32, (ExeDir() + L"\\zipshot.ini").c_str());
        return *buf ? _wtof(buf) : def;
    };
    double show = secs(L"ToastSeconds", 3), fade = secs(L"ToastFadeSeconds", 1);
    t->fadeStep = std::max(1, (int)(255 * 0.030 / std::max(0.05, fade)));
    SetTimer(t->hwnd, kTimerHide, (UINT)std::max(300.0, show * 1000), nullptr);
}
