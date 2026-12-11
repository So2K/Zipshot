#include "settings_dialog.h"
#include "common.h"
#include "sharex_import.h"
#include "updater.h"
#include <commdlg.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

// ShareX-style dark Settings dialog with left category sidebar and live interactive Hotkey rebinding.
// Covers every setting in zipshot.ini ([main], [region], [record], [hotkeys]) and applies changes live.

void ReloadHotkeys();

namespace {

const COLORREF kBg = RGB(39, 39, 39), kSidebar = RGB(31, 31, 34), kPanel = RGB(45, 45, 49),
               kField = RGB(32, 32, 36), kBtn = RGB(56, 56, 62), kBtnHover = RGB(68, 68, 76),
               kAccent = RGB(0, 138, 255), kAccentHover = RGB(30, 156, 255), kBorder = RGB(58, 58, 64),
               kText = RGB(233, 235, 238), kDim = RGB(150, 154, 160), kOk = RGB(76, 192, 92), kFail = RGB(224, 68, 68);

struct TabDef { SettingsTab tab; const wchar_t* ru; const wchar_t* en; };
const TabDef kTabs[] = {
    {ST_General,       L"Основные",          L"General"},
    {ST_Notifications, L"Звуки и тосты",     L"Notifications"},
    {ST_AfterCapture,  L"После захвата",     L"After capture"},
    {ST_Paths,         L"Пути и имена",      L"Paths & naming"},
    {ST_Image,         L"Изображение",       L"Image"},
    {ST_Capture,       L"Захват области",    L"Region capture"},
    {ST_Recorder,      L"Запись экрана",     L"Screen recorder"},
    {ST_Hotkeys,       L"Хоткеи",            L"Hotkeys"},
};
constexpr int kTabCount = (int)(sizeof(kTabs) / sizeof(kTabs[0]));

struct HotkeyRowDef {
    const wchar_t* iniKey;
    const wchar_t* ru;
    const wchar_t* en;
    const wchar_t* defIni;
};
const HotkeyRowDef kHkRows[] = {
    {L"Region",        L"Захват области",                 L"Capture region",                  L"Ctrl+PrintScreen"},
    {L"Full",          L"Захват всего экрана",            L"Capture entire screen",           L"PrintScreen"},
    {L"Window",        L"Захват активного окна",          L"Capture active window",           L"Alt+PrintScreen"},
    {L"ActiveMonitor", L"Захват активного монитора",      L"Capture active monitor",          L""},
    {L"LastRegion",    L"Захват последней области",       L"Capture last region",             L""},
    {L"Video",         L"Старт/стоп записи экрана (MP4)", L"Start/Stop recording (MP4)",      L"Shift+PrintScreen"},
    {L"Gif",           L"Старт/стоп записи экрана (GIF)", L"Start/Stop recording (GIF)",      L"Ctrl+Shift+PrintScreen"},
};
constexpr int kHkCount = (int)(sizeof(kHkRows) / sizeof(kHkRows[0]));

enum CtrlKind { CK_Check, CK_Edit, CK_Int, CK_Choice, CK_Button, CK_Hotkey };

struct Ctrl {
    CtrlKind kind;
    int id = 0;
    const wchar_t* sec = nullptr;
    const wchar_t* key = nullptr;
    std::wstring label;
    std::wstring value;
    std::vector<std::wstring> choices;      // display labels
    std::vector<std::wstring> choiceVals;   // ini values
    int choiceIdx = 0;
    bool checked = false;
    int minVal = 0, maxVal = 100000;
    int hkIndex = -1;                       // for CK_Hotkey
    RECT r{};
    RECT clearRect{};                       // for CK_Hotkey clear 'x' button
    HWND edit = nullptr;
    bool primary = false;
};

struct SettingsDlg {
    HWND hwnd = nullptr;
    UINT dpi = 96;
    HFONT font = nullptr, bold = nullptr, titleFont = nullptr;
    HBRUSH fieldBrush = nullptr;
    SettingsTab activeTab = ST_General;
    int hoverTab = -1;
    int hoverCtrl = -1;
    int hoverClear = -1;
    std::atomic<int> recordingHk{-1};  // index into kHkRows currently capturing a key press, or -1
    int scrollY = 0, maxScroll = 0;
    bool cachedElevatedAutostart = false;
    std::shared_ptr<std::atomic_bool> alive = std::make_shared<std::atomic_bool>(true);
    std::vector<Ctrl> ctrls;
    RECT iniBtnRect{};
    bool hoverIniBtn = false;

    int S(int v) const { return MulDiv(v, (int)dpi, 96); }
    int SidebarW() const { return S(176); }

    RECT TabRect(int i) const {
        int y = S(14) + i * S(34);
        return {S(8), y, SidebarW() - S(8), y + S(30)};
    }

    void RefreshElevatedAutostartAsync() {
        auto aliveFlag = alive;
        std::thread([aliveFlag] {
            bool on = ElevatedAutostartEnabled();
            if (!aliveFlag->load()) return;
            RunOnMain([aliveFlag, on] {
                if (!aliveFlag->load()) return;
                SettingsDialogRefresh();
                (void)on;
            });
        }).detach();
    }

    void ClearEdits() {
        // Move out first so any synchronous EN_KILLFOCUS during DestroyWindow sees an empty `ctrls`!
        auto old = std::move(ctrls);
        ctrls.clear();
        hoverCtrl = hoverClear = -1;
        recordingHk.store(-1);
        for (auto& c : old) {
            if (c.edit) DestroyWindow(c.edit);
        }
    }

    static std::wstring ReadIni(const wchar_t* sec, const wchar_t* key, const wchar_t* def) {
        return IniString(sec, key, def);
    }
    static bool ReadIniBool(const wchar_t* sec, const wchar_t* key, bool def) {
        return IniInt(sec, key, def ? 1 : 0) != 0;
    }
    static void WriteIni(const wchar_t* sec, const wchar_t* key, const std::wstring& val) {
        EnsureUnicodeIni();
        WritePrivateProfileStringW(sec, key, val.c_str(), ZipshotIni().c_str());
    }

    void ApplyLive() {
        LoadSettings();
        MainWindowRefresh();
    }

    std::wstring CurrentHotkeyText(int idx) const {
        std::wstring ini = ZipshotIni();
        wchar_t probe[8]{};
        bool configured = GetPrivateProfileSectionW(L"hotkeys", probe, (DWORD)std::size(probe), ini.c_str()) > 0;
        std::wstring raw = configured ? IniString(L"hotkeys", kHkRows[idx].iniKey, L"") : kHkRows[idx].defIni;
        size_t semi = raw.find(L';');
        if (semi != std::wstring::npos) raw = raw.substr(0, semi);
        UINT mods = 0, vk = 0;
        if (!ParseHotkeyText(raw, mods, vk)) return Tr(L"Не назначено", L"None");
        return HotkeyDisplayText(mods, vk);
    }

    bool IsHotkeyRegistered(int idx) const {
        std::wstring ini = ZipshotIni();
        wchar_t probe[8]{};
        bool configured = GetPrivateProfileSectionW(L"hotkeys", probe, (DWORD)std::size(probe), ini.c_str()) > 0;
        std::wstring raw = configured ? IniString(L"hotkeys", kHkRows[idx].iniKey, L"") : kHkRows[idx].defIni;
        size_t semi = raw.find(L';');
        if (semi != std::wstring::npos) raw = raw.substr(0, semi);
        UINT mods = 0, vk = 0;
        if (!ParseHotkeyText(raw, mods, vk)) return true;  // disabled = neutral
        std::wstring disp = HotkeyDisplayText(mods, vk);
        for (const auto& h : HotkeyStatus())
            if (h.keys == disp) return h.registered;
        return false;
    }

    void EnsureHotkeysSectionMaterialized() {
        std::wstring ini = ZipshotIni();
        wchar_t probe[8]{};
        if (GetPrivateProfileSectionW(L"hotkeys", probe, (DWORD)std::size(probe), ini.c_str()) > 0) return;
        EnsureUnicodeIni();
        for (int i = 0; i < kHkCount; ++i)
            WritePrivateProfileStringW(L"hotkeys", kHkRows[i].iniKey, kHkRows[i].defIni, ini.c_str());
    }

    void SaveHotkey(int idx, const std::wstring& iniText) {
        EnsureHotkeysSectionMaterialized();
        WriteIni(L"hotkeys", kHkRows[idx].iniKey, iniText);
        ReloadHotkeys();
    }

    void BuildTab() {
        ClearEdits();
        RECT rc{};
        GetClientRect(hwnd, &rc);
        int x0 = SidebarW() + S(22);
        int contentW = std::max(S(360), (int)(rc.right - x0 - S(22)));
        int y = S(58) - scrollY;
        int nextId = 1000;

        auto addCheck = [&](const wchar_t* sec, const wchar_t* key, bool def, const wchar_t* ru, const wchar_t* en, int customId = 0) {
            Ctrl c;
            c.kind = CK_Check;
            c.id = customId ? customId : nextId++;
            c.sec = sec;
            c.key = key;
            c.label = Tr(ru, en);
            c.checked = sec ? ReadIniBool(sec, key, def) : def;
            c.r = {x0, y, x0 + contentW, y + S(26)};
            ctrls.push_back(std::move(c));
            y += S(30);
        };

        auto addChoice = [&](const wchar_t* sec, const wchar_t* key, const wchar_t* def, const wchar_t* ru, const wchar_t* en,
                             std::vector<std::wstring> labels, std::vector<std::wstring> vals, int customId = 0) {
            Ctrl c;
            c.kind = CK_Choice;
            c.id = customId ? customId : nextId++;
            c.sec = sec;
            c.key = key;
            c.label = Tr(ru, en);
            c.choices = std::move(labels);
            c.choiceVals = std::move(vals);
            std::wstring cur = sec ? ReadIni(sec, key, def) : def;
            c.choiceIdx = -1;
            for (size_t i = 0; i < c.choiceVals.size(); ++i)
                if (_wcsicmp(cur.c_str(), c.choiceVals[i].c_str()) == 0) { c.choiceIdx = (int)i; break; }
            if (c.choiceIdx < 0) {
                if (!cur.empty()) {
                    c.choices.push_back(cur);
                    c.choiceVals.push_back(cur);
                    c.choiceIdx = (int)c.choiceVals.size() - 1;
                } else {
                    c.choiceIdx = 0;
                }
            }
            c.r = {x0, y, x0 + contentW, y + S(28)};
            ctrls.push_back(std::move(c));
            y += S(36);
        };

        auto addEdit = [&](const wchar_t* sec, const wchar_t* key, const wchar_t* def, const wchar_t* ru, const wchar_t* en,
                           bool isInt = false, int lo = 0, int hi = 100000, int browseId = 0) {
            Ctrl c;
            c.kind = isInt ? CK_Int : CK_Edit;
            c.id = nextId++;
            c.sec = sec;
            c.key = key;
            c.label = Tr(ru, en);
            c.value = ReadIni(sec, key, def);
            c.minVal = lo;
            c.maxVal = hi;
            int labelW = S(210);
            int rightPad = browseId ? S(88) : 0;
            c.r = {x0, y, x0 + contentW - rightPad, y + S(28)};
            int ex = x0 + labelW;
            int ew = std::max(S(80), (int)(c.r.right - ex - S(6)));
            c.edit = CreateWindowExW(0, L"EDIT", c.value.c_str(),
                                     WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                     ex + S(6), y + S(5), ew - S(12), S(18), hwnd, (HMENU)(INT_PTR)c.id, g_inst, nullptr);
            SendMessageW(c.edit, WM_SETFONT, (WPARAM)font, TRUE);
            ctrls.push_back(std::move(c));
            if (browseId) {
                Ctrl b;
                b.kind = CK_Button;
                b.id = browseId;
                b.label = Tr(L"Обзор...", L"Browse...");
                b.r = {x0 + contentW - S(80), y, x0 + contentW, y + S(28)};
                ctrls.push_back(std::move(b));
            }
            y += S(36);
        };

        auto addBtnRow = [&](std::vector<std::tuple<int, std::wstring, int, bool>> btns) {
            int bx = x0;
            for (auto& [id, txt, w, pri] : btns) {
                Ctrl b;
                b.kind = CK_Button;
                b.id = id;
                b.label = txt;
                b.primary = pri;
                b.r = {bx, y, bx + S(w), y + S(30)};
                ctrls.push_back(std::move(b));
                bx += S(w) + S(10);
            }
            y += S(38);
        };

        switch (activeTab) {
        case ST_General:
            addChoice(nullptr, nullptr, IsEnglish() ? L"en" : L"ru", L"Язык интерфейса", L"Interface language",
                      {L"Русский", L"English"}, {L"ru", L"en"}, 201);
            addCheck(nullptr, nullptr, AutostartEnabled(), L"Запускать Zipshot при входе в Windows", L"Run Zipshot at Windows startup", 202);
            addCheck(nullptr, nullptr, cachedElevatedAutostart, L"Всегда запускать от администратора (без UAC, поверх админ-программ)",
                     L"Always run as Administrator at login (no UAC, works over admin apps)", 208);
            addCheck(L"main", L"HighPriority", true, L"Высокий приоритет процесса (High Priority)", L"High process priority (High Priority)", 206);
            addCheck(L"main", L"LowLevelHotkeys", true, L"Перехват хоткеев поверх игр и программ (WH_KEYBOARD_LL)",
                     L"Low-level hotkey hook over games & apps (WH_KEYBOARD_LL)", 207);
            addCheck(L"main", L"AutoUpdate", true, L"Автоматически проверять обновления при запуске", L"Check for updates automatically on startup");
            addChoice(L"main", L"Renderer", L"auto", L"Рендерер оверлея / редактора", L"Overlay / editor renderer",
                      {Tr(L"Авто (GPU → CPU при нагрузке)", L"Auto (GPU → CPU under load)"), L"GPU (Direct2D)", L"CPU (WARP)"},
                      {L"auto", L"gpu", L"cpu"});
            y += S(6);
            if (!IsProcessElevated()) {
                addBtnRow({
                    {209, Tr(L"Перезапустить от имени администратора", L"Restart as Administrator"), 310, true},
                });
            }
            addBtnRow({
                {203, Tr(L"Проверить обновления", L"Check for updates"), 185, IsProcessElevated()},
                {204, Tr(L"Импорт настроек ShareX...", L"Import ShareX settings..."), 205, false},
            });
            break;

        case ST_Notifications:
            addCheck(L"main", L"Sound", true, L"Включить звуки (общий переключатель)", L"Enable sounds (master switch)", 205);
            addCheck(L"main", L"SoundCapture", true, L"Звук после захвата скриншота", L"Play sound after capture");
            addCheck(L"main", L"SoundDone", true, L"Звук после сохранения файла", L"Play sound after task completed");
            addCheck(L"main", L"SoundAction", true, L"Звук действия в редакторе / копирования", L"Play sound after action");
            y += S(6);
            addCheck(L"main", L"AfterToast", true, L"Показывать всплывающее уведомление в углу", L"Show toast notification after capture");
            addEdit(L"main", L"ToastSeconds", L"3", L"Длительность показа тоста, сек", L"Toast duration (seconds)");
            addEdit(L"main", L"ToastFadeSeconds", L"1", L"Длительность затухания, сек", L"Toast fade duration (seconds)");
            break;

        case ST_AfterCapture:
            addCheck(L"main", L"AfterCopy", true, L"Копировать изображение в буфер обмена", L"Copy image to clipboard");
            addCheck(L"main", L"AfterSave", true, L"Сохранять изображение в файл", L"Save image to file");
            addCheck(L"main", L"AfterToast", true, L"Показывать всплывающее уведомление", L"Show toast notification");
            addCheck(L"main", L"AfterEditor", false, L"Открывать сразу в редакторе изображений", L"Open in image editor");
            break;

        case ST_Paths:
            addEdit(L"main", L"SaveDir", SaveDirRoot().c_str(), L"Папка сохранения скриншотов", L"Screenshots folder", false, 0, 0, 210);
            addEdit(L"main", L"SubFolderPattern", L"%y-%mo", L"Шаблон подпапки", L"Sub-folder pattern");
            addEdit(L"main", L"NamePattern", L"%pn_%ra{10}", L"Шаблон имени файла", L"File name pattern");
            addEdit(L"main", L"NamePatternWindow", L"%pn_%ra{10}", L"Шаблон имени (активное окно)", L"Active window name pattern");
            break;

        case ST_Image:
            addEdit(L"main", L"JpegOverKB", L"2048", L"Авто-JPEG если PNG > (КБ, 0=выкл)", L"Auto JPEG if PNG > (KB, 0=off)", true, 0, 100000);
            addEdit(L"main", L"JpegQuality", L"90", L"Качество JPEG (1–100)", L"JPEG quality (1–100)", true, 1, 100);
            break;

        case ST_Capture:
            addCheck(L"main", L"ShowCursor", true, L"Показывать курсор на скриншотах", L"Show cursor in screenshots");
            addCheck(L"region", L"QuickCrop", true, L"Быстрый захват области при отпускании ЛКМ", L"Quick crop on mouse release");
            addCheck(L"region", L"DetectWindows", true, L"Определять окна при наведении", L"Detect windows on hover");
            addCheck(L"region", L"DetectControls", false, L"Определять мелкие элементы внутри окон", L"Detect child controls inside windows");
            addCheck(L"region", L"UseDimming", true, L"Затемнять фон вокруг выделения", L"Dim background outside region");
            addEdit(L"region", L"BackgroundDimStrength", L"10", L"Сила затемнения фона (%)", L"Background dim strength (%)", true, 0, 90);
            addCheck(L"region", L"ShowMagnifier", true, L"Показывать лупу у курсора", L"Show magnifier");
            addCheck(L"region", L"UseSquareMagnifier", false, L"Квадратная лупа вместо круглой", L"Square magnifier");
            addCheck(L"region", L"ShowInfo", true, L"Показывать координаты и размер", L"Show position and size info");
            addCheck(L"region", L"ShowCrosshair", false, L"Перекрестие во весь экран", L"Screen-wide crosshair");
            addCheck(L"region", L"EnableAnimations", true, L"Анимация пунктирной рамки", L"Animated dashed border");
            break;

        case ST_Recorder:
            addChoice(L"record", L"Backend", L"auto", L"Движок записи (GPU)", L"Recording engine (GPU)",
                      {Tr(L"Авто (Native Zero-Copy GPU -> FFmpeg)", L"Auto (Native Zero-Copy GPU -> FFmpeg)"),
                       Tr(L"Нативный Zero-Copy GPU (VRAM)", L"Native Zero-Copy GPU (VRAM)"),
                       Tr(L"FFmpeg (NVENC/AMF/QSV/x264)", L"FFmpeg (NVENC/AMF/QSV/x264)")},
                      {L"auto", L"gpu_native", L"ffmpeg"});
            addChoice(L"record", L"MaxHeight", L"1080", L"Макс. разрешение видео", L"Max video resolution",
                      {Tr(L"1080p (рекомендуется для Telegram)", L"1080p (recommended for Telegram)"),
                       Tr(L"720p (ультра-лёгкий файл)", L"720p (ultra-light file)"),
                       L"1440p",
                       Tr(L"Оригинал (без сжатия)", L"Original (native)")},
                      {L"1080", L"720", L"1440", L"0"});
            addChoice(L"record", L"AudioSource", L"", L"Источник звука", L"Audio source",
                      {Tr(L"Без звука", L"None"), Tr(L"Звук системы (ПК)", L"System audio (PC)"),
                       Tr(L"Микрофон", L"Microphone"), Tr(L"Система + Микрофон", L"System + Microphone")},
                      {L"", L"wasapi:system", L"wasapi:mic", L"wasapi:both"});
            addChoice(L"record", L"AudioCodec", L"aac", L"Кодек звука", L"Audio codec",
                      {L"AAC", L"Opus", L"MP3"}, {L"aac", L"opus", L"mp3"});
            addEdit(L"record", L"AudioBitrate", L"128", L"Битрейт звука (kbps)", L"Audio bitrate (kbps)", true, 32, 512);
            addEdit(L"record", L"VideoFps", L"30", L"FPS видео (1–120)", L"Video FPS (1–120)", true, 1, 120);
            addEdit(L"record", L"GifFps", L"15", L"FPS GIF (1–60)", L"GIF FPS (1–60)", true, 1, 60);
            addEdit(L"record", L"X264Crf", L"23", L"Качество x264 CRF (0–51)", L"x264 CRF (0–51)", true, 0, 51);
            addEdit(L"record", L"NvencCq", L"23", L"Качество NVENC CQ (0–51)", L"NVENC CQ (0–51)", true, 0, 51);
            addCheck(L"record", L"ShowCursor", true, L"Показывать курсор при записи видео", L"Show cursor in video recording");
            addCheck(L"record", L"FollowCursor", false, L"Слежение за курсором по умолчанию", L"Cursor follow enabled by default");
            addCheck(L"record", L"AutoStart", true, L"Автостарт записи сразу после выбора области", L"Auto-start recording after region select");
            addEdit(L"main", L"FFmpeg", L"", L"Путь к ffmpeg.exe (пусто = авто)", L"ffmpeg.exe path (empty = auto)", false, 0, 0, 211);
            break;

        case ST_Hotkeys:
            for (int i = 0; i < kHkCount; ++i) {
                Ctrl c;
                c.kind = CK_Hotkey;
                c.id = 300 + i;
                c.hkIndex = i;
                c.label = Tr(kHkRows[i].ru, kHkRows[i].en);
                c.value = CurrentHotkeyText(i);
                c.checked = IsHotkeyRegistered(i);
                c.r = {x0, y, x0 + contentW - S(34), y + S(32)};
                c.clearRect = {x0 + contentW - S(28), y + S(2), x0 + contentW, y + S(30)};
                ctrls.push_back(std::move(c));
                y += S(38);
            }
            y += S(10);
            addBtnRow({
                {220, Tr(L"Сбросить по умолчанию", L"Reset defaults"), 185, false},
                {221, Tr(L"Перехватить хоткеи заново", L"Re-register hotkeys"), 205, true},
            });
            break;
        }
        int contentHeight = (y + scrollY) - S(58);
        int viewportH = std::max(S(100), (int)(rc.bottom - S(58) - S(42)));
        maxScroll = std::max(0, contentHeight - viewportH);
        if (scrollY > maxScroll) {
            scrollY = maxScroll;
        }
        for (auto& c : ctrls) {
            if (c.edit) {
                bool vis = c.r.top >= S(48) && c.r.bottom <= rc.bottom - S(38);
                ShowWindow(c.edit, vis ? SW_SHOW : SW_HIDE);
            }
        }
        iniBtnRect = {S(10), rc.bottom - S(42), SidebarW() - S(10), rc.bottom - S(12)};
        InvalidateRect(hwnd, nullptr, FALSE);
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

    void Paint(HDC wdc) {
        RECT rc{};
        GetClientRect(hwnd, &rc);
        if (rc.right <= 0 || rc.bottom <= 0) return;
        HDC dc = CreateCompatibleDC(wdc);
        HBITMAP bmp = CreateCompatibleBitmap(wdc, rc.right, rc.bottom);
        HGDIOBJ ob = SelectObject(dc, bmp);
        HGDIOBJ of = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);

        FillC(dc, rc, kBg);
        // Left ShareX category sidebar
        int sw = SidebarW();
        FillC(dc, {0, 0, sw, rc.bottom}, kSidebar);
        FillC(dc, {sw - 1, 0, sw, rc.bottom}, kBorder);

        for (int i = 0; i < kTabCount; ++i) {
            RECT tr = TabRect(i);
            bool active = kTabs[i].tab == activeTab;
            bool hov = i == hoverTab;
            if (active) {
                FillC(dc, tr, kPanel);
                FillC(dc, {tr.left, tr.top + S(4), tr.left + S(3), tr.bottom - S(4)}, kAccent);
            } else if (hov) {
                FillC(dc, tr, RGB(40, 40, 45));
            }
            SelectObject(dc, active ? bold : font);
            SetTextColor(dc, active ? RGB(255, 255, 255) : kText);
            RECT txt{tr.left + S(12), tr.top, tr.right - S(6), tr.bottom};
            DrawTextW(dc, Tr(kTabs[i].ru, kTabs[i].en), -1, &txt, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        }

        // Bottom-left "Open zipshot.ini" utility button
        iniBtnRect = {S(10), rc.bottom - S(42), sw - S(10), rc.bottom - S(12)};
        FillC(dc, iniBtnRect, hoverIniBtn ? kBtnHover : kBtn);
        FrameC(dc, iniBtnRect, kBorder);
        SelectObject(dc, font);
        SetTextColor(dc, kDim);
        DrawTextW(dc, L"zipshot.ini", -1, &iniBtnRect, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

        // Header title on right panel
        int x0 = sw + S(22);
        RECT hdr{x0, S(14), rc.right - S(22), S(46)};
        SelectObject(dc, titleFont);
        SetTextColor(dc, kText);
        for (int i = 0; i < kTabCount; ++i)
            if (kTabs[i].tab == activeTab)
                DrawTextW(dc, Tr(kTabs[i].ru, kTabs[i].en), -1, &hdr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        FillC(dc, {x0, S(48), rc.right - S(22), S(49)}, kBorder);

        // Controls (clipped between header and footer for smooth scrolling)
        int savedClip = SaveDC(dc);
        IntersectClipRect(dc, sw, S(50), rc.right, std::max((int)S(51), (int)rc.bottom - S(38)));
        for (int i = 0; i < (int)ctrls.size(); ++i) {
            const Ctrl& c = ctrls[i];
            bool hov = i == hoverCtrl;
            SelectObject(dc, font);
            if (c.kind == CK_Check) {
                int bs = S(16);
                RECT box{c.r.left, (c.r.top + c.r.bottom - bs) / 2, c.r.left + bs, (c.r.top + c.r.bottom + bs) / 2};
                FillC(dc, box, c.checked ? kAccent : (hov ? kBtnHover : kField));
                FrameC(dc, box, c.checked ? kAccent : kBorder);
                if (c.checked) {
                    HPEN pen = CreatePen(PS_SOLID, std::max(2, S(2)), RGB(255, 255, 255));
                    HGDIOBJ op = SelectObject(dc, pen);
                    POINT pts[3] = {{box.left + bs * 3 / 16, box.top + bs * 8 / 16},
                                    {box.left + bs * 7 / 16, box.top + bs * 12 / 16},
                                    {box.left + bs * 13 / 16, box.top + bs * 4 / 16}};
                    Polyline(dc, pts, 3);
                    SelectObject(dc, op);
                    DeleteObject(pen);
                }
                SetTextColor(dc, hov ? RGB(255, 255, 255) : kText);
                RECT tr{box.right + S(10), c.r.top, c.r.right, c.r.bottom};
                DrawTextW(dc, c.label.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            } else if (c.kind == CK_Choice) {
                int labelW = S(210);
                RECT lr{c.r.left, c.r.top, c.r.left + labelW - S(8), c.r.bottom};
                SetTextColor(dc, kText);
                DrawTextW(dc, c.label.c_str(), -1, &lr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                RECT box{c.r.left + labelW, c.r.top, c.r.right, c.r.bottom};
                FillC(dc, box, hov ? kBtnHover : kField);
                FrameC(dc, box, hov ? kAccent : kBorder);
                RECT tr{box.left + S(10), box.top, box.right - S(24), box.bottom};
                const std::wstring& cur = c.choiceIdx >= 0 && c.choiceIdx < (int)c.choices.size() ? c.choices[c.choiceIdx] : L"";
                DrawTextW(dc, cur.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                RECT ar{box.right - S(22), box.top, box.right - S(6), box.bottom};
                SetTextColor(dc, kDim);
                DrawTextW(dc, L"▾", -1, &ar, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            } else if (c.kind == CK_Edit || c.kind == CK_Int) {
                int labelW = S(210);
                RECT lr{c.r.left, c.r.top, c.r.left + labelW - S(8), c.r.bottom};
                SetTextColor(dc, kText);
                DrawTextW(dc, c.label.c_str(), -1, &lr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                RECT box{c.r.left + labelW, c.r.top, c.r.right, c.r.bottom};
                FillC(dc, box, kField);
                FrameC(dc, box, GetFocus() == c.edit ? kAccent : kBorder);
            } else if (c.kind == CK_Button) {
                COLORREF bg = c.primary ? (hov ? kAccentHover : kAccent) : (hov ? kBtnHover : kBtn);
                SetDCBrushColor(dc, bg);
                SetDCPenColor(dc, c.primary ? kAccent : kBorder);
                HGDIOBJ ob2 = SelectObject(dc, GetStockObject(DC_BRUSH));
                HGDIOBJ op2 = SelectObject(dc, GetStockObject(DC_PEN));
                RoundRect(dc, c.r.left, c.r.top, c.r.right, c.r.bottom, S(5), S(5));
                SelectObject(dc, ob2);
                SelectObject(dc, op2);
                SelectObject(dc, c.primary ? bold : font);
                SetTextColor(dc, RGB(255, 255, 255));
                RECT tr = c.r;
                DrawTextW(dc, c.label.c_str(), -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            } else if (c.kind == CK_Hotkey) {
                bool rec = recordingHk == c.hkIndex;
                int keyBoxW = S(188);
                // Status dot
                RECT dot{c.r.left, (c.r.top + c.r.bottom - S(8)) / 2, c.r.left + S(8), (c.r.top + c.r.bottom + S(8)) / 2};
                bool assigned = c.value != Tr(L"Не назначено", L"None");
                FillC(dc, dot, !assigned ? kDim : c.checked ? kOk : kFail);
                // Description
                RECT lr{c.r.left + S(16), c.r.top, c.r.right - keyBoxW - S(8), c.r.bottom};
                SetTextColor(dc, kText);
                DrawTextW(dc, c.label.c_str(), -1, &lr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                // Key capture button
                RECT kb{c.r.right - keyBoxW, c.r.top + S(2), c.r.right, c.r.bottom - S(2)};
                FillC(dc, kb, rec ? kAccent : (hov ? kBtnHover : kField));
                FrameC(dc, kb, rec ? RGB(255, 255, 255) : (hov ? kAccent : kBorder));
                SelectObject(dc, rec ? bold : font);
                SetTextColor(dc, rec ? RGB(255, 255, 255) : (assigned ? kText : kDim));
                std::wstring ktxt = rec ? Tr(L"Нажмите клавишу...", L"Press a key...") : c.value;
                DrawTextW(dc, ktxt.c_str(), -1, &kb, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                // Clear '×' button
                bool cHov = i == hoverClear;
                FillC(dc, c.clearRect, cHov ? RGB(150, 48, 48) : kBtn);
                FrameC(dc, c.clearRect, kBorder);
                SetTextColor(dc, kText);
                RECT cr = c.clearRect;
                DrawTextW(dc, L"×", -1, &cr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }
        }
        RestoreDC(dc, savedClip);

        // Extra helpful footer notes on specific tabs
        SelectObject(dc, font);
        SetTextColor(dc, kDim);
        RECT foot{x0, rc.bottom - S(34), rc.right - S(22), rc.bottom - S(10)};
        if (activeTab == ST_General) {
            std::wstring info = std::wstring(L"Zipshot ") + updater::kAppVersion + L"  •  " + updater::StatusText();
            DrawTextW(dc, info.c_str(), -1, &foot, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        } else if (activeTab == ST_Paths) {
            DrawTextW(dc, Tr(L"Токены: %pn процесс, %t заголовок, %y год, %mo месяц, %d день, %h:%mi:%s время, %ra{10} случайные",
                             L"Tokens: %pn process, %t title, %y year, %mo month, %d day, %h:%mi:%s time, %ra{10} random"),
                      -1, &foot, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        } else if (activeTab == ST_Hotkeys) {
            DrawTextW(dc, Tr(L"Кликните по полю хоткея и нажмите новую комбинацию (Esc — отмена, × — снять хоткей)",
                             L"Click a hotkey box and press a new combo (Esc cancels, × clears binding)"),
                      -1, &foot, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        }

        BitBlt(wdc, 0, 0, rc.right, rc.bottom, dc, 0, 0, SRCCOPY);
        SelectObject(dc, of);
        SelectObject(dc, ob);
        DeleteObject(bmp);
        DeleteDC(dc);
    }

    ~SettingsDlg() {
        alive->store(false);
        ClearEdits();
        if (font) DeleteObject(font);
        if (bold) DeleteObject(bold);
        if (titleFont) DeleteObject(titleFont);
        if (fieldBrush) DeleteObject(fieldBrush);
    }
};

SettingsDlg* g_sd = nullptr;
// The hook can run while the UI is constructing or destroying this dialog.
std::mutex g_hookDialogMutex;
SettingsDlg* g_hookDialog = nullptr;

bool BrowseFolder(HWND owner, std::wstring& path) {
    IFileDialog* pfd = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&pfd)))) return false;
    DWORD opts = 0;
    pfd->GetOptions(&opts);
    pfd->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    bool ok = false;
    if (SUCCEEDED(pfd->Show(owner))) {
        IShellItem* psi = nullptr;
        if (SUCCEEDED(pfd->GetResult(&psi))) {
            PWSTR psz = nullptr;
            if (SUCCEEDED(psi->GetDisplayName(SIGDN_FILESYSPATH, &psz)) && psz) {
                path = psz;
                CoTaskMemFree(psz);
                ok = true;
            }
            psi->Release();
        }
    }
    pfd->Release();
    return ok;
}

bool BrowseExe(HWND owner, std::wstring& path) {
    wchar_t buf[MAX_PATH]{};
    wcsncpy_s(buf, path.c_str(), _TRUNCATE);
    OPENFILENAMEW ofn{sizeof(ofn)};
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = L"FFmpeg (ffmpeg.exe)\0ffmpeg.exe;*.exe\0All files\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (!GetOpenFileNameW(&ofn)) return false;
    path = buf;
    return true;
}

LRESULT CALLBACK SettingsProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    SettingsDlg* d = g_sd;
    if (!d) return DefWindowProcW(h, m, w, l);
    switch (m) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        d->Paint(dc);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_CTLCOLOREDIT:
        SetTextColor((HDC)w, kText);
        SetBkColor((HDC)w, kField);
        return (LRESULT)d->fieldBrush;
    case WM_COMMAND: {
        int id = LOWORD(w), code = HIWORD(w);
        if (code == EN_CHANGE || code == EN_KILLFOCUS) {
            for (auto& c : d->ctrls) {
                if (c.id == id && c.edit) {
                    wchar_t buf[1024]{};
                    GetWindowTextW(c.edit, buf, (int)std::size(buf));
                    c.value = buf;
                    if (c.kind == CK_Int) {
                        if (code == EN_KILLFOCUS) {
                            int v = std::clamp(_wtoi(buf), c.minVal, c.maxVal);
                            c.value = std::to_wstring(v);
                            SetWindowTextW(c.edit, c.value.c_str());
                            d->WriteIni(c.sec, c.key, c.value);
                            d->ApplyLive();
                        }
                    } else {
                        d->WriteIni(c.sec, c.key, c.value);
                        if (code == EN_KILLFOCUS) d->ApplyLive();
                    }
                    break;
                }
            }
            if (code == EN_KILLFOCUS) InvalidateRect(h, nullptr, FALSE);
        } else if (code == EN_SETFOCUS) {
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    }
    case WM_SIZE:
        d->BuildTab();
        return 0;
    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(w);
        int next = std::clamp(d->scrollY - (delta * d->S(48)) / WHEEL_DELTA, 0, d->maxScroll);
        if (next != d->scrollY) {
            d->scrollY = next;
            d->BuildTab();
        }
        return 0;
    }
    case WM_DPICHANGED: {
        d->dpi = HIWORD(w);
        if (d->font) DeleteObject(d->font);
        if (d->bold) DeleteObject(d->bold);
        if (d->titleFont) DeleteObject(d->titleFont);
        LOGFONTW lf{};
        wcscpy_s(lf.lfFaceName, L"Segoe UI");
        lf.lfQuality = CLEARTYPE_QUALITY;
        lf.lfCharSet = DEFAULT_CHARSET;
        lf.lfHeight = -MulDiv(9, (int)d->dpi, 72);
        d->font = CreateFontIndirectW(&lf);
        lf.lfWeight = FW_SEMIBOLD;
        d->bold = CreateFontIndirectW(&lf);
        lf.lfHeight = -MulDiv(13, (int)d->dpi, 72);
        d->titleFont = CreateFontIndirectW(&lf);
        if (l) {
            const RECT* nr = (const RECT*)l;
            SetWindowPos(h, nullptr, nr->left, nr->top, nr->right - nr->left, nr->bottom - nr->top, SWP_NOZORDER | SWP_NOACTIVATE);
        }
        d->BuildTab();
        return 0;
    }
    case WM_MOUSEMOVE: {
        POINT p{(short)LOWORD(l), (short)HIWORD(l)};
        int ht = -1, hc = -1, hcl = -1;
        for (int i = 0; i < kTabCount; ++i) {
            RECT tr = d->TabRect(i);
            if (PtInRect(&tr, p)) { ht = i; break; }
        }
        for (int i = 0; i < (int)d->ctrls.size(); ++i) {
            if (d->ctrls[i].kind == CK_Hotkey && PtInRect(&d->ctrls[i].clearRect, p)) { hcl = i; break; }
            if (PtInRect(&d->ctrls[i].r, p)) { hc = i; break; }
        }
        bool hi = PtInRect(&d->iniBtnRect, p) != 0;
        if (ht != d->hoverTab || hc != d->hoverCtrl || hcl != d->hoverClear || hi != d->hoverIniBtn) {
            d->hoverTab = ht;
            d->hoverCtrl = hc;
            d->hoverClear = hcl;
            d->hoverIniBtn = hi;
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONDOWN: {
        POINT p{(short)LOWORD(l), (short)HIWORD(l)};
        SetFocus(h);
        if (PtInRect(&d->iniBtnRect, p)) {
            RunCommand(C_Settings);
            return 0;
        }
        for (int i = 0; i < kTabCount; ++i) {
            RECT tr = d->TabRect(i);
            if (PtInRect(&tr, p)) {
                if (d->activeTab != kTabs[i].tab) {
                    d->activeTab = kTabs[i].tab;
                    d->scrollY = 0;
                    d->BuildTab();
                }
                return 0;
            }
        }
        for (size_t i = 0; i < d->ctrls.size(); ++i) {
            Ctrl& c = d->ctrls[i];
            if (c.kind == CK_Hotkey && PtInRect(&c.clearRect, p)) {
                d->recordingHk = -1;
                d->SaveHotkey(c.hkIndex, L"");
                d->BuildTab();
                return 0;
            }
            if (!PtInRect(&c.r, p)) continue;
            if (c.kind == CK_Check) {
                c.checked = !c.checked;
                if (c.id == 202) SetAutostart(c.checked);
                else if (c.id == 205) SetSoundEnabled(c.checked);
                else if (c.id == 206) {
                    d->WriteIni(L"main", L"HighPriority", c.checked ? L"1" : L"0");
                    ApplyProcessPriority();
                } else if (c.id == 207) {
                    d->WriteIni(L"main", L"LowLevelHotkeys", c.checked ? L"1" : L"0");
                    ReloadHotkeys();
                } else if (c.id == 208) {
                    if (SetElevatedAutostart(c.checked)) d->cachedElevatedAutostart = c.checked;
                    else c.checked = !c.checked;
                    d->BuildTab();
                    return 0;
                } else if (c.sec && c.key) {
                    d->WriteIni(c.sec, c.key, c.checked ? L"1" : L"0");
                    d->ApplyLive();
                }
                InvalidateRect(h, nullptr, FALSE);
                return 0;
            }
            if (c.kind == CK_Choice) {
                HMENU pm = CreatePopupMenu();
                for (size_t k = 0; k < c.choices.size(); ++k)
                    AppendMenuW(pm, MF_STRING | ((int)k == c.choiceIdx ? MF_CHECKED : 0), (UINT_PTR)(k + 1), c.choices[k].c_str());
                POINT sp{c.r.left + d->S(210), c.r.bottom};
                ClientToScreen(h, &sp);
                int sel = TrackPopupMenu(pm, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, sp.x, sp.y, 0, h, nullptr);
                DestroyMenu(pm);
                if (sel > 0 && sel - 1 < (int)c.choiceVals.size()) {
                    c.choiceIdx = sel - 1;
                    if (c.id == 201) {
                        RunCommand(c.choiceVals[c.choiceIdx] == L"en" ? C_LangEn : C_LangRu);
                        d->BuildTab();
                        return 0;
                    }
                    if (c.sec && c.key) {
                        d->WriteIni(c.sec, c.key, c.choiceVals[c.choiceIdx]);
                        d->ApplyLive();
                    }
                    InvalidateRect(h, nullptr, FALSE);
                }
                return 0;
            }
            if (c.kind == CK_Button) {
                if (c.id == 203) { RunCommand(C_CheckUpdate); InvalidateRect(h, nullptr, FALSE); }
                else if (c.id == 204) { RunCommand(C_ImportShareX); d->BuildTab(); }
                else if (c.id == 209) { RunCommand(C_RestartAdmin); }
                else if (c.id == 210) {
                    std::wstring dir = SaveDirRoot();
                    if (BrowseFolder(h, dir)) {
                        d->WriteIni(L"main", L"SaveDir", dir);
                        d->ApplyLive();
                        d->BuildTab();
                    }
                } else if (c.id == 211) {
                    std::wstring exe = d->ReadIni(L"main", L"FFmpeg", L"");
                    if (BrowseExe(h, exe)) {
                        d->WriteIni(L"main", L"FFmpeg", exe);
                        d->ApplyLive();
                        d->BuildTab();
                    }
                } else if (c.id == 220) {
                    WritePrivateProfileStringW(L"hotkeys", nullptr, nullptr, ZipshotIni().c_str());
                    ReloadHotkeys();
                    d->BuildTab();
                } else if (c.id == 221) {
                    ReloadHotkeys();
                    d->BuildTab();
                }
                return 0;
            }
            if (c.kind == CK_Hotkey) {
                int curHk = d->recordingHk.load();
                d->recordingHk.store((curHk == c.hkIndex) ? -1 : c.hkIndex);
                InvalidateRect(h, nullptr, FALSE);
                return 0;
            }
        }
        if (d->recordingHk.load() >= 0) {
            d->recordingHk.store(-1);
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    }
    case WM_ACTIVATE:
        if (LOWORD(w) == WA_INACTIVE && d->recordingHk.load() >= 0) {
            d->recordingHk.store(-1);
            InvalidateRect(h, nullptr, FALSE);
        }
        break;
    case WM_KEYUP:
    case WM_SYSKEYUP:
        if (d->recordingHk.load() >= 0 && (UINT)w == VK_SNAPSHOT) {
            UINT mods = 0;
            if (GetKeyState(VK_CONTROL) & 0x8000) mods |= MOD_CONTROL;
            if (GetKeyState(VK_SHIFT) & 0x8000) mods |= MOD_SHIFT;
            if (GetKeyState(VK_MENU) & 0x8000) mods |= MOD_ALT;
            if ((GetKeyState(VK_LWIN) & 0x8000) || (GetAsyncKeyState(VK_RWIN) & 0x8000)) mods |= MOD_WIN;
            int idx = d->recordingHk.exchange(-1);
            if (idx >= 0) {
                d->SaveHotkey(idx, HotkeyIniText(mods, VK_SNAPSHOT));
                d->BuildTab();
            }
            return 0;
        }
        break;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
        if (d->recordingHk.load() >= 0) {
            UINT vk = (UINT)w;
            if (vk == VK_ESCAPE) {
                d->recordingHk.store(-1);
                InvalidateRect(h, nullptr, FALSE);
                return 0;
            }
            if (vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
                vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT ||
                vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU ||
                vk == VK_LWIN || vk == VK_RWIN) {
                return 0;
            }
            UINT mods = 0;
            if (GetKeyState(VK_CONTROL) & 0x8000) mods |= MOD_CONTROL;
            if (GetKeyState(VK_SHIFT) & 0x8000) mods |= MOD_SHIFT;
            if (GetKeyState(VK_MENU) & 0x8000) mods |= MOD_ALT;
            if ((GetKeyState(VK_LWIN) & 0x8000) || (GetKeyState(VK_RWIN) & 0x8000)) mods |= MOD_WIN;
            int idx = d->recordingHk.exchange(-1);
            if (idx >= 0) {
                d->SaveHotkey(idx, HotkeyIniText(mods, vk));
                d->BuildTab();
            }
            return 0;
        }
        if (w == VK_ESCAPE) {
            DestroyWindow(h);
            return 0;
        }
        break;
    }
    case WM_NCDESTROY:
        {
            std::lock_guard lock(g_hookDialogMutex);
            g_hookDialog = nullptr;
        }
        delete g_sd;
        g_sd = nullptr;
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

}  // namespace

bool SettingsDialogTryCaptureKey(unsigned mods, unsigned vk) {
    if (vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
        vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT ||
        vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU ||
        vk == VK_LWIN || vk == VK_RWIN) {
        return false;
    }
    int idx;
    std::shared_ptr<std::atomic_bool> aliveFlag;
    {
        std::lock_guard lock(g_hookDialogMutex);
        SettingsDlg* d = g_hookDialog;
        if (!d || d->recordingHk.load() < 0 || GetForegroundWindow() != d->hwnd) return false;
        idx = d->recordingHk.exchange(-1);
        if (idx < 0) return false;
        aliveFlag = d->alive;
    }
    RunOnMain([aliveFlag, idx, mods, vk] {
        if (!aliveFlag->load() || !g_sd || !IsWindow(g_sd->hwnd)) return;
        if (vk != VK_ESCAPE) g_sd->SaveHotkey(idx, HotkeyIniText(mods, vk));
        g_sd->BuildTab();
    });
    return true;
}

void SettingsDialogRefresh() {
    if (g_sd && g_sd->hwnd && IsWindow(g_sd->hwnd)) {
        InvalidateRect(g_sd->hwnd, nullptr, FALSE);
    }
}

void OpenSettingsDialog(SettingsTab initialTab) {
    if (g_sd && IsWindow(g_sd->hwnd)) {
        g_sd->activeTab = initialTab;
        g_sd->scrollY = 0;
        g_sd->BuildTab();
        if (IsIconic(g_sd->hwnd)) ShowWindow(g_sd->hwnd, SW_RESTORE);
        SetForegroundWindow(g_sd->hwnd);
        return;
    }
    static bool reg = false;
    if (!reg) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = SettingsProc;
        wc.hInstance = g_inst;
        wc.hIcon = g_icon;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"ZipshotSettingsDialog";
        RegisterClassW(&wc);
        reg = true;
    }
    g_sd = new SettingsDlg;
    g_sd->activeTab = initialTab;

    POINT cp{};
    GetCursorPos(&cp);
    HMONITOR mon = MonitorFromPoint(cp, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    g_sd->dpi = MonitorDpi(mon);

    LOGFONTW lf{};
    wcscpy_s(lf.lfFaceName, L"Segoe UI");
    lf.lfQuality = CLEARTYPE_QUALITY;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfHeight = -MulDiv(9, (int)g_sd->dpi, 72);
    g_sd->font = CreateFontIndirectW(&lf);
    lf.lfWeight = FW_SEMIBOLD;
    g_sd->bold = CreateFontIndirectW(&lf);
    lf.lfHeight = -MulDiv(13, (int)g_sd->dpi, 72);
    g_sd->titleFont = CreateFontIndirectW(&lf);
    g_sd->fieldBrush = CreateSolidBrush(kField);

    RECT wa = mi.rcWork;
    int ww = std::min<int>(g_sd->S(760), (wa.right - wa.left) * 90 / 100);
    int wh = std::min<int>(g_sd->S(610), (wa.bottom - wa.top) * 90 / 100);
    int x = wa.left + ((wa.right - wa.left) - ww) / 2;
    int y = wa.top + ((wa.bottom - wa.top) - wh) / 2;

    HWND h = CreateWindowExW(0, L"ZipshotSettingsDialog", Tr(L"Zipshot — Настройки", L"Zipshot — Settings"),
                             WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, x, y, ww, wh, nullptr, nullptr, g_inst, nullptr);
    if (!h) {
        delete g_sd;
        g_sd = nullptr;
        return;
    }
    g_sd->hwnd = h;
    {
        std::lock_guard lock(g_hookDialogMutex);
        g_hookDialog = g_sd;
    }
    BOOL dark = TRUE;
    DwmSetWindowAttribute(h, 20, &dark, sizeof(dark));
    g_sd->BuildTab();
    ShowWindow(h, SW_SHOW);
    SetForegroundWindow(h);
    // Query schtasks asynchronously off the UI thread so opening/resizing Settings is instantaneous!
    auto aliveFlag = g_sd->alive;
    std::thread([aliveFlag] {
        bool on = ElevatedAutostartEnabled();
        if (!aliveFlag->load()) return;
        RunOnMain([aliveFlag, on] {
            if (!aliveFlag->load() || !g_sd || !IsWindow(g_sd->hwnd)) return;
            if (g_sd->cachedElevatedAutostart != on) {
                g_sd->cachedElevatedAutostart = on;
                if (g_sd->activeTab == ST_General) g_sd->BuildTab();
            }
        });
    }).detach();
}
