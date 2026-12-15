#include "../src/tools.h"
#include <wincodec.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>
#include <string>

// Minimal stubs for unrelated app/UI symbols referenced by interactive functions in tools.cpp.
HINSTANCE g_inst = nullptr;
HWND g_main = nullptr;
HICON g_icon = nullptr;
bool IsEnglish() { return true; }
bool IsProcessElevated() { return false; }
void RunOnMain(std::function<void()> fn) { if (fn) fn(); }
RECT VirtualScreen() { return {0, 0, 100, 100}; }
Image CaptureRect(RECT, bool) { return {}; }
HBITMAP CreateDib(int w, int h, void** bits) {
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
    return CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, bits, nullptr, 0);
}
bool SelectRegion(const Image&, RECT, RECT&, bool) { return false; }
bool LoadImageFile(const std::wstring&, Image&) { return false; }
bool EncodeImage(const Image&, const std::wstring&, bool) { return false; }
std::wstring NewOutputPath(const wchar_t*) { return L""; }
void CopyImageToClipboard(const Image&) {}
void CopyFileToClipboard(const std::wstring&) {}
void CopyTextToClipboard(const std::wstring&) {}
void PlayUiSound(Sound) {}
void ShowToast(ImagePtr, const std::wstring&, const std::wstring&) {}
void MainWindowNotifyCapture(const std::wstring&) {}
Image Image::crop(RECT r) const {
    Image out;
    if (empty() || r.right <= r.left || r.bottom <= r.top) return out;
    out.w = r.right - r.left;
    out.h = r.bottom - r.top;
    out.px.resize((size_t)out.w * out.h);
    for (int y = 0; y < out.h; ++y)
        std::memcpy(out.px.data() + (size_t)y * out.w, px.data() + (size_t)(r.top + y) * w + r.left, (size_t)out.w * 4);
    return out;
}

static int g_pass = 0, g_fail = 0;
static void Check(bool cond, const char* label) {
    if (cond) { ++g_pass; std::printf("PASS %s\n", label); }
    else { ++g_fail; std::printf("FAIL %s\n", label); }
}

static Image RenderTextImage(const wchar_t* text, int w, int h) {
    Image img;
    void* bits = nullptr;
    HBITMAP bmp = CreateDib(w, h, &bits);
    if (!bmp || !bits) return img;
    HDC sdc = GetDC(nullptr);
    HDC dc = CreateCompatibleDC(sdc);
    HGDIOBJ ob = SelectObject(dc, bmp);
    RECT r{0, 0, w, h};
    FillRect(dc, &r, (HBRUSH)GetStockObject(WHITE_BRUSH));
    HFONT f = CreateFontW(-42, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HGDIOBJ of = SelectObject(dc, f);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(0, 0, 0));
    DrawTextW(dc, text, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    GdiFlush();
    img.w = w; img.h = h;
    img.px.resize((size_t)w * h);
    std::memcpy(img.px.data(), bits, img.px.size() * 4);
    for (uint32_t& p : img.px) p |= 0xFF000000u;
    SelectObject(dc, of);
    SelectObject(dc, ob);
    DeleteObject(f);
    DeleteDC(dc);
    ReleaseDC(nullptr, sdc);
    DeleteObject(bmp);
    return img;
}

static bool LoadImageWic(const std::wstring& path, Image& out) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    Microsoft::WRL::ComPtr<IWICImagingFactory> fac;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac)))) return false;
    Microsoft::WRL::ComPtr<IWICBitmapDecoder> dec;
    if (FAILED(fac->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec))) return false;
    Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(dec->GetFrame(0, &frame))) return false;
    Microsoft::WRL::ComPtr<IWICFormatConverter> conv;
    if (FAILED(fac->CreateFormatConverter(&conv))) return false;
    if (FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) return false;
    UINT w = 0, h = 0;
    conv->GetSize(&w, &h);
    out.w = (int)w; out.h = (int)h;
    out.px.resize((size_t)w * h);
    if (FAILED(conv->CopyPixels(nullptr, w * 4, (UINT)(out.px.size() * 4), (BYTE*)out.px.data()))) return false;
    return true;
}

int wmain(int argc, wchar_t** argv) {
    if (argc >= 3 && wcscmp(argv[1], L"--decode") == 0) {
        Image img;
        if (!LoadImageWic(argv[2], img)) {
            std::fwprintf(stderr, L"LOAD_FAIL %s\n", argv[2]);
            return 2;
        }
        auto res = tools::DecodeQrFromImage(img);
        std::wprintf(L"COUNT=%zu\n", res.size());
        for (const auto& r : res) std::wprintf(L"DECODED=%s\n", r.text.c_str());
        return res.empty() ? 1 : 0;
    }
    // 1. Standard URL QR roundtrip
    {
        const std::wstring payload = L"https://github.com/So2K/Zipshot";
        Image qr;
        Check(tools::GenerateQrImage(payload, 6, 4, qr) && !qr.empty(), "QR generator creates URL image");
        auto res = tools::DecodeQrFromImage(qr);
        Check(res.size() == 1 && res[0].text == payload, "QR decoder roundtrips ASCII URL");
    }

    // 2. Cyrillic UTF-8 QR roundtrip
    {
        const std::wstring payload = L"Привет Zipshot — тест QR 2026!";
        Image qr;
        Check(tools::GenerateQrImage(payload, 6, 4, qr), "QR generator creates Cyrillic UTF-8 image");
        auto res = tools::DecodeQrFromImage(qr);
        Check(res.size() == 1 && res[0].text == payload, "QR decoder roundtrips Cyrillic UTF-8 payload");
    }

    // 3. Inverted dark-theme QR (white modules on dark background)
    {
        const std::wstring payload = L"tg://resolve?domain=zipshot_test";
        Image qr;
        tools::GenerateQrImage(payload, 5, 4, qr);
        for (uint32_t& p : qr.px) {
            uint32_t r = 255 - ((p >> 16) & 255);
            uint32_t g = 255 - ((p >> 8) & 255);
            uint32_t b = 255 - (p & 255);
            p = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
        auto res = tools::DecodeQrFromImage(qr);
        Check(res.size() == 1 && res[0].text == payload, "QR decoder handles inverted dark-theme QR");
    }

    // 4. Tightly-cropped QR (0px quiet zone) + small 2px module upscale path
    {
        const std::wstring payload = L"ZIPSHOT-SMALL-TIGHT-QR";
        Image qr;
        tools::GenerateQrImage(payload, 2, 1, qr);
        // Crop off the 1-module border completely so quiet zone is 0px!
        Image tight = qr.crop({2, 2, qr.w - 2, qr.h - 2});
        auto res = tools::DecodeQrFromImage(tight);
        Check(res.size() == 1 && res[0].text == payload, "QR decoder handles tight-cropped small QR via padding+upscale");
    }

    // 5. Offline Windows OCR on rendered text
    {
        Image txtImg = RenderTextImage(L"Zipshot OCR 2026", 460, 110);
        std::wstring recognized, err;
        bool ok = tools::RecognizeTextFromImage(txtImg, recognized, err);
        Check(ok && recognized.find(L"2026") != std::wstring::npos, "Windows offline OCR recognizes rendered text");
    }

    // 6. CNG bcrypt file hashing against NIST "abc" test vector
    {
        wchar_t tmpDir[MAX_PATH]{};
        GetTempPathW(MAX_PATH, tmpDir);
        std::wstring fpath = std::wstring(tmpDir) + L"zipshot_hash_test.bin";
        HANDLE f = CreateFileW(fpath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
        DWORD wr = 0;
        WriteFile(f, "abc", 3, &wr, nullptr);
        CloseHandle(f);

        tools::FileHashes h;
        std::wstring err;
        bool ok = tools::ComputeFileHashes(fpath, h, err);
        DeleteFileW(fpath.c_str());
        Check(ok &&
              h.md5 == L"900150983cd24fb0d6963f7d28e17f72" &&
              h.sha1 == L"a9993e364706816aba3e25717850c26c9cd0d89d" &&
              h.sha256 == L"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
              "CNG bcrypt matches exact NIST MD5/SHA-1/SHA-256 test vectors");
    }

    std::printf("%d assertions, %d failures\n", g_pass + g_fail, g_fail);
    return g_fail ? 1 : 0;
}
