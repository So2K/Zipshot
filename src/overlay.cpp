#include "common.h"
#include <algorithm>

// Region selection over a frozen screenshot. Only the parts of the window that change
// (selection, its label, the magnifier) are re-blitted on mouse move.

namespace {

constexpr int kMagCells = 15;  // odd, so there is a centre pixel
constexpr int kMagCell = 8;
constexpr int kMagSize = kMagCells * kMagCell;
constexpr size_t kMaxMultiRegions = 4;
constexpr COLORREF kCamColors[kMaxMultiRegions] = {
    RGB(0, 168, 255),    // CAM 1: cyan-blue
    RGB(46, 204, 113),   // CAM 2: emerald
    RGB(255, 159, 26),   // CAM 3: orange
    RGB(175, 105, 255),  // CAM 4: purple
};

struct Overlay {
    HWND hwnd = nullptr;
    RECT vs{};
    int W = 0, H = 0;
    HDC dcOrig = nullptr, dcDim = nullptr, dcBack = nullptr;
    HBITMAP bmOrig = nullptr, bmDim = nullptr, bmBack = nullptr;
    const uint32_t* origBits = nullptr;
    HGDIOBJ oldOrig = nullptr, oldDim = nullptr, oldBack = nullptr;
    HFONT font = nullptr;
    std::vector<RECT> wins;  // client coords
    POINT cur{};
    bool dragging = false;
    POINT anchor{};
    RECT sel{};
    RECT hover{};
    bool hasHover = false;
    bool forRecording = false;
    bool multiMode = false;
    bool done = false, ok = false;
    RECT result{};
    std::vector<RECT> pinned;   // client coords
    std::vector<RECT> results;  // virtual screen coords
    std::vector<RECT> lastDirty;

    bool Init(const Image& screen, RECT v) {
        vs = v;
        W = screen.w;
        H = screen.h;
        HDC sdc = GetDC(nullptr);
        void *bo, *bd, *bb;
        bmOrig = CreateDib(W, H, &bo);
        bmDim = CreateDib(W, H, &bd);
        bmBack = CreateDib(W, H, &bb);
        if (!bmOrig || !bmDim || !bmBack) { ReleaseDC(nullptr, sdc); return false; }
        origBits = (const uint32_t*)bo;
        memcpy(bo, screen.px.data(), screen.px.size() * 4);
        const uint32_t* s = screen.px.data();
        uint32_t* d = (uint32_t*)bd;
        for (size_t i = 0, n = screen.px.size(); i < n; ++i) {
            uint32_t p = s[i];
            // ~60% brightness: (p>>1) + (p>>3) per channel without cross-channel bleed.
            d[i] = ((p >> 1) & 0x7F7F7F) + ((p >> 3) & 0x1F1F1F) | 0xFF000000u;
        }
        dcOrig = CreateCompatibleDC(sdc);
        dcDim = CreateCompatibleDC(sdc);
        dcBack = CreateCompatibleDC(sdc);
        ReleaseDC(nullptr, sdc);
        oldOrig = SelectObject(dcOrig, bmOrig);
        oldDim = SelectObject(dcDim, bmDim);
        oldBack = SelectObject(dcBack, bmBack);
        font = CreateFontW(-14, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        for (RECT r : VisibleWindowRects()) {
            OffsetRect(&r, -vs.left, -vs.top);
            RECT c;
            RECT all{0, 0, W, H};
            if (IntersectRect(&c, &r, &all)) wins.push_back(c);
        }
        return true;
    }

    ~Overlay() {
        if (dcOrig) { SelectObject(dcOrig, oldOrig); DeleteDC(dcOrig); }
        if (dcDim) { SelectObject(dcDim, oldDim); DeleteDC(dcDim); }
        if (dcBack) { SelectObject(dcBack, oldBack); DeleteDC(dcBack); }
        if (bmOrig) DeleteObject(bmOrig);
        if (bmDim) DeleteObject(bmDim);
        if (bmBack) DeleteObject(bmBack);
        if (font) DeleteObject(font);
    }

    bool CurrentRect(RECT& r) const {
        if (dragging) { r = sel; return r.right > r.left && r.bottom > r.top; }
        if (hasHover) { r = hover; return true; }
        return false;
    }

    RECT LabelRect(const RECT& r, int width = 110) const {
        RECT l{r.left, r.top - 24, r.left + width, r.top - 2};
        if (l.top < 0) OffsetRect(&l, 0, 26);
        if (l.right > W) OffsetRect(&l, W - l.right, 0);
        return l;
    }

    RECT BannerRect() const {
        POINT sp{cur.x + vs.left, cur.y + vs.top};
        MONITORINFO mi{sizeof(mi)};
        RECT mon{0, 0, W, H};
        if (GetMonitorInfoW(MonitorFromPoint(sp, MONITOR_DEFAULTTONEAREST), &mi)) {
            mon = mi.rcMonitor;
            OffsetRect(&mon, -vs.left, -vs.top);
        }
        const int bw = std::min<int>(700, std::max<int>(260, (mon.right - mon.left) - 40));
        const int bx = mon.left + ((mon.right - mon.left) - bw) / 2;
        const int by = mon.top + 14;
        return {bx, by, bx + bw, by + 30};
    }

    RECT MagRect() const {
        int x = cur.x + 24, y = cur.y + 24;
        int h = kMagSize + 22;
        if (x + kMagSize > W) x = cur.x - 24 - kMagSize;
        if (y + h > H) y = cur.y - 24 - h;
        return {x, y, x + kMagSize, y + h};
    }

    std::vector<RECT> DirtyRects() const {
        std::vector<RECT> v;
        RECT r;
        if (CurrentRect(r)) {
            InflateRect(&r, 3, 3);
            v.push_back(r);
            RECT l = LabelRect(r, multiMode ? 170 : 110);
            InflateRect(&l, 2, 2);
            v.push_back(l);
        }
        RECT m = MagRect();
        InflateRect(&m, 2, 2);
        v.push_back(m);
        if (multiMode) {
            RECT b = BannerRect();
            InflateRect(&b, 2, 2);
            v.push_back(b);
        }
        return v;
    }

    void Text(HDC dc, const wchar_t* s, RECT r, COLORREF bgCol = RGB(24, 24, 28), COLORREF fgCol = RGB(240, 240, 240)) {
        HBRUSH bg = CreateSolidBrush(bgCol);
        FillRect(dc, &r, bg);
        DeleteObject(bg);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, fgCol);
        HGDIOBJ of = SelectObject(dc, font);
        DrawTextW(dc, s, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, of);
    }

    void Frame(HDC dc, RECT r, COLORREF c, int t) {
        HBRUSH b = CreateSolidBrush(c);
        RECT e;
        e = {r.left, r.top, r.right, r.top + t}; FillRect(dc, &e, b);
        e = {r.left, r.bottom - t, r.right, r.bottom}; FillRect(dc, &e, b);
        e = {r.left, r.top, r.left + t, r.bottom}; FillRect(dc, &e, b);
        e = {r.right - t, r.top, r.right, r.bottom}; FillRect(dc, &e, b);
        DeleteObject(b);
    }

    // Composes the scene into dcBack, limited to clip.
    void Compose(RECT clip) {
        int sv = SaveDC(dcBack);
        IntersectClipRect(dcBack, clip.left, clip.top, clip.right, clip.bottom);
        BitBlt(dcBack, clip.left, clip.top, clip.right - clip.left, clip.bottom - clip.top, dcDim, clip.left, clip.top, SRCCOPY);
        // Draw already-pinned multi-cam regions first so active drag renders cleanly on top.
        for (size_t i = 0; i < pinned.size(); ++i) {
            const RECT& pr = pinned[i];
            RECT bright;
            if (IntersectRect(&bright, &pr, &clip))
                BitBlt(dcBack, bright.left, bright.top, bright.right - bright.left, bright.bottom - bright.top, dcOrig,
                       bright.left, bright.top, SRCCOPY);
            COLORREF col = kCamColors[i % kMaxMultiRegions];
            RECT outer = pr;
            InflateRect(&outer, 1, 1);
            Frame(dcBack, outer, RGB(0, 0, 0), 1);
            Frame(dcBack, pr, col, 2);
            wchar_t pbuf[64];
            swprintf_s(pbuf, L"CAM %zu  %d × %d", i + 1, pr.right - pr.left, pr.bottom - pr.top);
            Text(dcBack, pbuf, LabelRect(pr, 156), col, RGB(18, 20, 24));
        }
        RECT r;
        if (CurrentRect(r)) {
            RECT bright;
            if (IntersectRect(&bright, &r, &clip))
                BitBlt(dcBack, bright.left, bright.top, bright.right - bright.left, bright.bottom - bright.top, dcOrig,
                       bright.left, bright.top, SRCCOPY);
            RECT outer = r;
            InflateRect(&outer, 1, 1);
            const bool altHeld = multiMode && (GetKeyState(VK_MENU) < 0);
            if (dragging) {
                Frame(dcBack, outer, RGB(0, 0, 0), 1);
                COLORREF dcCol = (altHeld || !pinned.empty()) ? kCamColors[pinned.size() % kMaxMultiRegions] : RGB(255, 255, 255);
                Frame(dcBack, r, dcCol, (altHeld || !pinned.empty()) ? 2 : 1);
            } else {
                Frame(dcBack, r, forRecording ? RGB(235, 60, 60) : RGB(70, 160, 255), 2);
            }
            wchar_t buf[64];
            if (multiMode && (altHeld || !pinned.empty()) && pinned.size() < kMaxMultiRegions) {
                swprintf_s(buf, L"CAM %zu  %d × %d", pinned.size() + 1, r.right - r.left, r.bottom - r.top);
                Text(dcBack, buf, LabelRect(r, 156));
            } else {
                swprintf_s(buf, L"%d × %d", r.right - r.left, r.bottom - r.top);
                Text(dcBack, buf, LabelRect(r));
            }
        }
        if (multiMode) {
            RECT br = BannerRect();
            RECT bi;
            if (IntersectRect(&bi, &br, &clip)) {
                wchar_t hint[160];
                if (pinned.empty()) {
                    swprintf_s(hint, L"%s",
                               Tr(L"Alt + выделить: несколько камер (до 4)  •  Обычное выделение: старт (можно на 2 экрана)",
                                  L"Alt + drag: add multiple cameras (up to 4)  •  Normal drag: start (cross-monitor OK)"));
                } else {
                    swprintf_s(hint, L"%s (%zu/%zu)  •  %s",
                               Tr(L"Камер выбрано", L"Cameras pinned"), pinned.size(), kMaxMultiRegions,
                               Tr(L"Alt+драг: ещё  •  Enter / драг без Alt: Старт  •  ПКМ / Backspace: убрать",
                                  L"Alt+drag: add  •  Enter / drag without Alt: Start  •  RMB / Backspace: undo"));
                }
                Frame(dcBack, br, pinned.empty() ? RGB(70, 75, 86) : kCamColors[(pinned.size() - 1) % kMaxMultiRegions], 1);
                RECT inner = br;
                InflateRect(&inner, -1, -1);
                Text(dcBack, hint, inner, RGB(22, 24, 30), RGB(240, 244, 250));
            }
        }
        // Magnifier (rendered from bounds-checked origBits: zero GetPixel syscalls, clean at monitor borders)
        RECT m = MagRect();
        int half = kMagCells / 2;
        for (int cy = 0; cy < kMagCells; ++cy) {
            int sy = cur.y - half + cy;
            for (int cx = 0; cx < kMagCells; ++cx) {
                int sx = cur.x - half + cx;
                COLORREF col = RGB(24, 24, 28);
                if (origBits && sx >= 0 && sy >= 0 && sx < W && sy < H) {
                    uint32_t bgra = origBits[(size_t)sy * W + sx];
                    col = RGB((bgra >> 16) & 255, (bgra >> 8) & 255, bgra & 255);
                }
                RECT cell{m.left + cx * kMagCell, m.top + cy * kMagCell,
                          m.left + (cx + 1) * kMagCell, m.top + (cy + 1) * kMagCell};
                SetDCBrushColor(dcBack, col);
                FillRect(dcBack, &cell, (HBRUSH)GetStockObject(DC_BRUSH));
            }
        }
        RECT c{m.left + half * kMagCell, m.top + half * kMagCell, m.left + (half + 1) * kMagCell, m.top + (half + 1) * kMagCell};
        RECT co = c;
        InflateRect(&co, 1, 1);
        Frame(dcBack, co, RGB(0, 0, 0), 1);
        Frame(dcBack, c, RGB(255, 255, 255), 1);
        RECT mf{m.left - 1, m.top - 1, m.right + 1, m.top + kMagSize + 1};
        Frame(dcBack, mf, RGB(255, 255, 255), 1);
        wchar_t pos[48];
        uint32_t cpx = (origBits && cur.x >= 0 && cur.y >= 0 && cur.x < W && cur.y < H)
                           ? origBits[(size_t)cur.y * W + cur.x]
                           : 0;
        swprintf_s(pos, L"%d, %d  #%02X%02X%02X", cur.x + vs.left, cur.y + vs.top,
                   (unsigned)((cpx >> 16) & 255), (unsigned)((cpx >> 8) & 255), (unsigned)(cpx & 255));
        Text(dcBack, pos, {m.left - 1, m.top + kMagSize + 1, m.right + 1, m.bottom});
        RestoreDC(dcBack, sv);
    }

    void Present(HDC dc, const std::vector<RECT>& rects) {
        for (RECT r : rects) {
            RECT all{0, 0, W, H};
            if (!IntersectRect(&r, &r, &all)) continue;
            Compose(r);
            BitBlt(dc, r.left, r.top, r.right - r.left, r.bottom - r.top, dcBack, r.left, r.top, SRCCOPY);
        }
    }

    void Update() {
        std::vector<RECT> now = DirtyRects();
        std::vector<RECT> all = lastDirty;
        all.insert(all.end(), now.begin(), now.end());
        // Merge the two selection rects (they share an anchor) to avoid painting twice.
        if (!lastDirty.empty() && lastDirty.size() == now.size() && now.size() == 3) {
            all.clear();
            RECT u;
            UnionRect(&u, &lastDirty[0], &now[0]);
            all.push_back(u);
            all.push_back(lastDirty[1]); all.push_back(now[1]);
            all.push_back(lastDirty[2]); all.push_back(now[2]);
        }
        lastDirty = now;
        HDC dc = GetDC(hwnd);
        Present(dc, all);
        ReleaseDC(hwnd, dc);
    }

    void UpdateHover() {
        hasHover = false;
        for (const RECT& r : wins)
            if (PtInRect(&r, cur)) { hover = r; hasHover = true; break; }
    }

    void UpdateSelection(POINT p, int dx, int dy) {
        if (GetKeyState(VK_CONTROL) < 0) {
            anchor.x += dx;
            anchor.y += dy;
        }
        POINT end = p;
        if (GetKeyState(VK_SHIFT) < 0) {
            int s = std::max(std::abs(end.x - anchor.x), std::abs(end.y - anchor.y));
            end.x = anchor.x + (end.x >= anchor.x ? s : -s);
            end.y = anchor.y + (end.y >= anchor.y ? s : -s);
        } else if (!multiMode && GetKeyState(VK_MENU) < 0) {
            static constexpr int kSnap[5][2] = {{426, 240}, {640, 360}, {854, 480}, {1280, 720}, {1920, 1080}};
            int w = std::abs(end.x - anchor.x) + 1, h = std::abs(end.y - anchor.y) + 1;
            int best = 30 * 30, found = -1;
            for (int i = 0; i < 5; ++i) {
                int d2 = (w - kSnap[i][0]) * (w - kSnap[i][0]) + (h - kSnap[i][1]) * (h - kSnap[i][1]);
                if (d2 > 0 && d2 < best) { best = d2; found = i; }
            }
            if (found >= 0) {
                end.x = end.x >= anchor.x ? anchor.x + kSnap[found][0] - 1 : anchor.x - kSnap[found][0] + 1;
                end.y = end.y >= anchor.y ? anchor.y + kSnap[found][1] - 1 : anchor.y - kSnap[found][1] + 1;
            }
        }
        sel = {std::min(anchor.x, end.x), std::min(anchor.y, end.y), std::max(anchor.x, end.x) + 1,
               std::max(anchor.y, end.y) + 1};
        RECT all{0, 0, W, H};
        IntersectRect(&sel, &sel, &all);
    }

    void Finish(bool accept, RECT r) {
        ok = accept && r.right - r.left >= 2 && r.bottom - r.top >= 2;
        result = r;
        OffsetRect(&result, vs.left, vs.top);
        results.clear();
        if (ok) results.push_back(result);
        done = true;
    }

    void FinishMulti(bool accept) {
        results.clear();
        if (accept) {
            for (RECT pr : pinned) {
                if (pr.right - pr.left >= 16 && pr.bottom - pr.top >= 16) {
                    OffsetRect(&pr, vs.left, vs.top);
                    results.push_back(pr);
                }
            }
        }
        ok = !results.empty();
        if (ok) result = results.front();
        done = true;
    }

    void RepaintAll() {
        if (!hwnd) return;
        lastDirty = DirtyRects();
        InvalidateRect(hwnd, nullptr, FALSE);
        UpdateWindow(hwnd);
    }
};

LRESULT CALLBACK OverlayProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto* o = (Overlay*)GetWindowLongPtrW(h, GWLP_USERDATA);
    if (!o && m != WM_NCCREATE) return DefWindowProcW(h, m, w, l);
    switch (m) {
    case WM_NCCREATE:
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW*)l)->lpCreateParams);
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        if (o) o->Present(dc, {ps.rcPaint});
        EndPaint(h, &ps);
        return 0;
    }
    case WM_SETCURSOR:
        SetCursor(LoadCursorW(nullptr, IDC_CROSS));
        return TRUE;
    case WM_MOUSEMOVE: {
        POINT p{(short)LOWORD(l), (short)HIWORD(l)};
        if (p.x == o->cur.x && p.y == o->cur.y) return 0;
        int dx = p.x - o->cur.x, dy = p.y - o->cur.y;
        o->cur = p;
        if (o->dragging) {
            o->UpdateSelection(p, dx, dy);
        } else {
            o->UpdateHover();
        }
        o->Update();
        return 0;
    }
    case WM_LBUTTONDOWN:
        o->anchor = o->cur = {(short)LOWORD(l), (short)HIWORD(l)};
        o->dragging = true;
        o->sel = {o->anchor.x, o->anchor.y, o->anchor.x + 1, o->anchor.y + 1};
        SetCapture(h);
        return 0;
    case WM_LBUTTONUP: {
        if (!o->dragging) return 0;
        o->dragging = false;
        ReleaseCapture();
        bool click = std::abs(o->cur.x - o->anchor.x) < 4 && std::abs(o->cur.y - o->anchor.y) < 4;
        RECT chosen{};
        bool valid = false;
        if (click && o->hasHover) {
            chosen = o->hover;
            valid = (chosen.right - chosen.left >= 16 && chosen.bottom - chosen.top >= 16);
        } else if (!click) {
            chosen = o->sel;
            valid = (chosen.right - chosen.left >= 16 && chosen.bottom - chosen.top >= 16);
        }
        if (o->multiMode && GetKeyState(VK_MENU) < 0) {
            if (valid && o->pinned.size() < kMaxMultiRegions) {
                o->pinned.push_back(chosen);
                o->UpdateHover();
                o->RepaintAll();
            } else {
                o->UpdateHover();
                o->Update();
            }
            return 0;
        }
        if (o->multiMode && !o->pinned.empty()) {
            if (valid && o->pinned.size() < kMaxMultiRegions) o->pinned.push_back(chosen);
            o->FinishMulti(true);
            return 0;
        }
        if (click && o->hasHover) o->Finish(true, o->hover);
        else o->Finish(!click, o->sel);
        return 0;
    }
    case WM_RBUTTONDOWN:
        if (o->dragging) {
            ReleaseCapture();
            o->dragging = false;
            o->UpdateHover();
            o->Update();
        } else if (o->multiMode && !o->pinned.empty()) {
            o->pinned.pop_back();
            o->UpdateHover();
            o->RepaintAll();
        } else {
            o->Finish(false, {});
        }
        return 0;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        if (w == VK_ESCAPE || w == VK_F4) o->Finish(false, {});
        else if (w == VK_BACK && !o->dragging && o->multiMode && !o->pinned.empty()) {
            o->pinned.pop_back();
            o->UpdateHover();
            o->RepaintAll();
        } else if ((w == VK_RETURN || (w == VK_SPACE && o->multiMode && !o->pinned.empty())) && !o->dragging) {
            if (o->multiMode && !o->pinned.empty()) {
                o->FinishMulti(true);
            } else {
                RECT r{0, 0, o->W, o->H};
                o->Finish(true, o->hasHover ? o->hover : r);
            }
        } else if (w == VK_LEFT || w == VK_RIGHT || w == VK_UP || w == VK_DOWN) {
            int step = GetKeyState(VK_SHIFT) < 0 ? 10 : 1;
            int dx = w == VK_LEFT ? -step : w == VK_RIGHT ? step : 0;
            int dy = w == VK_UP ? -step : w == VK_DOWN ? step : 0;
            POINT c;
            GetCursorPos(&c);
            SetCursorPos(c.x + dx, c.y + dy);
        } else if (o->dragging && (w == VK_SHIFT || w == VK_MENU)) {
            o->UpdateSelection(o->cur, 0, 0);
            o->Update();
        }
        return 0;
    case WM_CAPTURECHANGED:
        if ((HWND)l != h && o->dragging) {
            o->dragging = false;
            o->UpdateHover();
            o->Update();
        }
        return 0;
    case WM_CLOSE:
        o->Finish(false, {});
        return 0;
    case WM_DESTROY:
        o->done = true;
        return 0;
    case WM_KEYUP:
    case WM_SYSKEYUP:
        if (o->dragging && (w == VK_SHIFT || w == VK_MENU)) {
            o->UpdateSelection(o->cur, 0, 0);
            o->Update();
        }
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

const wchar_t* RegisterOverlayClass() {
    static const wchar_t* name = L"ZipshotOverlay";
    static bool reg = false;
    if (!reg) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = OverlayProc;
        wc.hInstance = g_inst;
        wc.lpszClassName = name;
        RegisterClassW(&wc);
        reg = true;
    }
    return name;
}

}  // namespace

bool SelectRegionsImpl(const Image& screen, RECT vs, std::vector<RECT>& out, bool forRecording, bool multiMode) {
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    Overlay o;
    o.forRecording = forRecording;
    o.multiMode = multiMode;
    if (!o.Init(screen, vs)) return false;
    GetCursorPos(&o.cur);
    o.cur.x -= vs.left;
    o.cur.y -= vs.top;
    o.UpdateHover();
    o.hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, RegisterOverlayClass(), L"Zipshot", WS_POPUP, vs.left, vs.top,
                             o.W, o.H, nullptr, nullptr, g_inst, &o);
    if (!o.hwnd) return false;
    o.lastDirty = o.DirtyRects();
    ShowCaptureWindow(o.hwnd);
    UpdateWindow(o.hwnd);
    QueryPerformanceCounter(&t1);
    Log(L"overlay: shown in %.1f ms", (t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart);
    MSG msg;
    while (!o.done && IsWindow(o.hwnd)) {
        int r = GetMessageW(&msg, nullptr, 0, 0);
        if (r <= 0) {
            if (r == 0) PostQuitMessage((int)msg.wParam);
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (IsWindow(o.hwnd)) DestroyWindow(o.hwnd);
    out = std::move(o.results);
    return o.ok && !out.empty();
}

bool SelectRegions(const Image& screen, RECT vs, std::vector<RECT>& out, bool forRecording) {
    return SelectRegionsImpl(screen, vs, out, forRecording, forRecording);
}

bool SelectRegion(const Image& screen, RECT vs, RECT& out, bool forRecording) {
    std::vector<RECT> all;
    if (!SelectRegionsImpl(screen, vs, all, forRecording, false)) return false;
    out = all.front();
    return true;
}

bool DumpOverlayTest(const Image& screen, RECT vs, POINT cursor, RECT sel, const std::wstring& outPng) {
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    Overlay o;
    if (!o.Init(screen, vs)) return false;
    QueryPerformanceCounter(&t1);
    Log(L"overlay test: init %.1f ms", (t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart);
    o.cur = cursor;
    if (sel.right > sel.left) {
        o.dragging = true;
        o.sel = sel;
    } else {
        o.UpdateHover();
    }
    o.Compose({0, 0, o.W, o.H});
    GdiFlush();
    Image img;
    img.w = o.W;
    img.h = o.H;
    img.px.resize((size_t)o.W * o.H);
    BITMAP bm;
    GetObject(o.bmBack, sizeof(bm), &bm);
    memcpy(img.px.data(), bm.bmBits, img.px.size() * 4);
    return EncodeImage(img, outPng, false);
}
