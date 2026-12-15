#include "tools.h"
#include <bcrypt.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <roapi.h>
#include <robuffer.h>
#include <shellapi.h>
#include <windows.graphics.imaging.h>
#include <windows.media.ocr.h>
#include <windows.storage.streams.h>
#include <wrl/client.h>
#include <wrl/implements.h>
#include <wrl/wrappers/corewrappers.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <set>
#include <thread>

#include "ReadBarcode.h"

extern "C" {
#include "../third_party/qrcodegen/qrcodegen.h"
}

using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Wrappers::HStringReference;

namespace tools {
namespace {

constexpr COLORREF kDarkBg = RGB(32, 33, 36);
constexpr COLORREF kPanelBg = RGB(42, 44, 48);
constexpr COLORREF kEditBg = RGB(24, 25, 28);
constexpr COLORREF kBtnBg = RGB(56, 58, 64);
constexpr COLORREF kBtnHot = RGB(70, 73, 82);
constexpr COLORREF kAccent = RGB(0, 138, 255);
constexpr COLORREF kAccentHot = RGB(26, 154, 255);
constexpr COLORREF kGreen = RGB(42, 152, 82);
constexpr COLORREF kRed = RGB(210, 62, 62);
constexpr COLORREF kText = RGB(236, 238, 242);
constexpr COLORREF kMuted = RGB(154, 160, 170);
constexpr COLORREF kBorder = RGB(64, 67, 74);

HBRUSH DarkBgBrush() {
    static HBRUSH b = CreateSolidBrush(kDarkBg);
    return b;
}
HBRUSH EditBgBrush() {
    static HBRUSH b = CreateSolidBrush(kEditBg);
    return b;
}

void ApplyDarkTitleBar(HWND h) {
    BOOL on = TRUE;
    DwmSetWindowAttribute(h, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &on, sizeof(on));
}

HFONT MakeUiFont(int px, int weight = FW_NORMAL, const wchar_t* face = L"Segoe UI") {
    return CreateFontW(-px, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, face);
}

std::wstring Utf8ToWide(const char* data, size_t len) {
    if (!data || !len) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, data, (int)len, nullptr, 0);
    if (n <= 0) {
        n = MultiByteToWideChar(CP_ACP, 0, data, (int)len, nullptr, 0);
        if (n <= 0) return {};
        std::wstring out(n, L'\0');
        MultiByteToWideChar(CP_ACP, 0, data, (int)len, out.data(), n);
        return out;
    }
    std::wstring out(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, data, (int)len, out.data(), n);
    return out;
}

std::string WideToUtf8(const std::wstring& s) {
    if (s.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), out.data(), n, nullptr, nullptr);
    return out;
}

bool IsOpenableUrl(const std::wstring& s) {
    static const wchar_t* kPrefixes[] = {L"https://", L"http://", L"tg://", L"mailto:", L"steam://", L"discord://"};
    for (const wchar_t* p : kPrefixes) {
        size_t len = wcslen(p);
        if (s.size() > len && _wcsnicmp(s.c_str(), p, len) == 0) return true;
    }
    return false;
}

void OpenUrlSafe(const std::wstring& url) {
    if (!IsOpenableUrl(url)) return;
    if (IsProcessElevated()) {
        std::wstring arg = L"\"" + url + L"\"";
        ShellExecuteW(nullptr, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
    } else {
        ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

void DrawFlatButton(const DRAWITEMSTRUCT* dis, bool primary = false) {
    if (!dis) return;
    HDC dc = dis->hDC;
    RECT r = dis->rcItem;
    const bool disabled = (dis->itemState & ODS_DISABLED) != 0;
    const bool pressed = (dis->itemState & ODS_SELECTED) != 0;
    COLORREF bg = disabled ? RGB(42, 44, 48)
                : primary  ? (pressed ? RGB(0, 112, 210) : kAccent)
                           : (pressed ? RGB(46, 48, 54) : kBtnBg);
    HBRUSH br = CreateSolidBrush(bg);
    HPEN pn = CreatePen(PS_SOLID, 1, disabled ? RGB(52, 54, 58) : primary ? kAccentHot : kBorder);
    HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pn);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, 6, 6);
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(br);
    DeleteObject(pn);
    wchar_t txt[128]{};
    GetWindowTextW(dis->hwndItem, txt, (int)std::size(txt));
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, disabled ? kMuted : RGB(255, 255, 255));
    DrawTextW(dc, txt, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
}

bool ReadClipboardImageSimple(Image& out) {
    if (!OpenClipboard(nullptr)) return false;
    bool ok = false;
    if (HANDLE h = GetClipboardData(CF_DIB)) {
        if (auto* bih = (const BITMAPINFOHEADER*)GlobalLock(h)) {
            int w = bih->biWidth;
            int hAbs = std::abs(bih->biHeight);
            if (w > 0 && hAbs > 0 && w <= 16384 && hAbs <= 16384) {
                HDC sdc = GetDC(nullptr);
                void* bits = nullptr;
                HBITMAP dib = CreateDib(w, hAbs, &bits);
                if (dib && bits) {
                    BITMAPINFO dstBi{};
                    dstBi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -hAbs, 1, 32, BI_RGB};
                    const uint8_t* srcBits = (const uint8_t*)bih + bih->biSize;
                    if (bih->biBitCount <= 8) {
                        DWORD colors = bih->biClrUsed ? bih->biClrUsed : (1u << bih->biBitCount);
                        srcBits += colors * 4;
                    } else if (bih->biCompression == BI_BITFIELDS && bih->biSize == sizeof(BITMAPINFOHEADER)) {
                        srcBits += 12;
                    }
                    HDC mdc = CreateCompatibleDC(sdc);
                    HGDIOBJ old = SelectObject(mdc, dib);
                    if (SetDIBitsToDevice(mdc, 0, 0, (DWORD)w, (DWORD)hAbs, 0, 0, 0, (UINT)hAbs,
                                          srcBits, (const BITMAPINFO*)bih, DIB_RGB_COLORS) > 0) {
                        GdiFlush();
                        out.w = w;
                        out.h = hAbs;
                        out.alpha = false;
                        out.px.resize((size_t)w * hAbs);
                        std::memcpy(out.px.data(), bits, out.px.size() * 4);
                        for (uint32_t& p : out.px) p |= 0xFF000000u;
                        ok = true;
                    }
                    SelectObject(mdc, old);
                    DeleteDC(mdc);
                    DeleteObject(dib);
                }
                ReleaseDC(nullptr, sdc);
            }
            GlobalUnlock(h);
        }
    }
    CloseClipboard();
    return ok;
}

bool BrowseImageFile(HWND owner, std::wstring& outPath) {
    wchar_t buf[MAX_PATH * 2]{};
    OPENFILENAMEW ofn{sizeof(ofn)};
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"Images (*.png;*.jpg;*.jpeg;*.bmp;*.webp)\0*.png;*.jpg;*.jpeg;*.bmp;*.webp\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = (DWORD)std::size(buf);
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (!GetOpenFileNameW(&ofn)) return false;
    outPath = buf;
    return true;
}

// ============================================================================
// 1. PURE QR & BARCODE DECODER (ZXing-C++ v2.3.0) & GENERATOR (qrcodegen)
// ============================================================================

void RunZxingPass(const uint8_t* gray, int w, int h, ZXing::Binarizer binarizer,
                  std::set<std::wstring>& seen, std::vector<QrResult>& out) {
    if (!gray || w < 16 || h < 16 || w > 8192 || h > 8192) return;
    ZXing::ImageView view(gray, w, h, ZXing::ImageFormat::Lum);
    ZXing::ReaderOptions opts;
    opts.setTryHarder(true);
    opts.setTryRotate(true);
    opts.setTryInvert(true);
    opts.setTryDownscale(true);
    opts.setBinarizer(binarizer);
    auto barcodes = ZXing::ReadBarcodes(view, opts);
    for (const auto& bc : barcodes) {
        if (!bc.isValid()) continue;
        std::string utf8 = bc.text();
        if (utf8.empty()) continue;
        std::wstring text = Utf8ToWide(utf8.data(), utf8.size());
        if (!text.empty() && seen.insert(text).second) {
            out.push_back({std::move(text), 0, 0});
        }
    }
}

std::vector<uint8_t> PadGray(const std::vector<uint8_t>& src, int w, int h, int pad, uint8_t fill, int& outW, int& outH) {
    outW = w + pad * 2;
    outH = h + pad * 2;
    std::vector<uint8_t> dst((size_t)outW * outH, fill);
    for (int y = 0; y < h; ++y) {
        std::memcpy(dst.data() + (size_t)(y + pad) * outW + pad, src.data() + (size_t)y * w, (size_t)w);
    }
    return dst;
}

std::vector<uint8_t> BilinearUpscaleGray(const std::vector<uint8_t>& src, int w, int h, int factor, int& outW, int& outH) {
    outW = w * factor;
    outH = h * factor;
    std::vector<uint8_t> dst((size_t)outW * outH);
    const double inv = 1.0 / factor;
    for (int y = 0; y < outH; ++y) {
        double fy = (y + 0.5) * inv - 0.5;
        int y0 = std::clamp((int)std::floor(fy), 0, h - 1);
        int y1 = std::min(h - 1, y0 + 1);
        double wy = std::clamp(fy - y0, 0.0, 1.0);
        const uint8_t* r0 = src.data() + (size_t)y0 * w;
        const uint8_t* r1 = src.data() + (size_t)y1 * w;
        uint8_t* drow = dst.data() + (size_t)y * outW;
        for (int x = 0; x < outW; ++x) {
            double fx = (x + 0.5) * inv - 0.5;
            int x0 = std::clamp((int)std::floor(fx), 0, w - 1);
            int x1 = std::min(w - 1, x0 + 1);
            double wx = std::clamp(fx - x0, 0.0, 1.0);
            double top = r0[x0] * (1.0 - wx) + r0[x1] * wx;
            double bot = r1[x0] * (1.0 - wx) + r1[x1] * wx;
            drow[x] = (uint8_t)std::clamp((int)std::lround(top * (1.0 - wy) + bot * wy), 0, 255);
        }
    }
    return dst;
}

std::vector<uint8_t> SharpenGray(const std::vector<uint8_t>& src, int w, int h) {
    std::vector<uint8_t> dst = src;
    for (int y = 1; y < h - 1; ++y) {
        const uint8_t* up = src.data() + (size_t)(y - 1) * w;
        const uint8_t* cur = src.data() + (size_t)y * w;
        const uint8_t* dn = src.data() + (size_t)(y + 1) * w;
        uint8_t* out = dst.data() + (size_t)y * w;
        for (int x = 1; x < w - 1; ++x) {
            int val = 5 * cur[x] - up[x] - dn[x] - cur[x - 1] - cur[x + 1];
            out[x] = (uint8_t)std::clamp(val, 0, 255);
        }
    }
    return dst;
}

}  // namespace

std::vector<QrResult> DecodeQrFromImage(const Image& img) {
    std::vector<QrResult> results;
    if (img.empty() || img.px.size() < (size_t)img.w * img.h) return results;

    std::vector<uint8_t> gray((size_t)img.w * img.h);
    for (size_t i = 0; i < gray.size(); ++i) {
        uint32_t p = img.px[i];
        uint32_t r = (p >> 16) & 255, g = (p >> 8) & 255, b = p & 255;
        gray[i] = (uint8_t)((r * 77 + g * 150 + b * 29) >> 8);
    }

    std::set<std::wstring> seen;
    int pw = 0, ph = 0;
    // Pass 1: native resolution + quiet zone padding, LocalAverage binarizer (best for normal, rounded, logo, & dark QR).
    auto padded = PadGray(gray, img.w, img.h, 16, 255, pw, ph);
    RunZxingPass(padded.data(), pw, ph, ZXing::Binarizer::LocalAverage, seen, results);

    // Pass 2: GlobalHistogram binarizer (handles low-contrast / colored / stylized QR codes).
    if (results.empty()) {
        RunZxingPass(padded.data(), pw, ph, ZXing::Binarizer::GlobalHistogram, seen, results);
    }

    // Pass 3: 2x bilinear upscale + sharpen (handles blurry scrcpy/phone-mirror, small, and dotted QR codes).
    if (results.empty() && img.w <= 2048 && img.h <= 2048) {
        int uw = 0, uh = 0;
        auto up = BilinearUpscaleGray(gray, img.w, img.h, 2, uw, uh);
        auto sharp = SharpenGray(up, uw, uh);
        auto upPad = PadGray(sharp, uw, uh, 24, 255, pw, ph);
        RunZxingPass(upPad.data(), pw, ph, ZXing::Binarizer::LocalAverage, seen, results);
        if (results.empty()) {
            RunZxingPass(upPad.data(), pw, ph, ZXing::Binarizer::GlobalHistogram, seen, results);
        }
    }

    // Pass 4: 3x bilinear upscale + sharpen for very tiny QR codes (< 600px).
    if (results.empty() && img.w <= 600 && img.h <= 600) {
        int uw = 0, uh = 0;
        auto up = BilinearUpscaleGray(gray, img.w, img.h, 3, uw, uh);
        auto sharp = SharpenGray(up, uw, uh);
        auto upPad = PadGray(sharp, uw, uh, 32, 255, pw, ph);
        RunZxingPass(upPad.data(), pw, ph, ZXing::Binarizer::LocalAverage, seen, results);
        if (results.empty()) {
            RunZxingPass(upPad.data(), pw, ph, ZXing::Binarizer::GlobalHistogram, seen, results);
        }
    }
    return results;
}

bool GenerateQrImage(const std::wstring& text, int scale, int border, Image& out) {
    if (text.empty()) return false;
    std::string utf8 = WideToUtf8(text);
    if (utf8.empty() || utf8.size() > 2900) return false;
    uint8_t tempBuf[qrcodegen_BUFFER_LEN_MAX]{};
    uint8_t qrBuf[qrcodegen_BUFFER_LEN_MAX]{};
    if (!qrcodegen_encodeText(utf8.c_str(), tempBuf, qrBuf, qrcodegen_Ecc_MEDIUM,
                              qrcodegen_VERSION_MIN, qrcodegen_VERSION_MAX, qrcodegen_Mask_AUTO, true)) {
        return false;
    }
    const int size = qrcodegen_getSize(qrBuf);
    const int s = std::clamp(scale, 1, 32);
    const int b = std::clamp(border, 1, 16);
    const int dim = (size + b * 2) * s;
    out.w = dim;
    out.h = dim;
    out.alpha = false;
    out.px.assign((size_t)dim * dim, 0xFFFFFFFFu);
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            if (!qrcodegen_getModule(qrBuf, x, y)) continue;
            int px0 = (x + b) * s;
            int py0 = (y + b) * s;
            for (int dy = 0; dy < s; ++dy) {
                uint32_t* row = out.px.data() + (size_t)(py0 + dy) * dim + px0;
                for (int dx = 0; dx < s; ++dx) row[dx] = 0xFF000000u;
            }
        }
    }
    return true;
}

// ============================================================================
// 2. PURE OFFLINE WINDOWS OCR (Windows.Media.Ocr WinRT ABI)
// ============================================================================

namespace {

using OcrAsyncOp = ABI::Windows::Foundation::IAsyncOperation<ABI::Windows::Media::Ocr::OcrResult*>;
using OcrCompletedHandler = ABI::Windows::Foundation::IAsyncOperationCompletedHandler<ABI::Windows::Media::Ocr::OcrResult*>;

class OcrWaitHandler : public Microsoft::WRL::RuntimeClass<
                           Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                           OcrCompletedHandler> {
public:
    explicit OcrWaitHandler(HANDLE ev) : ev_(ev) {}
    HRESULT STDMETHODCALLTYPE Invoke(OcrAsyncOp*, ABI::Windows::Foundation::AsyncStatus) override {
        if (ev_) SetEvent(ev_);
        return S_OK;
    }
private:
    HANDLE ev_ = nullptr;
};

}  // namespace

bool RecognizeTextFromImage(const Image& img, std::wstring& outText, std::wstring& outError) {
    outText.clear();
    outError.clear();
    if (img.empty() || img.px.size() < (size_t)img.w * img.h) {
        outError = Tr(L"Пустое изображение", L"Empty image");
        return false;
    }

    const HRESULT roHr = RoInitialize(RO_INIT_MULTITHREADED);
    const bool needUninit = SUCCEEDED(roHr);

    auto cleanup = [&] {
        if (needUninit) RoUninitialize();
    };

    // Create OcrEngine from user profile languages (automatically supports RU + EN if installed).
    ComPtr<ABI::Windows::Media::Ocr::IOcrEngineStatics> ocrStatics;
    HRESULT hr = RoGetActivationFactory(
        HStringReference(RuntimeClass_Windows_Media_Ocr_OcrEngine).Get(),
        IID_PPV_ARGS(&ocrStatics));
    if (FAILED(hr) || !ocrStatics) {
        outError = Tr(L"Windows OCR недоступен в этой системе", L"Windows OCR is unavailable on this system");
        cleanup();
        return false;
    }

    ComPtr<ABI::Windows::Media::Ocr::IOcrEngine> engine;
    hr = ocrStatics->TryCreateFromUserProfileLanguages(&engine);
    if (FAILED(hr) || !engine) {
        outError = Tr(L"Не установлены языковые пакеты Windows OCR", L"No Windows OCR language packs are installed");
        cleanup();
        return false;
    }

    // Create WinRT IBuffer and copy BGRA pixels into it.
    ComPtr<ABI::Windows::Storage::Streams::IBufferFactory> bufFactory;
    hr = RoGetActivationFactory(
        HStringReference(RuntimeClass_Windows_Storage_Streams_Buffer).Get(),
        IID_PPV_ARGS(&bufFactory));
    if (FAILED(hr) || !bufFactory) {
        outError = Tr(L"Ошибка создания буфера WinRT", L"Failed to create WinRT buffer");
        cleanup();
        return false;
    }

    const UINT32 byteCount = (UINT32)(img.px.size() * 4);
    ComPtr<ABI::Windows::Storage::Streams::IBuffer> buffer;
    hr = bufFactory->Create(byteCount, &buffer);
    if (FAILED(hr) || !buffer) {
        outError = Tr(L"Не удалось выделить буфер изображения", L"Failed to allocate image buffer");
        cleanup();
        return false;
    }
    buffer->put_Length(byteCount);

    ComPtr<Windows::Storage::Streams::IBufferByteAccess> byteAccess;
    hr = buffer.As(&byteAccess);
    BYTE* dstBytes = nullptr;
    if (FAILED(hr) || !byteAccess || FAILED(byteAccess->Buffer(&dstBytes)) || !dstBytes) {
        outError = Tr(L"Ошибка доступа к буферу изображения", L"Failed to access image buffer");
        cleanup();
        return false;
    }
    std::memcpy(dstBytes, img.px.data(), byteCount);

    // Build SoftwareBitmap (Bgra8).
    ComPtr<ABI::Windows::Graphics::Imaging::ISoftwareBitmapStatics> bmpStatics;
    hr = RoGetActivationFactory(
        HStringReference(RuntimeClass_Windows_Graphics_Imaging_SoftwareBitmap).Get(),
        IID_PPV_ARGS(&bmpStatics));
    if (FAILED(hr) || !bmpStatics) {
        outError = Tr(L"SoftwareBitmap недоступен", L"SoftwareBitmap unavailable");
        cleanup();
        return false;
    }

    ComPtr<ABI::Windows::Graphics::Imaging::ISoftwareBitmap> sbmp;
    hr = bmpStatics->CreateCopyFromBuffer(
        buffer.Get(),
        ABI::Windows::Graphics::Imaging::BitmapPixelFormat_Bgra8,
        img.w, img.h, &sbmp);
    if (FAILED(hr) || !sbmp) {
        outError = Tr(L"Ошибка создания SoftwareBitmap", L"Failed to create SoftwareBitmap");
        cleanup();
        return false;
    }

    ComPtr<OcrAsyncOp> op;
    hr = engine->RecognizeAsync(sbmp.Get(), &op);
    if (FAILED(hr) || !op) {
        outError = Tr(L"Ошибка запуска Windows OCR", L"Failed to start Windows OCR");
        cleanup();
        return false;
    }

    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    auto handler = Microsoft::WRL::Make<OcrWaitHandler>(ev);
    hr = op->put_Completed(handler.Get());
    if (FAILED(hr)) {
        CloseHandle(ev);
        outError = Tr(L"Ошибка ожидания Windows OCR", L"Failed to await Windows OCR");
        cleanup();
        return false;
    }
    DWORD waitRes = WaitForSingleObject(ev, 15000);
    CloseHandle(ev);
    if (waitRes != WAIT_OBJECT_0) {
        outError = Tr(L"Превышено время ожидания OCR", L"OCR timed out");
        cleanup();
        return false;
    }

    ComPtr<ABI::Windows::Media::Ocr::IOcrResult> res;
    hr = op->GetResults(&res);
    if (FAILED(hr) || !res) {
        outError = Tr(L"Не удалось получить результат OCR", L"Failed to get OCR result");
        cleanup();
        return false;
    }

    // Prefer line-by-line assembly so line breaks are preserved cleanly.
    ComPtr<ABI::Windows::Foundation::Collections::IVectorView<ABI::Windows::Media::Ocr::OcrLine*>> lines;
    if (SUCCEEDED(res->get_Lines(&lines)) && lines) {
        UINT32 count = 0;
        lines->get_Size(&count);
        for (UINT32 i = 0; i < count; ++i) {
            ComPtr<ABI::Windows::Media::Ocr::IOcrLine> line;
            if (SUCCEEDED(lines->GetAt(i, &line)) && line) {
                HSTRING hstr = nullptr;
                if (SUCCEEDED(line->get_Text(&hstr)) && hstr) {
                    UINT32 slen = 0;
                    const wchar_t* raw = WindowsGetStringRawBuffer(hstr, &slen);
                    if (raw && slen > 0) {
                        if (!outText.empty()) outText += L"\r\n";
                        outText.append(raw, slen);
                    }
                    WindowsDeleteString(hstr);
                }
            }
        }
    }
    if (outText.empty()) {
        HSTRING hstr = nullptr;
        if (SUCCEEDED(res->get_Text(&hstr)) && hstr) {
            UINT32 slen = 0;
            const wchar_t* raw = WindowsGetStringRawBuffer(hstr, &slen);
            if (raw && slen > 0) outText.assign(raw, slen);
            WindowsDeleteString(hstr);
        }
    }

    cleanup();
    return true;
}

// ============================================================================
// 3. PURE FILE HASHING (Windows CNG bcrypt: MD5 / SHA-1 / SHA-256)
// ============================================================================

namespace {

struct CngHash {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    std::vector<uint8_t> objBuf;
    DWORD hashLen = 0;

    bool Init(LPCWSTR algId) {
        if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, algId, nullptr, 0))) return false;
        DWORD objLen = 0, cb = 0;
        if (!BCRYPT_SUCCESS(BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, (PUCHAR)&objLen, sizeof(objLen), &cb, 0))) return false;
        if (!BCRYPT_SUCCESS(BCryptGetProperty(alg, BCRYPT_HASH_LENGTH, (PUCHAR)&hashLen, sizeof(hashLen), &cb, 0))) return false;
        objBuf.resize(objLen);
        return BCRYPT_SUCCESS(BCryptCreateHash(alg, &hash, objBuf.data(), objLen, nullptr, 0, 0));
    }
    void Update(const uint8_t* data, DWORD len) {
        if (hash && len) BCryptHashData(hash, (PUCHAR)data, len, 0);
    }
    std::wstring FinishHex() {
        if (!hash || !hashLen) return {};
        std::vector<uint8_t> digest(hashLen);
        if (!BCRYPT_SUCCESS(BCryptFinishHash(hash, digest.data(), hashLen, 0))) return {};
        static const wchar_t kHex[] = L"0123456789abcdef";
        std::wstring out;
        out.reserve(hashLen * 2);
        for (uint8_t b : digest) {
            out.push_back(kHex[b >> 4]);
            out.push_back(kHex[b & 15]);
        }
        return out;
    }
    ~CngHash() {
        if (hash) BCryptDestroyHash(hash);
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    }
};

}  // namespace

bool ComputeFileHashes(const std::wstring& path, FileHashes& out, std::wstring& outError) {
    out = {};
    outError.clear();
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        outError = Tr(L"Не удалось открыть файл", L"Could not open file");
        return false;
    }
    CngHash md5, sha1, sha256;
    if (!md5.Init(BCRYPT_MD5_ALGORITHM) || !sha1.Init(BCRYPT_SHA1_ALGORITHM) || !sha256.Init(BCRYPT_SHA256_ALGORITHM)) {
        CloseHandle(f);
        outError = Tr(L"Ошибка инициализации CNG bcrypt", L"Failed to initialize CNG bcrypt");
        return false;
    }
    std::vector<uint8_t> buf(256 * 1024);
    DWORD rd = 0;
    while (ReadFile(f, buf.data(), (DWORD)buf.size(), &rd, nullptr) && rd > 0) {
        md5.Update(buf.data(), rd);
        sha1.Update(buf.data(), rd);
        sha256.Update(buf.data(), rd);
    }
    CloseHandle(f);
    out.md5 = md5.FinishHex();
    out.sha1 = sha1.FinishHex();
    out.sha256 = sha256.FinishHex();
    return !out.sha256.empty();
}

// ============================================================================
// 4. INTERACTIVE QR CODE STUDIO (Scanner + Live Generator)
// ============================================================================

namespace {

struct QrStudioState {
    HWND hwnd = nullptr;
    HWND edit = nullptr;
    HWND status = nullptr;
    HWND btnScanScreen = nullptr, btnScanClip = nullptr, btnScanFile = nullptr;
    HWND btnCopyText = nullptr, btnOpenUrl = nullptr, btnCopyQr = nullptr, btnSaveQr = nullptr;
    HFONT font = nullptr, fontBold = nullptr;
    Image qrImg;
    HBITMAP qrBmp = nullptr;
    RECT previewRect{};
};

QrStudioState* g_qrWnd = nullptr;

enum : UINT {
    ID_QR_EDIT = 1001,
    ID_QR_SCAN_SCREEN = 1002,
    ID_QR_SCAN_CLIP = 1003,
    ID_QR_SCAN_FILE = 1004,
    ID_QR_COPY_TEXT = 1005,
    ID_QR_OPEN_URL = 1006,
    ID_QR_COPY_IMG = 1007,
    ID_QR_SAVE_PNG = 1008,
};

void QrRefreshPreview(QrStudioState* st) {
    if (!st || !st->edit) return;
    int len = GetWindowTextLengthW(st->edit);
    std::wstring text(len, L'\0');
    if (len > 0) GetWindowTextW(st->edit, text.data(), len + 1);

    if (st->qrBmp) { DeleteObject(st->qrBmp); st->qrBmp = nullptr; }
    st->qrImg = {};

    std::wstring trimmed = text;
    while (!trimmed.empty() && (trimmed.front() == L' ' || trimmed.front() == L'\r' || trimmed.front() == L'\n')) trimmed.erase(trimmed.begin());
    while (!trimmed.empty() && (trimmed.back() == L' ' || trimmed.back() == L'\r' || trimmed.back() == L'\n')) trimmed.pop_back();
    EnableWindow(st->btnOpenUrl, IsOpenableUrl(trimmed) ? TRUE : FALSE);
    EnableWindow(st->btnCopyText, !text.empty() ? TRUE : FALSE);

    if (!text.empty() && GenerateQrImage(text, 8, 4, st->qrImg)) {
        void* bits = nullptr;
        st->qrBmp = CreateDib(st->qrImg.w, st->qrImg.h, &bits);
        if (st->qrBmp && bits) std::memcpy(bits, st->qrImg.px.data(), st->qrImg.px.size() * 4);
    }
    EnableWindow(st->btnCopyQr, st->qrBmp != nullptr ? TRUE : FALSE);
    EnableWindow(st->btnSaveQr, st->qrBmp != nullptr ? TRUE : FALSE);
    InvalidateRect(st->hwnd, &st->previewRect, FALSE);
}

void QrApplyDecoded(QrStudioState* st, const std::vector<QrResult>& results, const wchar_t* sourceLabel) {
    if (!st) return;
    if (results.empty()) {
        SetWindowTextW(st->status, Tr(L"QR-код не найден — попробуйте выделить область точнее",
                                      L"No QR code found — try selecting a tighter region"));
        PlayUiSound(S_Error);
        return;
    }
    std::wstring combined;
    for (size_t i = 0; i < results.size(); ++i) {
        if (i > 0) combined += L"\r\n---\r\n";
        combined += results[i].text;
    }
    SetWindowTextW(st->edit, combined.c_str());
    CopyTextToClipboard(results.front().text);
    wchar_t msg[160];
    swprintf_s(msg, Tr(L"%s: найдено %zu QR (скопировано в буфер)", L"%s: found %zu QR (copied to clipboard)"),
               sourceLabel, results.size());
    SetWindowTextW(st->status, msg);
    PlayUiSound(S_TaskDone);
    QrRefreshPreview(st);
}

LRESULT CALLBACK QrStudioProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto* st = (QrStudioState*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (m) {
    case WM_NCCREATE:
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW*)l)->lpCreateParams);
        return TRUE;
    case WM_CTLCOLORDLG:
    case WM_CTLCOLORSTATIC:
        SetBkColor((HDC)w, kDarkBg);
        SetTextColor((HDC)w, kText);
        return (LRESULT)DarkBgBrush();
    case WM_CTLCOLOREDIT:
        SetBkColor((HDC)w, kEditBg);
        SetTextColor((HDC)w, kText);
        return (LRESULT)EditBgBrush();
    case WM_DRAWITEM: {
        auto* dis = (const DRAWITEMSTRUCT*)l;
        bool primary = dis->CtlID == ID_QR_SCAN_SCREEN || dis->CtlID == ID_QR_OPEN_URL;
        DrawFlatButton(dis, primary);
        return TRUE;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        FillRect(dc, &rc, DarkBgBrush());
        if (st) {
            RECT pr = st->previewRect;
            HBRUSH pbr = CreateSolidBrush(kPanelBg);
            HPEN ppn = CreatePen(PS_SOLID, 1, kBorder);
            HGDIOBJ ob = SelectObject(dc, pbr), op = SelectObject(dc, ppn);
            RoundRect(dc, pr.left, pr.top, pr.right, pr.bottom, 8, 8);
            SelectObject(dc, ob);
            SelectObject(dc, op);
            DeleteObject(pbr);
            DeleteObject(ppn);

            if (st->qrBmp && !st->qrImg.empty()) {
                int pad = 10;
                int avail = std::min((int)(pr.right - pr.left) - pad * 2, (int)(pr.bottom - pr.top) - pad * 2);
                int dx = pr.left + ((pr.right - pr.left) - avail) / 2;
                int dy = pr.top + ((pr.bottom - pr.top) - avail) / 2;
                HDC mdc = CreateCompatibleDC(dc);
                HGDIOBJ old = SelectObject(mdc, st->qrBmp);
                SetStretchBltMode(dc, COLORONCOLOR);  // crisp nearest-neighbor QR pixels!
                StretchBlt(dc, dx, dy, avail, avail, mdc, 0, 0, st->qrImg.w, st->qrImg.h, SRCCOPY);
                SelectObject(mdc, old);
                DeleteDC(mdc);
            } else {
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, kMuted);
                HGDIOBJ of = SelectObject(dc, st->font);
                DrawTextW(dc, Tr(L"Введите текст\nдля генерации QR", L"Type text to\ngenerate QR"), -1, &pr,
                          DT_CENTER | DT_VCENTER | DT_WORDBREAK);
                SelectObject(dc, of);
            }
        }
        EndPaint(h, &ps);
        return 0;
    }
    case WM_COMMAND: {
        if (!st) break;
        UINT id = LOWORD(w), code = HIWORD(w);
        if (id == ID_QR_EDIT && code == EN_CHANGE) {
            QrRefreshPreview(st);
            return 0;
        }
        if (id == ID_QR_SCAN_SCREEN) {
            ShowWindow(h, SW_HIDE);
            Sleep(160);
            RECT vs = VirtualScreen();
            Image screen = CaptureRect(vs, false);
            RECT sel{};
            bool ok = SelectRegion(screen, vs, sel, false);
            ShowWindow(h, SW_SHOW);
            SetForegroundWindow(h);
            if (ok) {
                OffsetRect(&sel, -vs.left, -vs.top);
                Image crop = screen.crop(sel);
                auto res = DecodeQrFromImage(crop);
                QrApplyDecoded(st, res, Tr(L"Экран", L"Screen"));
            }
            return 0;
        }
        if (id == ID_QR_SCAN_CLIP) {
            Image clip;
            if (!ReadClipboardImageSimple(clip)) {
                SetWindowTextW(st->status, Tr(L"В буфере нет изображения", L"No image in clipboard"));
                PlayUiSound(S_Error);
            } else {
                auto res = DecodeQrFromImage(clip);
                QrApplyDecoded(st, res, Tr(L"Буфер", L"Clipboard"));
            }
            return 0;
        }
        if (id == ID_QR_SCAN_FILE) {
            std::wstring path;
            if (BrowseImageFile(h, path)) {
                Image img;
                if (LoadImageFile(path, img)) {
                    auto res = DecodeQrFromImage(img);
                    QrApplyDecoded(st, res, Tr(L"Файл", L"File"));
                } else {
                    SetWindowTextW(st->status, Tr(L"Не удалось открыть изображение", L"Failed to load image"));
                    PlayUiSound(S_Error);
                }
            }
            return 0;
        }
        if (id == ID_QR_COPY_TEXT) {
            int len = GetWindowTextLengthW(st->edit);
            std::wstring text(len, L'\0');
            if (len > 0) {
                GetWindowTextW(st->edit, text.data(), len + 1);
                CopyTextToClipboard(text);
                SetWindowTextW(st->status, Tr(L"Текст скопирован в буфер", L"Text copied to clipboard"));
                PlayUiSound(S_Capture);
            }
            return 0;
        }
        if (id == ID_QR_OPEN_URL) {
            int len = GetWindowTextLengthW(st->edit);
            std::wstring text(len, L'\0');
            if (len > 0) {
                GetWindowTextW(st->edit, text.data(), len + 1);
                // Extract first line if multi-line.
                size_t nl = text.find_first_of(L"\r\n");
                if (nl != std::wstring::npos) text.resize(nl);
                while (!text.empty() && text.front() == L' ') text.erase(text.begin());
                while (!text.empty() && text.back() == L' ') text.pop_back();
                OpenUrlSafe(text);
            }
            return 0;
        }
        if (id == ID_QR_COPY_IMG && !st->qrImg.empty()) {
            CopyImageToClipboard(st->qrImg);
            SetWindowTextW(st->status, Tr(L"QR-картинка скопирована в буфер", L"QR image copied to clipboard"));
            PlayUiSound(S_Capture);
            return 0;
        }
        if (id == ID_QR_SAVE_PNG && !st->qrImg.empty()) {
            std::wstring path = NewOutputPath(L"png");
            if (EncodeImage(st->qrImg, path, false)) {
                CopyFileToClipboard(path);
                MainWindowNotifyCapture(path);
                ShowToast(std::make_shared<Image>(st->qrImg), path, Tr(L"QR-код сохранён", L"QR code saved"));
                SetWindowTextW(st->status, Tr(L"Сохранено в папку скриншотов", L"Saved to screenshots folder"));
                PlayUiSound(S_TaskDone);
            }
            return 0;
        }
        break;
    }
    case WM_KEYDOWN:
        if (w == VK_ESCAPE) { DestroyWindow(h); return 0; }
        break;
    case WM_DESTROY:
        if (st) {
            if (st->qrBmp) DeleteObject(st->qrBmp);
            if (st->font) DeleteObject(st->font);
            if (st->fontBold) DeleteObject(st->fontBold);
            if (g_qrWnd == st) g_qrWnd = nullptr;
            delete st;
        }
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

QrStudioState* EnsureQrStudio() {
    if (g_qrWnd && IsWindow(g_qrWnd->hwnd)) {
        ShowWindow(g_qrWnd->hwnd, SW_RESTORE);
        SetForegroundWindow(g_qrWnd->hwnd);
        return g_qrWnd;
    }
    static bool reg = false;
    if (!reg) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = QrStudioProc;
        wc.hInstance = g_inst;
        wc.hIcon = g_icon;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"ZipshotQrStudio";
        RegisterClassW(&wc);
        reg = true;
    }
    auto* st = new QrStudioState();
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT wr{0, 0, 664, 342};
    AdjustWindowRectEx(&wr, style, FALSE, 0);
    const int W = wr.right - wr.left, H = wr.bottom - wr.top;
    int sx = (GetSystemMetrics(SM_CXSCREEN) - W) / 2;
    int sy = (GetSystemMetrics(SM_CYSCREEN) - H) / 2;
    st->hwnd = CreateWindowExW(0, L"ZipshotQrStudio", Tr(L"Zipshot — QR-коды (Сканер и Генератор)", L"Zipshot — QR Code Scanner & Generator"),
                               style, sx, sy, W, H, nullptr, nullptr, g_inst, st);
    if (!st->hwnd) { delete st; return nullptr; }
    ApplyDarkTitleBar(st->hwnd);
    st->font = MakeUiFont(14);
    st->fontBold = MakeUiFont(14, FW_SEMIBOLD);

    auto mkBtn = [&](int x, int y, int w, int h, UINT id, const wchar_t* label) {
        HWND b = CreateWindowExW(0, L"BUTTON", label, WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                 x, y, w, h, st->hwnd, (HMENU)(UINT_PTR)id, g_inst, nullptr);
        SendMessageW(b, WM_SETFONT, (WPARAM)st->fontBold, TRUE);
        return b;
    };

    // Top action row: scan triggers
    st->btnScanScreen = mkBtn(16, 14, 185, 32, ID_QR_SCAN_SCREEN, Tr(L"Сканировать с экрана", L"Scan from screen"));
    st->btnScanClip = mkBtn(210, 14, 130, 32, ID_QR_SCAN_CLIP, Tr(L"Из буфера", L"From clipboard"));
    st->btnScanFile = mkBtn(348, 14, 115, 32, ID_QR_SCAN_FILE, Tr(L"Из файла...", L"From file..."));

    // Left: editable text / decoded payload
    st->edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                               WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN,
                               16, 58, 390, 200, st->hwnd, (HMENU)(UINT_PTR)ID_QR_EDIT, g_inst, nullptr);
    SendMessageW(st->edit, WM_SETFONT, (WPARAM)st->font, TRUE);

    // Right: live QR preview box
    st->previewRect = {422, 58, 646, 282};

    // Bottom buttons
    st->btnCopyText = mkBtn(16, 268, 140, 30, ID_QR_COPY_TEXT, Tr(L"Копировать текст", L"Copy text"));
    st->btnOpenUrl = mkBtn(164, 268, 150, 30, ID_QR_OPEN_URL, Tr(L"Открыть ссылку", L"Open link"));
    st->btnCopyQr = mkBtn(422, 290, 108, 30, ID_QR_COPY_IMG, Tr(L"Копировать QR", L"Copy QR"));
    st->btnSaveQr = mkBtn(538, 290, 108, 30, ID_QR_SAVE_PNG, Tr(L"Сохранить PNG", L"Save PNG"));

    st->status = CreateWindowExW(0, L"STATIC", Tr(L"Готов — сканируйте QR с экрана или введите текст",
                                                  L"Ready — scan a QR code or enter text to generate"),
                                 WS_CHILD | WS_VISIBLE | SS_LEFT | SS_ENDELLIPSIS,
                                 16, 306, 396, 20, st->hwnd, nullptr, g_inst, nullptr);
    SendMessageW(st->status, WM_SETFONT, (WPARAM)st->font, TRUE);

    g_qrWnd = st;
    QrRefreshPreview(st);
    ShowWindow(st->hwnd, SW_SHOW);
    UpdateWindow(st->hwnd);
    return st;
}

// ============================================================================
// 5. OCR RESULT DIALOG (Windows Offline OCR)
// ============================================================================

struct OcrWndState {
    HWND hwnd = nullptr, edit = nullptr, status = nullptr;
    HWND btnScan = nullptr, btnCopy = nullptr;
    HFONT font = nullptr, fontBold = nullptr;
};
OcrWndState* g_ocrWnd = nullptr;

enum : UINT { ID_OCR_EDIT = 1101, ID_OCR_SCAN = 1102, ID_OCR_COPY = 1103 };

LRESULT CALLBACK OcrWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto* st = (OcrWndState*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (m) {
    case WM_NCCREATE:
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW*)l)->lpCreateParams);
        return TRUE;
    case WM_CTLCOLORDLG:
    case WM_CTLCOLORSTATIC:
        SetBkColor((HDC)w, kDarkBg);
        SetTextColor((HDC)w, kText);
        return (LRESULT)DarkBgBrush();
    case WM_CTLCOLOREDIT:
        SetBkColor((HDC)w, kEditBg);
        SetTextColor((HDC)w, kText);
        return (LRESULT)EditBgBrush();
    case WM_DRAWITEM: {
        auto* dis = (const DRAWITEMSTRUCT*)l;
        DrawFlatButton(dis, dis->CtlID == ID_OCR_SCAN);
        return TRUE;
    }
    case WM_COMMAND:
        if (!st) break;
        if (LOWORD(w) == ID_OCR_SCAN) {
            ShowWindow(h, SW_HIDE);
            Sleep(160);
            RunOcrScreen();
            return 0;
        }
        if (LOWORD(w) == ID_OCR_COPY) {
            int len = GetWindowTextLengthW(st->edit);
            std::wstring text(len, L'\0');
            if (len > 0) {
                GetWindowTextW(st->edit, text.data(), len + 1);
                CopyTextToClipboard(text);
                SetWindowTextW(st->status, Tr(L"Текст скопирован в буфер", L"Text copied to clipboard"));
                PlayUiSound(S_Capture);
            }
            return 0;
        }
        break;
    case WM_KEYDOWN:
        if (w == VK_ESCAPE) { DestroyWindow(h); return 0; }
        break;
    case WM_DESTROY:
        if (st) {
            if (st->font) DeleteObject(st->font);
            if (st->fontBold) DeleteObject(st->fontBold);
            if (g_ocrWnd == st) g_ocrWnd = nullptr;
            delete st;
        }
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

OcrWndState* EnsureOcrWindow() {
    if (g_ocrWnd && IsWindow(g_ocrWnd->hwnd)) {
        ShowWindow(g_ocrWnd->hwnd, SW_RESTORE);
        SetForegroundWindow(g_ocrWnd->hwnd);
        return g_ocrWnd;
    }
    static bool reg = false;
    if (!reg) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = OcrWndProc;
        wc.hInstance = g_inst;
        wc.hIcon = g_icon;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"ZipshotOcrWnd";
        RegisterClassW(&wc);
        reg = true;
    }
    auto* st = new OcrWndState();
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT wr{0, 0, 564, 330};
    AdjustWindowRectEx(&wr, style, FALSE, 0);
    const int W = wr.right - wr.left, H = wr.bottom - wr.top;
    int sx = (GetSystemMetrics(SM_CXSCREEN) - W) / 2;
    int sy = (GetSystemMetrics(SM_CYSCREEN) - H) / 2;
    st->hwnd = CreateWindowExW(0, L"ZipshotOcrWnd", Tr(L"Zipshot — Распознавание текста (OCR)", L"Zipshot — Text Recognition (OCR)"),
                               style, sx, sy, W, H, nullptr, nullptr, g_inst, st);
    if (!st->hwnd) { delete st; return nullptr; }
    ApplyDarkTitleBar(st->hwnd);
    st->font = MakeUiFont(14);
    st->fontBold = MakeUiFont(14, FW_SEMIBOLD);

    st->btnScan = CreateWindowExW(0, L"BUTTON", Tr(L"Распознать ещё с экрана", L"Capture region again"),
                                  WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 16, 14, 200, 32, st->hwnd, (HMENU)(UINT_PTR)ID_OCR_SCAN, g_inst, nullptr);
    st->btnCopy = CreateWindowExW(0, L"BUTTON", Tr(L"Копировать всё", L"Copy all"),
                                  WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 226, 14, 140, 32, st->hwnd, (HMENU)(UINT_PTR)ID_OCR_COPY, g_inst, nullptr);
    SendMessageW(st->btnScan, WM_SETFONT, (WPARAM)st->fontBold, TRUE);
    SendMessageW(st->btnCopy, WM_SETFONT, (WPARAM)st->fontBold, TRUE);

    st->edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                               WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN,
                               16, 56, 532, 232, st->hwnd, (HMENU)(UINT_PTR)ID_OCR_EDIT, g_inst, nullptr);
    SendMessageW(st->edit, WM_SETFONT, (WPARAM)st->font, TRUE);

    st->status = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_ENDELLIPSIS,
                                 16, 296, 532, 20, st->hwnd, nullptr, g_inst, nullptr);
    SendMessageW(st->status, WM_SETFONT, (WPARAM)st->font, TRUE);

    g_ocrWnd = st;
    ShowWindow(st->hwnd, SW_SHOW);
    UpdateWindow(st->hwnd);
    return st;
}

void RunOcrOnImageAsync(Image img) {
    auto* st = EnsureOcrWindow();
    if (st) {
        SetWindowTextW(st->status, Tr(L"Распознавание текста...", L"Recognizing text..."));
    }
    std::thread([img = std::move(img)]() mutable {
        std::wstring text, err;
        bool ok = RecognizeTextFromImage(img, text, err);
        RunOnMain([ok, text = std::move(text), err = std::move(err)] {
            auto* w = EnsureOcrWindow();
            if (!w) return;
            if (!ok) {
                SetWindowTextW(w->status, err.c_str());
                PlayUiSound(S_Error);
            } else if (text.empty()) {
                SetWindowTextW(w->edit, L"");
                SetWindowTextW(w->status, Tr(L"Текст на области не найден", L"No text detected in the selected region"));
                PlayUiSound(S_Error);
            } else {
                SetWindowTextW(w->edit, text.c_str());
                CopyTextToClipboard(text);
                SetWindowTextW(w->status, Tr(L"Текст распознан и скопирован в буфер", L"Text recognized and copied to clipboard"));
                PlayUiSound(S_TaskDone);
            }
        });
    }).detach();
}

// ============================================================================
// 6. SCREEN COLOR PICKER OVERLAY
// ============================================================================

struct PickerOverlay {
    HWND hwnd = nullptr;
    RECT vs{};
    int W = 0, H = 0;
    HDC dcOrig = nullptr, dcBack = nullptr;
    HBITMAP bmOrig = nullptr, bmBack = nullptr;
    HGDIOBJ oldOrig = nullptr, oldBack = nullptr;
    const uint32_t* bits = nullptr;
    HFONT font = nullptr;
    POINT cur{};
    bool done = false, picked = false, rgbFormat = false;
    uint32_t pickedPx = 0;

    bool Init(const Image& screen, RECT v) {
        vs = v; W = screen.w; H = screen.h;
        HDC sdc = GetDC(nullptr);
        void *bo = nullptr, *bb = nullptr;
        bmOrig = CreateDib(W, H, &bo);
        bmBack = CreateDib(W, H, &bb);
        if (!bmOrig || !bmBack) { ReleaseDC(nullptr, sdc); return false; }
        bits = (const uint32_t*)bo;
        std::memcpy(bo, screen.px.data(), screen.px.size() * 4);
        dcOrig = CreateCompatibleDC(sdc);
        dcBack = CreateCompatibleDC(sdc);
        ReleaseDC(nullptr, sdc);
        oldOrig = SelectObject(dcOrig, bmOrig);
        oldBack = SelectObject(dcBack, bmBack);
        font = MakeUiFont(13, FW_SEMIBOLD, L"Consolas");
        return true;
    }
    ~PickerOverlay() {
        if (dcOrig) { SelectObject(dcOrig, oldOrig); DeleteDC(dcOrig); }
        if (dcBack) { SelectObject(dcBack, oldBack); DeleteDC(dcBack); }
        if (bmOrig) DeleteObject(bmOrig);
        if (bmBack) DeleteObject(bmBack);
        if (font) DeleteObject(font);
    }

    uint32_t PixelAt(int x, int y) const {
        if (!bits || x < 0 || y < 0 || x >= W || y >= H) return 0xFF000000u;
        return bits[(size_t)y * W + x];
    }

    void Paint(HDC target) {
        BitBlt(dcBack, 0, 0, W, H, dcOrig, 0, 0, SRCCOPY);
        const int cells = 15, cell = 10, mag = cells * cell;
        const int boxW = mag + 16, boxH = mag + 78;
        int bx = cur.x + 24, by = cur.y + 24;
        if (bx + boxW > W) bx = cur.x - 24 - boxW;
        if (by + boxH > H) by = cur.y - 24 - boxH;
        bx = std::clamp(bx, 4, std::max(4, W - boxW - 4));
        by = std::clamp(by, 4, std::max(4, H - boxH - 4));

        RECT panel{bx, by, bx + boxW, by + boxH};
        HBRUSH bg = CreateSolidBrush(RGB(22, 24, 28));
        FillRect(dcBack, &panel, bg);
        DeleteObject(bg);

        const int half = cells / 2;
        const int mx = bx + 8, my = by + 8;
        for (int cy = 0; cy < cells; ++cy) {
            for (int cx = 0; cx < cells; ++cx) {
                uint32_t p = PixelAt(cur.x - half + cx, cur.y - half + cy);
                COLORREF c = RGB((p >> 16) & 255, (p >> 8) & 255, p & 255);
                RECT cr{mx + cx * cell, my + cy * cell, mx + (cx + 1) * cell, my + (cy + 1) * cell};
                SetDCBrushColor(dcBack, c);
                FillRect(dcBack, &cr, (HBRUSH)GetStockObject(DC_BRUSH));
            }
        }
        // Highlight center pixel
        RECT center{mx + half * cell, my + half * cell, mx + (half + 1) * cell, my + (half + 1) * cell};
        FrameRect(dcBack, &center, (HBRUSH)GetStockObject(WHITE_BRUSH));

        uint32_t px = PixelAt(cur.x, cur.y);
        int r = (px >> 16) & 255, g = (px >> 8) & 255, b = px & 255;
        RECT sw{mx, my + mag + 8, mx + 44, my + mag + 54};
        SetDCBrushColor(dcBack, RGB(r, g, b));
        FillRect(dcBack, &sw, (HBRUSH)GetStockObject(DC_BRUSH));
        FrameRect(dcBack, &sw, (HBRUSH)GetStockObject(WHITE_BRUSH));

        wchar_t info[128];
        swprintf_s(info, L"#%02X%02X%02X\nRGB %d,%d,%d\n%d, %d", r, g, b, r, g, b, cur.x + vs.left, cur.y + vs.top);
        RECT tr{mx + 52, my + mag + 6, bx + boxW - 6, by + boxH - 4};
        SetBkMode(dcBack, TRANSPARENT);
        SetTextColor(dcBack, RGB(240, 244, 250));
        HGDIOBJ of = SelectObject(dcBack, font);
        DrawTextW(dcBack, info, -1, &tr, DT_LEFT | DT_TOP);
        SelectObject(dcBack, of);

        FrameRect(dcBack, &panel, (HBRUSH)GetStockObject(WHITE_BRUSH));
        BitBlt(target, 0, 0, W, H, dcBack, 0, 0, SRCCOPY);
    }
};

LRESULT CALLBACK PickerProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto* o = (PickerOverlay*)GetWindowLongPtrW(h, GWLP_USERDATA);
    if (!o && m != WM_NCCREATE) return DefWindowProcW(h, m, w, l);
    switch (m) {
    case WM_NCCREATE:
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW*)l)->lpCreateParams);
        return TRUE;
    case WM_ERASEBKGND: return 1;
    case WM_SETCURSOR: SetCursor(LoadCursorW(nullptr, IDC_CROSS)); return TRUE;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        o->Paint(dc);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_MOUSEMOVE:
        o->cur = {(short)LOWORD(l), (short)HIWORD(l)};
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_LBUTTONUP:
        o->cur = {(short)LOWORD(l), (short)HIWORD(l)};
        o->pickedPx = o->PixelAt(o->cur.x, o->cur.y);
        o->rgbFormat = (GetKeyState(VK_SHIFT) < 0);
        o->picked = true;
        o->done = true;
        return 0;
    case WM_RBUTTONDOWN:
        o->done = true;
        return 0;
    case WM_KEYDOWN:
        if (w == VK_ESCAPE) o->done = true;
        else if (w == VK_LEFT || w == VK_RIGHT || w == VK_UP || w == VK_DOWN) {
            int dx = w == VK_LEFT ? -1 : w == VK_RIGHT ? 1 : 0;
            int dy = w == VK_UP ? -1 : w == VK_DOWN ? 1 : 0;
            POINT p; GetCursorPos(&p); SetCursorPos(p.x + dx, p.y + dy);
        }
        return 0;
    case WM_DESTROY: o->done = true; return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

// ============================================================================
// 7. SCREEN RULER OVERLAY
// ============================================================================

struct RulerOverlay {
    HWND hwnd = nullptr;
    RECT vs{};
    int W = 0, H = 0;
    HDC dcOrig = nullptr, dcBack = nullptr;
    HBITMAP bmOrig = nullptr, bmBack = nullptr;
    HGDIOBJ oldOrig = nullptr, oldBack = nullptr;
    HFONT font = nullptr;
    POINT cur{}, a{}, b{};
    bool dragging = false, hasMeas = false, done = false, copied = false;
    std::wstring copyStr;

    bool Init(const Image& screen, RECT v) {
        vs = v; W = screen.w; H = screen.h;
        HDC sdc = GetDC(nullptr);
        void *bo = nullptr, *bb = nullptr;
        bmOrig = CreateDib(W, H, &bo);
        bmBack = CreateDib(W, H, &bb);
        if (!bmOrig || !bmBack) { ReleaseDC(nullptr, sdc); return false; }
        std::memcpy(bo, screen.px.data(), screen.px.size() * 4);
        dcOrig = CreateCompatibleDC(sdc);
        dcBack = CreateCompatibleDC(sdc);
        ReleaseDC(nullptr, sdc);
        oldOrig = SelectObject(dcOrig, bmOrig);
        oldBack = SelectObject(dcBack, bmBack);
        font = MakeUiFont(14, FW_SEMIBOLD);
        return true;
    }
    ~RulerOverlay() {
        if (dcOrig) { SelectObject(dcOrig, oldOrig); DeleteDC(dcOrig); }
        if (dcBack) { SelectObject(dcBack, oldBack); DeleteDC(dcBack); }
        if (bmOrig) DeleteObject(bmOrig);
        if (bmBack) DeleteObject(bmBack);
        if (font) DeleteObject(font);
    }

    void Paint(HDC target) {
        BitBlt(dcBack, 0, 0, W, H, dcOrig, 0, 0, SRCCOPY);
        // Subtle crosshair
        HPEN cp = CreatePen(PS_DOT, 1, RGB(0, 180, 255));
        HGDIOBJ op = SelectObject(dcBack, cp);
        SetBkMode(dcBack, TRANSPARENT);
        MoveToEx(dcBack, cur.x, 0, nullptr); LineTo(dcBack, cur.x, H);
        MoveToEx(dcBack, 0, cur.y, nullptr); LineTo(dcBack, W, cur.y);
        SelectObject(dcBack, op);
        DeleteObject(cp);

        if (dragging || hasMeas) {
            RECT r{std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x) + 1, std::max(a.y, b.y) + 1};
            HPEN bp = CreatePen(PS_SOLID, 2, RGB(0, 168, 255));
            HGDIOBJ ob = SelectObject(dcBack, GetStockObject(NULL_BRUSH));
            HGDIOBJ oldP = SelectObject(dcBack, bp);
            Rectangle(dcBack, r.left, r.top, r.right, r.bottom);
            // Diagonal line
            HPEN dp = CreatePen(PS_DASH, 1, RGB(255, 200, 40));
            SelectObject(dcBack, dp);
            MoveToEx(dcBack, a.x, a.y, nullptr); LineTo(dcBack, b.x, b.y);
            SelectObject(dcBack, oldP);
            SelectObject(dcBack, ob);
            DeleteObject(bp);
            DeleteObject(dp);

            int rw = r.right - r.left, rh = r.bottom - r.top;
            double diag = std::hypot((double)(b.x - a.x), (double)(b.y - a.y));
            double ang = std::atan2((double)(a.y - b.y), (double)(b.x - a.x)) * 180.0 / 3.14159265358979;
            int g = std::gcd(std::max(1, rw), std::max(1, rh));
            wchar_t hud[160];
            swprintf_s(hud, L" %d × %d px  |  Diag: %.1f px  |  %.1f°  |  %d:%d ",
                       rw, rh, diag, ang, rw / g, rh / g);

            RECT hr{r.left, r.top - 30, r.left + 390, r.top - 4};
            if (hr.top < 4) OffsetRect(&hr, 0, (r.bottom - r.top) + 34);
            if (hr.right > W - 4) OffsetRect(&hr, (W - 4) - hr.right, 0);
            HBRUSH hbr = CreateSolidBrush(RGB(22, 24, 28));
            FillRect(dcBack, &hr, hbr);
            DeleteObject(hbr);
            FrameRect(dcBack, &hr, (HBRUSH)GetStockObject(WHITE_BRUSH));
            SetTextColor(dcBack, RGB(240, 244, 250));
            HGDIOBJ of = SelectObject(dcBack, font);
            DrawTextW(dcBack, hud, -1, &hr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            SelectObject(dcBack, of);
        }
        BitBlt(target, 0, 0, W, H, dcBack, 0, 0, SRCCOPY);
    }
};

LRESULT CALLBACK RulerProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto* o = (RulerOverlay*)GetWindowLongPtrW(h, GWLP_USERDATA);
    if (!o && m != WM_NCCREATE) return DefWindowProcW(h, m, w, l);
    switch (m) {
    case WM_NCCREATE:
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW*)l)->lpCreateParams);
        return TRUE;
    case WM_ERASEBKGND: return 1;
    case WM_SETCURSOR: SetCursor(LoadCursorW(nullptr, IDC_CROSS)); return TRUE;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        o->Paint(dc);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_MOUSEMOVE:
        o->cur = {(short)LOWORD(l), (short)HIWORD(l)};
        if (o->dragging) o->b = o->cur;
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_LBUTTONDOWN:
        o->a = o->b = o->cur = {(short)LOWORD(l), (short)HIWORD(l)};
        o->dragging = true;
        o->hasMeas = true;
        SetCapture(h);
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_LBUTTONUP:
        if (!o->dragging) return 0;
        o->dragging = false;
        ReleaseCapture();
        o->b = {(short)LOWORD(l), (short)HIWORD(l)};
        {
            int rw = std::abs(o->b.x - o->a.x) + 1;
            int rh = std::abs(o->b.y - o->a.y) + 1;
            if (rw >= 2 || rh >= 2) {
                wchar_t buf[64];
                swprintf_s(buf, L"%d x %d", rw, rh);
                o->copyStr = buf;
                o->copied = true;
                if (GetKeyState(VK_MENU) >= 0) o->done = true;  // Hold Alt to keep measuring!
            }
        }
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_RBUTTONDOWN:
        o->done = true;
        return 0;
    case WM_KEYDOWN:
        if (w == VK_ESCAPE) o->done = true;
        return 0;
    case WM_DESTROY: o->done = true; return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

// ============================================================================
// 8. PIN TO SCREEN (Always-on-top floating image window)
// ============================================================================

struct PinWnd {
    HWND hwnd = nullptr;
    Image img;
    HBITMAP bmp = nullptr;
    double scale = 1.0;
    BYTE alpha = 255;
    bool dragging = false;
    POINT dragOff{};
};
std::vector<PinWnd*> g_pins;

void UpdatePinSize(PinWnd* p, int anchorX, int anchorY) {
    if (!p || !p->hwnd) return;
    int nw = std::max(32, (int)std::lround(p->img.w * p->scale));
    int nh = std::max(32, (int)std::lround(p->img.h * p->scale));
    SetWindowPos(p->hwnd, HWND_TOPMOST, anchorX, anchorY, nw + 2, nh + 2, SWP_NOACTIVATE);
    InvalidateRect(p->hwnd, nullptr, FALSE);
}

LRESULT CALLBACK PinProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto* p = (PinWnd*)GetWindowLongPtrW(h, GWLP_USERDATA);
    if (!p && m != WM_NCCREATE) return DefWindowProcW(h, m, w, l);
    switch (m) {
    case WM_NCCREATE:
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW*)l)->lpCreateParams);
        return TRUE;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc; GetClientRect(h, &rc);
        if (p->bmp) {
            HDC mdc = CreateCompatibleDC(dc);
            HGDIOBJ old = SelectObject(mdc, p->bmp);
            SetStretchBltMode(dc, HALFTONE);
            SetBrushOrgEx(dc, 0, 0, nullptr);
            StretchBlt(dc, 1, 1, rc.right - 2, rc.bottom - 2, mdc, 0, 0, p->img.w, p->img.h, SRCCOPY);
            SelectObject(mdc, old);
            DeleteDC(mdc);
        }
        HBRUSH br = CreateSolidBrush(kAccent);
        FrameRect(dc, &rc, br);
        DeleteObject(br);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_LBUTTONDOWN: {
        POINT pt; GetCursorPos(&pt);
        RECT wr; GetWindowRect(h, &wr);
        p->dragging = true;
        p->dragOff = {pt.x - wr.left, pt.y - wr.top};
        SetCapture(h);
        return 0;
    }
    case WM_MOUSEMOVE:
        if (p->dragging) {
            POINT pt; GetCursorPos(&pt);
            SetWindowPos(h, HWND_TOPMOST, pt.x - p->dragOff.x, pt.y - p->dragOff.y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
        }
        return 0;
    case WM_LBUTTONUP:
        if (p->dragging) { p->dragging = false; ReleaseCapture(); }
        return 0;
    case WM_LBUTTONDBLCLK:
        DestroyWindow(h);
        return 0;
    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(w);
        if (GetKeyState(VK_CONTROL) < 0) {
            int na = std::clamp((int)p->alpha + (delta > 0 ? 25 : -25), 50, 255);
            p->alpha = (BYTE)na;
            SetLayeredWindowAttributes(h, 0, p->alpha, LWA_ALPHA);
        } else {
            RECT wr; GetWindowRect(h, &wr);
            p->scale = std::clamp(p->scale * (delta > 0 ? 1.12 : 1.0 / 1.12), 0.25, 4.0);
            UpdatePinSize(p, wr.left, wr.top);
        }
        return 0;
    }
    case WM_RBUTTONUP: {
        HMENU menu = CreatePopupMenu();
        AppendMenuW(menu, MF_STRING, 1, Tr(L"Копировать изображение\tCtrl+C", L"Copy image\tCtrl+C"));
        AppendMenuW(menu, MF_STRING, 2, Tr(L"Сбросить масштаб (100%)", L"Reset zoom (100%)"));
        AppendMenuW(menu, MF_STRING, 3, p->alpha < 200 ? Tr(L"Непрозрачность 100%", L"Opacity 100%")
                                                      : Tr(L"Полупрозрачность 55%", L"Opacity 55%"));
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, 4, Tr(L"Закрыть\tEsc", L"Close\tEsc"));
        POINT pt; GetCursorPos(&pt);
        UINT id = (UINT)TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, h, nullptr);
        DestroyMenu(menu);
        if (id == 1) { CopyImageToClipboard(p->img); PlayUiSound(S_Capture); }
        else if (id == 2) { RECT wr; GetWindowRect(h, &wr); p->scale = 1.0; UpdatePinSize(p, wr.left, wr.top); }
        else if (id == 3) { p->alpha = p->alpha < 200 ? 255 : 140; SetLayeredWindowAttributes(h, 0, p->alpha, LWA_ALPHA); }
        else if (id == 4) DestroyWindow(h);
        return 0;
    }
    case WM_KEYDOWN:
        if (w == VK_ESCAPE) DestroyWindow(h);
        else if (w == 'C' && GetKeyState(VK_CONTROL) < 0) { CopyImageToClipboard(p->img); PlayUiSound(S_Capture); }
        return 0;
    case WM_DESTROY:
        if (p) {
            if (p->bmp) DeleteObject(p->bmp);
            g_pins.erase(std::remove(g_pins.begin(), g_pins.end(), p), g_pins.end());
            delete p;
        }
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

void CreatePinnedWindow(Image img, int x, int y) {
    if (img.empty()) return;
    static bool reg = false;
    if (!reg) {
        WNDCLASSW wc{};
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = PinProc;
        wc.hInstance = g_inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_SIZEALL);
        wc.lpszClassName = L"ZipshotPinWnd";
        RegisterClassW(&wc);
        reg = true;
    }
    auto* p = new PinWnd();
    p->img = std::move(img);
    void* bits = nullptr;
    p->bmp = CreateDib(p->img.w, p->img.h, &bits);
    if (!p->bmp || !bits) { delete p; return; }
    std::memcpy(bits, p->img.px.data(), p->img.px.size() * 4);

    p->hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED,
                              L"ZipshotPinWnd", L"Zipshot Pin", WS_POPUP,
                              x, y, p->img.w + 2, p->img.h + 2, nullptr, nullptr, g_inst, p);
    if (!p->hwnd) { DeleteObject(p->bmp); delete p; return; }
    SetLayeredWindowAttributes(p->hwnd, 0, 255, LWA_ALPHA);
    g_pins.push_back(p);
    ShowWindow(p->hwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(p->hwnd);
}

// ============================================================================
// 9. FILE HASH CHECK DIALOG (MD5 / SHA-1 / SHA-256 + Compare)
// ============================================================================

struct HashWndState {
    HWND hwnd = nullptr;
    HWND edPath = nullptr, edMd5 = nullptr, edSha1 = nullptr, edSha256 = nullptr, edCmp = nullptr, status = nullptr;
    HFONT font = nullptr, fontBold = nullptr, mono = nullptr;
    std::atomic_uint jobId{0};
};
HashWndState* g_hashWnd = nullptr;

enum : UINT {
    ID_H_BROWSE = 1201, ID_H_COPY_MD5 = 1202, ID_H_COPY_SHA1 = 1203, ID_H_COPY_SHA256 = 1204, ID_H_CMP = 1205
};

void HashUpdateCompare(HashWndState* st) {
    if (!st) return;
    auto get = [](HWND e) {
        int n = GetWindowTextLengthW(e);
        std::wstring s(n, L'\0');
        if (n > 0) GetWindowTextW(e, s.data(), n + 1);
        std::wstring clean;
        for (wchar_t c : s) if (!iswspace(c)) clean.push_back(towlower(c));
        return clean;
    };
    std::wstring cmp = get(st->edCmp);
    if (cmp.empty()) return;
    std::wstring m = get(st->edMd5), s1 = get(st->edSha1), s256 = get(st->edSha256);
    if (m.empty() && s1.empty() && s256.empty()) return;
    if (cmp == s256) SetWindowTextW(st->status, Tr(L"✓ Совпадает с SHA-256", L"✓ Matches SHA-256"));
    else if (cmp == s1) SetWindowTextW(st->status, Tr(L"✓ Совпадает с SHA-1", L"✓ Matches SHA-1"));
    else if (cmp == m) SetWindowTextW(st->status, Tr(L"✓ Совпадает с MD5", L"✓ Matches MD5"));
    else SetWindowTextW(st->status, Tr(L"✗ Хэш не совпадает", L"✗ Hash does not match"));
}

void HashStartFile(HashWndState* st, const std::wstring& path) {
    if (!st || path.empty()) return;
    SetWindowTextW(st->edPath, path.c_str());
    SetWindowTextW(st->edMd5, L"...");
    SetWindowTextW(st->edSha1, L"...");
    SetWindowTextW(st->edSha256, L"...");
    SetWindowTextW(st->status, Tr(L"Вычисление хэшей...", L"Computing hashes..."));
    unsigned id = ++st->jobId;
    std::thread([path, id] {
        FileHashes h;
        std::wstring err;
        bool ok = ComputeFileHashes(path, h, err);
        RunOnMain([ok, h = std::move(h), err = std::move(err), id] {
            if (!g_hashWnd || g_hashWnd->jobId.load() != id) return;
            if (!ok) {
                SetWindowTextW(g_hashWnd->edMd5, L"");
                SetWindowTextW(g_hashWnd->edSha1, L"");
                SetWindowTextW(g_hashWnd->edSha256, L"");
                SetWindowTextW(g_hashWnd->status, err.c_str());
                return;
            }
            SetWindowTextW(g_hashWnd->edMd5, h.md5.c_str());
            SetWindowTextW(g_hashWnd->edSha1, h.sha1.c_str());
            SetWindowTextW(g_hashWnd->edSha256, h.sha256.c_str());
            SetWindowTextW(g_hashWnd->status, Tr(L"Готово", L"Done"));
            HashUpdateCompare(g_hashWnd);
        });
    }).detach();
}

LRESULT CALLBACK HashWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    auto* st = (HashWndState*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (m) {
    case WM_NCCREATE:
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)((CREATESTRUCTW*)l)->lpCreateParams);
        return TRUE;
    case WM_CTLCOLORDLG:
    case WM_CTLCOLORSTATIC:
        SetBkColor((HDC)w, kDarkBg);
        SetTextColor((HDC)w, kText);
        return (LRESULT)DarkBgBrush();
    case WM_CTLCOLOREDIT:
        SetBkColor((HDC)w, kEditBg);
        SetTextColor((HDC)w, kText);
        return (LRESULT)EditBgBrush();
    case WM_DRAWITEM: {
        auto* dis = (const DRAWITEMSTRUCT*)l;
        DrawFlatButton(dis, dis->CtlID == ID_H_BROWSE);
        return TRUE;
    }
    case WM_DROPFILES: {
        HDROP drop = (HDROP)w;
        wchar_t path[MAX_PATH * 2]{};
        if (DragQueryFileW(drop, 0, path, (UINT)std::size(path)) > 0 && st) HashStartFile(st, path);
        DragFinish(drop);
        return 0;
    }
    case WM_COMMAND: {
        if (!st) break;
        UINT id = LOWORD(w), code = HIWORD(w);
        if (id == ID_H_CMP && code == EN_CHANGE) { HashUpdateCompare(st); return 0; }
        if (id == ID_H_BROWSE) {
            wchar_t buf[MAX_PATH * 2]{};
            OPENFILENAMEW ofn{sizeof(ofn)};
            ofn.hwndOwner = h;
            ofn.lpstrFilter = L"All Files (*.*)\0*.*\0";
            ofn.lpstrFile = buf;
            ofn.nMaxFile = (DWORD)std::size(buf);
            ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
            if (GetOpenFileNameW(&ofn)) HashStartFile(st, buf);
            return 0;
        }
        auto copyEdit = [&](HWND ed, const wchar_t* name) {
            int n = GetWindowTextLengthW(ed);
            if (n <= 0) return;
            std::wstring s(n, L'\0');
            GetWindowTextW(ed, s.data(), n + 1);
            CopyTextToClipboard(s);
            SetWindowTextW(st->status, (std::wstring(name) + Tr(L" скопирован в буфер", L" copied to clipboard")).c_str());
            PlayUiSound(S_Capture);
        };
        if (id == ID_H_COPY_MD5) copyEdit(st->edMd5, L"MD5");
        else if (id == ID_H_COPY_SHA1) copyEdit(st->edSha1, L"SHA-1");
        else if (id == ID_H_COPY_SHA256) copyEdit(st->edSha256, L"SHA-256");
        return 0;
    }
    case WM_KEYDOWN:
        if (w == VK_ESCAPE) { DestroyWindow(h); return 0; }
        break;
    case WM_DESTROY:
        if (st) {
            if (st->font) DeleteObject(st->font);
            if (st->fontBold) DeleteObject(st->fontBold);
            if (st->mono) DeleteObject(st->mono);
            if (g_hashWnd == st) g_hashWnd = nullptr;
            delete st;
        }
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

}  // namespace

// ============================================================================
// PUBLIC INTERACTIVE ENTRY POINTS
// ============================================================================

void RunQrScanScreen() {
    RECT vs = VirtualScreen();
    Image screen = CaptureRect(vs, false);
    RECT sel{};
    if (!SelectRegion(screen, vs, sel, false)) return;
    OffsetRect(&sel, -vs.left, -vs.top);
    Image crop = screen.crop(sel);
    auto res = DecodeQrFromImage(crop);
    auto* st = EnsureQrStudio();
    QrApplyDecoded(st, res, Tr(L"Экран", L"Screen"));
    if (!res.empty()) {
        ShowToast(nullptr, L"", std::wstring(Tr(L"QR скопирован: ", L"QR copied: ")) + res.front().text.substr(0, 80));
    }
}

void RunQrScanImage(const std::wstring& path) {
    Image img;
    if (!LoadImageFile(path, img)) {
        PlayUiSound(S_Error);
        return;
    }
    auto res = DecodeQrFromImage(img);
    auto* st = EnsureQrStudio();
    QrApplyDecoded(st, res, Tr(L"Изображение", L"Image"));
}

void RunQrGenerator() {
    EnsureQrStudio();
}

void RunOcrScreen() {
    RECT vs = VirtualScreen();
    Image screen = CaptureRect(vs, false);
    RECT sel{};
    if (!SelectRegion(screen, vs, sel, false)) return;
    OffsetRect(&sel, -vs.left, -vs.top);
    RunOcrOnImageAsync(screen.crop(sel));
}

void RunOcrImage(const std::wstring& path) {
    Image img;
    if (!LoadImageFile(path, img)) {
        PlayUiSound(S_Error);
        return;
    }
    RunOcrOnImageAsync(std::move(img));
}

void RunColorPicker() {
    static bool reg = false;
    if (!reg) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = PickerProc;
        wc.hInstance = g_inst;
        wc.lpszClassName = L"ZipshotColorPickerOverlay";
        RegisterClassW(&wc);
        reg = true;
    }
    RECT vs = VirtualScreen();
    Image screen = CaptureRect(vs, false);
    PickerOverlay o;
    if (!o.Init(screen, vs)) return;
    GetCursorPos(&o.cur);
    o.cur.x -= vs.left;
    o.cur.y -= vs.top;
    o.hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"ZipshotColorPickerOverlay", L"Zipshot Picker",
                             WS_POPUP, vs.left, vs.top, o.W, o.H, nullptr, nullptr, g_inst, &o);
    if (!o.hwnd) return;
    ShowCaptureWindow(o.hwnd);
    UpdateWindow(o.hwnd);
    MSG msg;
    while (!o.done && IsWindow(o.hwnd)) {
        int r = GetMessageW(&msg, nullptr, 0, 0);
        if (r <= 0) { if (r == 0) PostQuitMessage((int)msg.wParam); break; }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (IsWindow(o.hwnd)) DestroyWindow(o.hwnd);
    if (o.picked) {
        int r = (o.pickedPx >> 16) & 255, g = (o.pickedPx >> 8) & 255, b = o.pickedPx & 255;
        wchar_t val[64];
        if (o.rgbFormat) swprintf_s(val, L"rgb(%d, %d, %d)", r, g, b);
        else swprintf_s(val, L"#%02X%02X%02X", r, g, b);
        CopyTextToClipboard(val);
        PlayUiSound(S_Capture);
        ShowToast(nullptr, L"", std::wstring(Tr(L"Цвет скопирован: ", L"Color copied: ")) + val);
    }
}

void RunScreenRuler() {
    static bool reg = false;
    if (!reg) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = RulerProc;
        wc.hInstance = g_inst;
        wc.lpszClassName = L"ZipshotRulerOverlay";
        RegisterClassW(&wc);
        reg = true;
    }
    RECT vs = VirtualScreen();
    Image screen = CaptureRect(vs, false);
    RulerOverlay o;
    if (!o.Init(screen, vs)) return;
    GetCursorPos(&o.cur);
    o.cur.x -= vs.left;
    o.cur.y -= vs.top;
    o.hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"ZipshotRulerOverlay", L"Zipshot Ruler",
                             WS_POPUP, vs.left, vs.top, o.W, o.H, nullptr, nullptr, g_inst, &o);
    if (!o.hwnd) return;
    ShowCaptureWindow(o.hwnd);
    UpdateWindow(o.hwnd);
    MSG msg;
    while (!o.done && IsWindow(o.hwnd)) {
        int r = GetMessageW(&msg, nullptr, 0, 0);
        if (r <= 0) { if (r == 0) PostQuitMessage((int)msg.wParam); break; }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (IsWindow(o.hwnd)) DestroyWindow(o.hwnd);
    if (o.copied && !o.copyStr.empty()) {
        CopyTextToClipboard(o.copyStr);
        PlayUiSound(S_Capture);
        ShowToast(nullptr, L"", std::wstring(Tr(L"Размер скопирован: ", L"Size copied: ")) + o.copyStr);
    }
}

void RunPinScreen() {
    RECT vs = VirtualScreen();
    Image screen = CaptureRect(vs, false);
    RECT sel{};
    if (!SelectRegion(screen, vs, sel, false)) return;
    RECT rel = sel;
    OffsetRect(&rel, -vs.left, -vs.top);
    CreatePinnedWindow(screen.crop(rel), sel.left, sel.top);
    PlayUiSound(S_Capture);
}

void RunPinImage(const std::wstring& path) {
    Image img;
    if (!LoadImageFile(path, img)) {
        PlayUiSound(S_Error);
        return;
    }
    int x = std::max(40, (GetSystemMetrics(SM_CXSCREEN) - img.w) / 2);
    int y = std::max(40, (GetSystemMetrics(SM_CYSCREEN) - img.h) / 2);
    CreatePinnedWindow(std::move(img), x, y);
    PlayUiSound(S_Capture);
}

void RunHashCheck(const std::wstring& initialPath) {
    if (g_hashWnd && IsWindow(g_hashWnd->hwnd)) {
        ShowWindow(g_hashWnd->hwnd, SW_RESTORE);
        SetForegroundWindow(g_hashWnd->hwnd);
        if (!initialPath.empty()) HashStartFile(g_hashWnd, initialPath);
        return;
    }
    static bool reg = false;
    if (!reg) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = HashWndProc;
        wc.hInstance = g_inst;
        wc.hIcon = g_icon;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"ZipshotHashWnd";
        RegisterClassW(&wc);
        reg = true;
    }
    auto* st = new HashWndState();
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT wr{0, 0, 628, 250};
    AdjustWindowRectEx(&wr, style, FALSE, WS_EX_ACCEPTFILES);
    const int W = wr.right - wr.left, H = wr.bottom - wr.top;
    int sx = (GetSystemMetrics(SM_CXSCREEN) - W) / 2;
    int sy = (GetSystemMetrics(SM_CYSCREEN) - H) / 2;
    st->hwnd = CreateWindowExW(WS_EX_ACCEPTFILES, L"ZipshotHashWnd",
                               Tr(L"Zipshot — Проверка хэшей файла", L"Zipshot — File Hash Check"),
                               style, sx, sy, W, H, nullptr, nullptr, g_inst, st);
    if (!st->hwnd) { delete st; return; }
    ApplyDarkTitleBar(st->hwnd);
    st->font = MakeUiFont(14);
    st->fontBold = MakeUiFont(14, FW_SEMIBOLD);
    st->mono = MakeUiFont(13, FW_NORMAL, L"Consolas");

    auto lbl = [&](int x, int y, int w, const wchar_t* t) {
        HWND s = CreateWindowExW(0, L"STATIC", t, WS_CHILD | WS_VISIBLE | SS_LEFT, x, y + 4, w, 20, st->hwnd, nullptr, g_inst, nullptr);
        SendMessageW(s, WM_SETFONT, (WPARAM)st->fontBold, TRUE);
    };
    auto ed = [&](int x, int y, int w, UINT id, bool ro, HFONT f) {
        HWND e = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                 WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | (ro ? ES_READONLY : 0),
                                 x, y, w, 24, st->hwnd, (HMENU)(UINT_PTR)id, g_inst, nullptr);
        SendMessageW(e, WM_SETFONT, (WPARAM)f, TRUE);
        return e;
    };
    auto btn = [&](int x, int y, int w, UINT id, const wchar_t* t) {
        HWND b = CreateWindowExW(0, L"BUTTON", t, WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                                 x, y, w, 26, st->hwnd, (HMENU)(UINT_PTR)id, g_inst, nullptr);
        SendMessageW(b, WM_SETFONT, (WPARAM)st->fontBold, TRUE);
        return b;
    };

    lbl(16, 16, 68, Tr(L"Файл:", L"File:"));
    st->edPath = ed(88, 16, 404, 0, true, st->font);
    btn(500, 15, 112, ID_H_BROWSE, Tr(L"Выбрать...", L"Browse..."));

    lbl(16, 56, 68, L"MD5:");
    st->edMd5 = ed(88, 56, 444, 0, true, st->mono);
    btn(540, 55, 72, ID_H_COPY_MD5, Tr(L"Копир.", L"Copy"));

    lbl(16, 92, 68, L"SHA-1:");
    st->edSha1 = ed(88, 92, 444, 0, true, st->mono);
    btn(540, 91, 72, ID_H_COPY_SHA1, Tr(L"Копир.", L"Copy"));

    lbl(16, 128, 68, L"SHA-256:");
    st->edSha256 = ed(88, 128, 444, 0, true, st->mono);
    btn(540, 127, 72, ID_H_COPY_SHA256, Tr(L"Копир.", L"Copy"));

    lbl(16, 170, 68, Tr(L"Сравнить:", L"Compare:"));
    st->edCmp = ed(88, 170, 524, ID_H_CMP, false, st->mono);

    st->status = CreateWindowExW(0, L"STATIC", Tr(L"Перетащите файл сюда или нажмите «Выбрать...»",
                                                  L"Drop a file here or click Browse..."),
                                 WS_CHILD | WS_VISIBLE | SS_LEFT, 16, 212, 596, 22, st->hwnd, nullptr, g_inst, nullptr);
    SendMessageW(st->status, WM_SETFONT, (WPARAM)st->fontBold, TRUE);

    g_hashWnd = st;
    ShowWindow(st->hwnd, SW_SHOW);
    UpdateWindow(st->hwnd);
    if (!initialPath.empty()) HashStartFile(st, initialPath);
}

void ShutdownTools() {
    if (g_qrWnd && IsWindow(g_qrWnd->hwnd)) DestroyWindow(g_qrWnd->hwnd);
    if (g_ocrWnd && IsWindow(g_ocrWnd->hwnd)) DestroyWindow(g_ocrWnd->hwnd);
    if (g_hashWnd && IsWindow(g_hashWnd->hwnd)) DestroyWindow(g_hashWnd->hwnd);
    auto pins = g_pins;
    for (PinWnd* p : pins) {
        if (p && IsWindow(p->hwnd)) DestroyWindow(p->hwnd);
    }
}

}  // namespace tools
