#pragma once
#include "common.h"
#include <string>
#include <vector>

namespace tools {

struct QrResult {
    std::wstring text;
    int version = 0;
    int eccLevel = 0;
};

// Pure QR decode/encode (unit-testable, no UI).
std::vector<QrResult> DecodeQrFromImage(const Image& img);
bool GenerateQrImage(const std::wstring& text, int scale, int border, Image& out);

// Pure offline Windows OCR (unit-testable, no UI).
bool RecognizeTextFromImage(const Image& img, std::wstring& outText, std::wstring& outError);

// Pure file hashing via Windows CNG bcrypt (MD5 / SHA-1 / SHA-256).
struct FileHashes {
    std::wstring md5;
    std::wstring sha1;
    std::wstring sha256;
};
bool ComputeFileHashes(const std::wstring& path, FileHashes& out, std::wstring& outError);

// Interactive tool entry points (always called on the main UI thread).
void RunQrScanScreen();
void RunQrScanImage(const std::wstring& path);
void RunQrGenerator();
void RunOcrScreen();
void RunOcrImage(const std::wstring& path);
void RunColorPicker();
void RunScreenRuler();
void RunPinScreen();
void RunPinImage(const std::wstring& path);
void RunHashCheck(const std::wstring& initialPath = L"");

// Cleanup any open modeless tool windows on app exit.
void ShutdownTools();

}  // namespace tools
