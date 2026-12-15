#include "common.h"
#include "shapes_ext.h"
#include "sharex_import.h"
#include "capture_ext.h"
#include "encoded_png.h"
#include "updater.h"
#include "video_editor.h"
#include "settings_dialog.h"
#include "tools.h"
#include "gpu_recorder.h"
#include <ole2.h>
#include <comdef.h>
#include <taskschd.h>
#include <wrl/client.h>
#pragma comment(lib, "comsuppw.lib")
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <psapi.h>
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <future>
#include <mutex>
#include <thread>

HINSTANCE g_inst;
HWND g_main;
HICON g_icon;

namespace {

constexpr UINT WM_TRAY = WM_APP + 1;
constexpr UINT WM_RUN = WM_APP + 2;
constexpr UINT WM_HOOK_HOTKEY = WM_APP + 3;
constexpr wchar_t kMainClass[] = L"ZipshotMain";


// Hotkey jobs, configurable in zipshot.ini [hotkeys] (e.g. Region=Ctrl+PrintScreen; several keys separated by ';',
// empty = disabled). Without the section the ShareX defaults below apply.
struct Job { int cmd; const wchar_t* key; bool hasDefault; UINT defMods; const wchar_t* ru; const wchar_t* en; };
const Job kJobs[] = {
    {C_Region, L"Region", true, MOD_CONTROL, L"Захват области", L"Capture region"},
    {C_Full, L"Full", true, 0, L"Захват всего экрана", L"Capture entire screen"},
    {C_Window, L"Window", true, MOD_ALT, L"Захват активного окна", L"Capture active window"},
    {C_ActiveMonitor, L"ActiveMonitor", false, 0, L"Захват активного монитора", L"Capture active monitor"},
    {C_LastRegion, L"LastRegion", false, 0, L"Захват последней области", L"Capture last region"},
    {C_Video, L"Video", true, MOD_SHIFT, L"Старт/стоп записи экрана", L"Start/Stop screen recording"},
    {C_Gif, L"Gif", true, MOD_CONTROL | MOD_SHIFT, L"Старт/стоп записи экрана (GIF)", L"Start/Stop screen recording (GIF)"},
};

UINT g_taskbarCreated;
constexpr UINT_PTR kTrayClickTimer = 7;
constexpr UINT_PTR kQuitAfterSaveTimer = 8;
constexpr UINT_PTR kUpdateCheckTimer = 9;
std::atomic_bool g_quitAfterSave{false};
bool g_trayDouble = false;
NOTIFYICONDATAW g_nid{};
std::wstring g_failedHotkeys;
std::wstring g_lastPath;
bool g_testMode = false;
std::atomic_uint g_stillJobs{0};
uint64_t g_clipboardCaptureEpoch = 0;  // UI-thread capture ordering, not a global clipboard monitor.

struct Bound { int cmd; UINT mods, vk; bool ok; const Job* job; bool registered = false; };
std::vector<Bound> g_bound;  // RegisterHotKey id = index + 1

struct LlBinding { int cmd; UINT mods, vk; bool registered; };
std::mutex g_llMu;
std::vector<LlBinding> g_llBindings;
std::thread g_llThread;
std::atomic<DWORD> g_llThreadId{0};
std::atomic_bool g_llActive{false};
HHOOK g_llHookHandle = nullptr;
bool g_llKeyDown[256]{};
bool g_llConsumed[256]{};

UINT ReadAsyncMods() {
    UINT mods = 0;
    if (GetAsyncKeyState(VK_CONTROL) & 0x8000) mods |= MOD_CONTROL;
    if (GetAsyncKeyState(VK_MENU) & 0x8000) mods |= MOD_ALT;
    if (GetAsyncKeyState(VK_SHIFT) & 0x8000) mods |= MOD_SHIFT;
    if ((GetAsyncKeyState(VK_LWIN) & 0x8000) || (GetAsyncKeyState(VK_RWIN) & 0x8000)) mods |= MOD_WIN;
    return mods;
}

LRESULT CALLBACK LowLevelKeyProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && !g_quitAfterSave && g_main) {
        const auto* kb = (const KBDLLHOOKSTRUCT*)lp;
        if (kb && !(kb->flags & LLKHF_INJECTED) && kb->vkCode < 256) {
            const UINT vk = kb->vkCode;
            const bool isDown = (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN);
            const bool isUp = (wp == WM_KEYUP || wp == WM_SYSKEYUP);
            const bool wasDown = g_llKeyDown[vk];
            if (isDown) {
                g_llKeyDown[vk] = true;
                if (wasDown && g_llConsumed[vk]) return 1;
            } else if (isUp) {
                g_llKeyDown[vk] = false;
                if (g_llConsumed[vk]) {
                    g_llConsumed[vk] = false;
                    return 1;
                }
            }
            // Some keyboards only deliver PrintScreen's release.
            const bool releaseOnly = isUp && vk == VK_SNAPSHOT && !wasDown;
            if ((isDown && !wasDown) || releaseOnly) {
                UINT mods = ReadAsyncMods();
                bool consumed = SettingsDialogTryCaptureKey(mods, vk);
                if (!consumed) {
                    std::lock_guard<std::mutex> lk(g_llMu);
                    for (const LlBinding& b : g_llBindings) {
                        if (b.vk == vk && b.mods == mods) {
                            // Native WM_HOTKEY delivery grants foreground activation to the recipient.
                            if (!b.registered || releaseOnly)
                                consumed = PostMessageW(g_main, WM_HOOK_HOTKEY, b.cmd, MAKELPARAM(mods, vk)) != FALSE;
                            break;
                        }
                    }
                }
                if (consumed) {
                    g_llConsumed[vk] = isDown;
                    return 1;
                }
            }
        }
    }
    return CallNextHookEx(g_llHookHandle, code, wp, lp);
}

void StopLowLevelHook() {
    DWORD tid = g_llThreadId.exchange(0);
    if (tid) PostThreadMessageW(tid, WM_QUIT, 0, 0);
    if (g_llThread.joinable()) g_llThread.join();
    g_llActive.store(false);
}

void UpdateLowLevelHook(bool forceRestart = false) {
    {
        std::lock_guard<std::mutex> lk(g_llMu);
        g_llBindings.clear();
        for (const auto& b : g_bound)
            g_llBindings.push_back({b.cmd, b.mods, b.vk, b.registered});
    }
    bool want = !g_testMode && GetSettingBool(L"LowLevelHotkeys", true) && !g_bound.empty();
    if (!want) {
        StopLowLevelHook();
        return;
    }
    if (forceRestart) StopLowLevelHook();
    if (g_llActive.load()) return;
    StopLowLevelHook();

    std::promise<bool> ready;
    auto fut = ready.get_future();
    try {
        g_llThread = std::thread([r = std::move(ready)]() mutable {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
            MSG msg{};
            PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);  // Ensure message queue exists
            memset(g_llKeyDown, 0, sizeof(g_llKeyDown));
            memset(g_llConsumed, 0, sizeof(g_llConsumed));
            g_llHookHandle = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyProc, g_inst, 0);
            if (!g_llHookHandle) {
                r.set_value(false);
                return;
            }
            g_llThreadId.store(GetCurrentThreadId());
            g_llActive.store(true);
            r.set_value(true);
            // Seamlessly re-install WH_KEYBOARD_LL every 15s (install new before removing old -> zero gap)
            // so Zipshot stays at the top of the LIFO hook chain even after games or admin tools launch later.
            UINT_PTR rehookTimer = SetTimer(nullptr, 0, 15000, nullptr);
            while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                if (msg.message == WM_TIMER && msg.wParam == rehookTimer) {
                    if (HHOOK fresh = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyProc, g_inst, 0)) {
                        HHOOK prev = g_llHookHandle;
                        g_llHookHandle = fresh;
                        if (prev) UnhookWindowsHookEx(prev);
                    }
                    continue;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (rehookTimer) KillTimer(nullptr, rehookTimer);
            UnhookWindowsHookEx(g_llHookHandle);
            g_llHookHandle = nullptr;
            g_llActive.store(false);
            g_llThreadId.store(0);
        });
        if (!fut.get()) {
            if (g_llThread.joinable()) g_llThread.join();
        }
    } catch (...) {
        g_llActive.store(false);
    }
}

enum class LoginTaskAction { Query, Enable, Disable };

HRESULT AccessLoginTask(LoginTaskAction action) {
    using Microsoft::WRL::ComPtr;
    ComPtr<ITaskService> service;
    HRESULT hr = CoCreateInstance(__uuidof(TaskScheduler), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&service));
    if (FAILED(hr)) return hr;
    VARIANT empty{};
    if (FAILED(hr = service->Connect(empty, empty, empty, empty))) return hr;
    ComPtr<ITaskFolder> folder;
    if (FAILED(hr = service->GetFolder(_bstr_t(L"\\"), &folder))) return hr;
    _bstr_t name(L"ZipshotElevated");
    if (action == LoginTaskAction::Disable) {
        hr = folder->DeleteTask(name, 0);
        return hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) ? S_OK : hr;
    }
    ComPtr<IRegisteredTask> registered;
    if (action == LoginTaskAction::Query) {
        if (FAILED(hr = folder->GetTask(name, &registered))) return hr;
        VARIANT_BOOL enabled = VARIANT_FALSE;
        if (FAILED(hr = registered->get_Enabled(&enabled))) return hr;
        return enabled == VARIANT_TRUE ? S_OK : S_FALSE;
    }

    wchar_t exe[MAX_PATH];
    DWORD len = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (!len || len >= MAX_PATH) return HRESULT_FROM_WIN32(ERROR_BAD_PATHNAME);
    _bstr_t user, domain;
    if (FAILED(hr = service->get_ConnectedUser(user.GetAddress()))) return hr;
    if (FAILED(hr = service->get_ConnectedDomain(domain.GetAddress()))) return hr;
    _bstr_t account = domain.length() ? domain + L"\\" + user : user;

    ComPtr<ITaskDefinition> task;
    if (FAILED(hr = service->NewTask(0, &task))) return hr;
    ComPtr<IPrincipal> principal;
    if (FAILED(hr = task->get_Principal(&principal))) return hr;
    if (FAILED(hr = principal->put_UserId(account))) return hr;
    if (FAILED(hr = principal->put_LogonType(TASK_LOGON_INTERACTIVE_TOKEN))) return hr;
    if (FAILED(hr = principal->put_RunLevel(TASK_RUNLEVEL_HIGHEST))) return hr;

    ComPtr<ITriggerCollection> triggers;
    ComPtr<ITrigger> trigger;
    ComPtr<ILogonTrigger> logon;
    if (FAILED(hr = task->get_Triggers(&triggers))) return hr;
    if (FAILED(hr = triggers->Create(TASK_TRIGGER_LOGON, &trigger))) return hr;
    if (FAILED(hr = trigger.As(&logon))) return hr;
    if (FAILED(hr = logon->put_UserId(account))) return hr;

    ComPtr<IActionCollection> actions;
    ComPtr<IAction> taskAction;
    ComPtr<IExecAction> exec;
    if (FAILED(hr = task->get_Actions(&actions))) return hr;
    if (FAILED(hr = actions->Create(TASK_ACTION_EXEC, &taskAction))) return hr;
    if (FAILED(hr = taskAction.As(&exec))) return hr;
    if (FAILED(hr = exec->put_Path(_bstr_t(exe)))) return hr;

    ComPtr<ITaskSettings> settings;
    if (FAILED(hr = task->get_Settings(&settings))) return hr;
    if (FAILED(hr = settings->put_DisallowStartIfOnBatteries(VARIANT_FALSE))) return hr;
    if (FAILED(hr = settings->put_StopIfGoingOnBatteries(VARIANT_FALSE))) return hr;
    if (FAILED(hr = settings->put_ExecutionTimeLimit(_bstr_t(L"PT0S")))) return hr;
    if (FAILED(hr = settings->put_RestartInterval(_bstr_t(L"PT1M")))) return hr;
    if (FAILED(hr = settings->put_RestartCount(3))) return hr;
    return folder->RegisterTaskDefinition(name, task.Get(), TASK_CREATE_OR_UPDATE, _variant_t(account),
                                          empty, TASK_LOGON_INTERACTIVE_TOKEN, empty, &registered);
}

HRESULT LoginTask(LoginTaskAction action) {
    // Called both before the UI initializes OLE and from the settings-query worker.
    HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(init) && init != RPC_E_CHANGED_MODE) return init;
    HRESULT hr;
    try {
        hr = AccessLoginTask(action);
    } catch (const _com_error& e) {
        hr = e.Error();
    }
    if (SUCCEEDED(init)) CoUninitialize();
    return hr;
}

void RestartAsAdmin() {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    HINSTANCE res = ShellExecuteW(nullptr, L"runas", exe, L"--takeover", nullptr, SW_SHOWNORMAL);
    if ((INT_PTR)res <= 32) {
        Log(L"RestartAsAdmin: UAC declined or failed (%Id)", (INT_PTR)res);
    }
}

// Tray menu ids that are not shared commands.
constexpr int kTrayPause = 900, kTrayAbort = 901, kAudioNone = 2000, kAudioWasapiSys = 2001, kAudioWasapiMic = 2002,
              kAudioWasapiBoth = 2003, kAudioDshowBase = 2010;
HMENU g_audioMenu = nullptr;
std::vector<std::wstring> g_audioDevices;

// Camera glyph drawn at runtime, so the exe needs no resources.
HICON MakeIcon(int s) {
    void* bits = nullptr;
    HBITMAP color = CreateDib(s, s, &bits);
    if (!color || !bits) {
        if (color) DeleteObject(color);
        return nullptr;
    }
    auto* p = (uint32_t*)bits;
    auto in = [&](float x, float y, float l, float t, float r, float b) { return x >= l && x < r && y >= t && y < b; };
    for (int y = 0; y < s; ++y)
        for (int x = 0; x < s; ++x) {
            float fx = (x + 0.5f) / s, fy = (y + 0.5f) / s;
            uint32_t c = 0;
            bool body = in(fx, fy, 0.06f, 0.28f, 0.94f, 0.86f) || in(fx, fy, 0.34f, 0.16f, 0.66f, 0.30f);
            float dx = fx - 0.5f, dy = fy - 0.56f, d = dx * dx + dy * dy;
            if (body) c = 0xFF3A8DFFu;
            if (body && d < 0.045f) c = 0xFFFFFFFFu;
            if (body && d < 0.022f) c = 0xFF1D3B6Bu;
            p[y * s + x] = c;
        }
    HBITMAP mask = CreateBitmap(s, s, 1, 1, nullptr);
    HICON icon = nullptr;
    if (mask) {
        ICONINFO ii{TRUE, 0, 0, mask, color};
        icon = CreateIconIndirect(&ii);
        DeleteObject(mask);
    }
    DeleteObject(color);
    return icon;
}

// ShareX "after capture tasks", toggled from the main window.
void FinishStill(Image img, std::wstring path, const wchar_t* title) {
    if (img.empty()) return;
    auto sp = std::make_shared<Image>(std::move(img));
    bool copy = GetSettingBool(L"AfterCopy", true), save = GetSettingBool(L"AfterSave", true);
    bool toast = GetSettingBool(L"AfterToast", true), editor = GetSettingBool(L"AfterEditor", false);
    const bool prepareAlpha = copy && sp->alpha;
    const uint64_t clipboardEpoch = copy ? ++g_clipboardCaptureEpoch : 0;
    const DWORD clipboardSequence = prepareAlpha ? GetClipboardSequenceNumber() : 0;
    if (copy && !prepareAlpha) CopyImageToClipboard(*sp);
    PlayUiSound(S_Capture);
    if (!save && !prepareAlpha) {
        if (editor) OpenEditor(sp, L"");
        else if (toast) ShowToast(sp, L"", title);
        return;
    }
    std::wstring t = title;
    ++g_stillJobs;
    try {
      std::thread([sp, path, t, toast, editor, save, prepareAlpha, clipboardEpoch, clipboardSequence]() mutable {
        auto jobGuard = std::shared_ptr<void>(nullptr, [](void*) { --g_stillJobs; });
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        bool ok = false;
        try {
            PreparedPngPtr prepared;
            if (prepareAlpha) prepared = PreparePng(sp);
            if (prepareAlpha && prepared) {
                RunOnMain([prepared, clipboardEpoch, clipboardSequence] {
                    CopyPreparedImageToClipboard(prepared, [clipboardEpoch, clipboardSequence] {
                        return g_clipboardCaptureEpoch == clipboardEpoch &&
                               GetClipboardSequenceNumber() == clipboardSequence;
                    });
                });
            }
            if (prepareAlpha && !prepared) ok = false;
            else ok = !save || (prepared ? SavePreparedImageAuto(prepared, path) : SaveImageAuto(*sp, path));
        } catch (...) { ok = false; }
        if (SUCCEEDED(com)) CoUninitialize();
        // Release 33..66 MB raw pixel buffer immediately if neither Editor nor unsaved Toast needs it!
        ImagePtr uiImg = (editor || toast) ? sp : nullptr;
        sp.reset();
        RunOnMain([jobGuard, uiImg, path, t, ok, toast, editor, save] {
            if (!ok) {
                if (!g_quitAfterSave) {
                    PlayUiSound(S_Error);
                    MessageBoxW(nullptr, (Tr(L"Не удалось сохранить ", L"Could not save ") + path).c_str(), L"Zipshot", MB_ICONERROR);
                }
                return;
            }
            if (save) {
                g_lastPath = path;
                PlayUiSound(S_TaskDone);
                Log(L"saved %s", path.c_str());
                if (!g_testMode) MainWindowNotifyCapture(path);
            }
            if (g_testMode) PostQuitMessage(0);
            else if (!g_quitAfterSave) {
                if (editor) OpenEditor(uiImg, save ? path : L"");
                else if (toast) ShowToast(uiImg, save ? path : L"", t);
            }
        });
      }).detach();
    } catch (...) {
        --g_stillJobs;
        PlayUiSound(S_Error);
        MessageBoxW(nullptr, Tr(L"Не удалось начать сохранение изображения", L"Could not start saving the image"), L"Zipshot", MB_ICONERROR);
    }
}

bool ShowCursorSetting() { return GetSettingBool(L"ShowCursor", true); }

void CaptureFull() {
    std::wstring path = NewOutputPath(L"png");
    FinishStill(CaptureRect(VirtualScreen(), ShowCursorSetting()), path, Tr(L"Экран", L"Screen"));
}

// ShareX "Capture active monitor": the monitor under the mouse cursor.
void CaptureActiveMonitor() {
    POINT p;
    GetCursorPos(&p);
    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST), &mi)) return;
    RECT r = mi.rcMonitor, vs = VirtualScreen();
    IntersectRect(&r, &r, &vs);
    std::wstring path = NewOutputPath(L"png");
    FinishStill(CaptureRect(r, ShowCursorSetting()), path, Tr(L"Монитор", L"Monitor"));
}

void CaptureWindow() {
    HWND fg = GetForegroundWindow();
    if (!fg) return;
    RECT r;
    if (FAILED(DwmGetWindowAttribute(fg, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r)))) GetWindowRect(fg, &r);
    RECT vs = VirtualScreen();
    IntersectRect(&r, &r, &vs);
    std::wstring path = NewOutputPath(L"png");
    FinishStill(CaptureRect(r, ShowCursorSetting()), path, Tr(L"Окно", L"Window"));
}

// Captures can nest: a hotkey pressed while a region is being picked captures that screen too.
void CaptureRegion(bool record, bool gif) {
    static int depth = 0;
    if (depth >= 4) return;
    ++depth;
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    RECT vs = VirtualScreen();
    std::wstring path = record ? L"" : NewOutputPath(L"png");
    RECT sel{};
    std::vector<RECT> sels;
    bool ok;
    {
        auto screen = std::make_shared<Image>(CaptureRect(vs, false));
        QueryPerformanceCounter(&t1);
        Log(L"region: screen grabbed in %.1f ms", (t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart);
        if (record && !gif) {
            ok = SelectRegions(*screen, vs, sels, true);
        } else if (record) {
            ok = SelectRegion(*screen, vs, sel, true);
        } else {
            Image out;
            ok = RegionCapture(screen, vs, out, sel);
            screen.reset();
            if (ok) {
                SaveLastRegion(sel);
                FinishStill(std::move(out), path, Tr(L"Область", L"Region"));
            }
        }
    }
    --depth;
    if (ok && record) {
        if (!gif && sels.size() > 1) RecorderStartMulti(sels, false);
        else if (!gif && !sels.empty()) RecorderStart(sels.front(), false);
        else RecorderStart(sel, gif);
    }
    TrimMemory();
}

// ShareX "Capture last region": the rectangle of the last region capture, grabbed fresh; without one, a normal region capture.
void CaptureLastRegion() {
    RECT r, vs = VirtualScreen();
    if (!LoadLastRegion(r) || !IntersectRect(&r, &r, &vs)) {
        CaptureRegion(false, false);
        return;
    }
    std::wstring path = NewOutputPath(L"png");
    FinishStill(CaptureRect(r, ShowCursorSetting()), path, Tr(L"Область", L"Region"));
}

void ToggleRecord(bool gif) {
    if (RecorderActive()) { RecorderHotkey(); return; }
    if (RecorderBusy()) return;
    CaptureRegion(true, gif);
}

// Reads [hotkeys] (or the defaults) and (re)registers everything.
void RegisterHotkeys() {
    for (size_t i = 0; i < g_bound.size(); ++i) UnregisterHotKey(g_main, (int)i + 1);
    g_bound.clear();
    g_failedHotkeys.clear();
    std::wstring ini = ZipshotIni();
    wchar_t probe[8];
    bool configured = GetPrivateProfileSectionW(L"hotkeys", probe, (DWORD)std::size(probe), ini.c_str()) > 0;
    for (const Job& j : kJobs) {
        if (!configured) {
            if (j.hasDefault) g_bound.push_back({j.cmd, j.defMods, VK_SNAPSHOT, false, &j});
            continue;
        }
        std::wstring v = IniString(L"hotkeys", j.key, L"");
        size_t start = 0;
        for (;;) {
            size_t p = v.find(L';', start);
            std::wstring one = v.substr(start, p == std::wstring::npos ? std::wstring::npos : p - start);
            UINT mods, vk;
            if (ParseHotkeyText(one, mods, vk)) g_bound.push_back({j.cmd, mods, vk, false, &j});
            else if (one.find_first_not_of(L" \t") != std::wstring::npos) Log(L"hotkeys: cannot parse %s=%s", j.key, one.c_str());
            if (p == std::wstring::npos) break;
            start = p + 1;
        }
    }
    for (size_t i = 0; i < g_bound.size(); ++i) {
        Bound& b = g_bound[i];
        b.registered = RegisterHotKey(g_main, (int)i + 1, b.mods | MOD_NOREPEAT, b.vk) != 0;
        b.ok = b.registered;
        if (!b.ok) {
            if (!g_failedHotkeys.empty()) g_failedHotkeys += L", ";
            g_failedHotkeys += HotkeyDisplayText(b.mods, b.vk);
        }
    }
    UpdateLowLevelHook();
    // If WH_KEYBOARD_LL is active, hotkeys still work even when RegisterHotKey was taken by another app
    // (unless two Zipshot jobs themselves share the exact same combo).
    if (g_llActive.load()) {
        g_failedHotkeys.clear();
        for (size_t i = 0; i < g_bound.size(); ++i) {
            bool dupCombo = false;
            for (size_t j = 0; j < i; ++j)
                if (g_bound[j].mods == g_bound[i].mods && g_bound[j].vk == g_bound[i].vk) { dupCombo = true; break; }
            g_bound[i].ok = !dupCombo;
            if (!g_bound[i].ok) {
                if (!g_failedHotkeys.empty()) g_failedHotkeys += L", ";
                g_failedHotkeys += HotkeyDisplayText(g_bound[i].mods, g_bound[i].vk);
            }
        }
    }
}

std::wstring HotkeyFor(int cmd) {
    for (const Bound& b : g_bound)
        if (b.cmd == cmd) return L"\t" + HotkeyDisplayText(b.mods, b.vk);
    return L"";
}

void AddTray() {
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = g_main;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAY;
    g_nid.hIcon = g_icon;
    wcscpy_s(g_nid.szTip, L"Zipshot");
    Shell_NotifyIconW(NIM_ADD, &g_nid);
}

void Balloon(const std::wstring& text, DWORD icon = NIIF_WARNING) {
    NOTIFYICONDATAW n = g_nid;
    n.uFlags = NIF_INFO;
    wcscpy_s(n.szInfoTitle, L"Zipshot");
    wcsncpy_s(n.szInfo, text.c_str(), _TRUNCATE);
    n.dwInfoFlags = icon;
    Shell_NotifyIconW(NIM_MODIFY, &n);
}

std::wstring BusyHotkeysText() {
    return Tr(L"Хоткеи заняты другой программой (ShareX?): ", L"Hotkeys are taken by another program (ShareX?): ") + g_failedHotkeys;
}

// Tray/main window "Import ShareX settings": import, reload everything, show the report.
void ImportShareXNow() {
    std::wstring report;
    bool ok = ImportShareXSettings(report);
    if (ok) {
        SetSettingBool(L"ShareXImported", true);
        LoadSettings();
        RegisterHotkeys();
        MainWindowRefresh();
        if (!g_failedHotkeys.empty()) report += L"\n\n" + BusyHotkeysText();
    }
    MessageBoxW(nullptr, report.c_str(), Tr(L"Импорт настроек ShareX", L"Import ShareX settings"),
                MB_OK | MB_SETFOREGROUND | (ok ? MB_ICONINFORMATION : MB_ICONWARNING));
}

void Run(int cmd) {
    if (g_quitAfterSave && cmd != C_Quit) return;
    switch (cmd) {
    case C_Full: CaptureFull(); break;
    case C_Region: CaptureRegion(false, false); break;
    case C_Window: CaptureWindow(); break;
    case C_ActiveMonitor: CaptureActiveMonitor(); break;
    case C_LastRegion: CaptureLastRegion(); break;
    case C_Video: ToggleRecord(false); break;
    case C_Gif: ToggleRecord(true); break;
    case C_Folder: {
        std::wstring dir = SaveDirRoot();
        if (!g_lastPath.empty()) {
            size_t slash = g_lastPath.find_last_of(L"\\/");
            if (slash != std::wstring::npos) {
                std::wstring parent = g_lastPath.substr(0, slash);
                DWORD attr = GetFileAttributesW(parent.c_str());
                if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) dir = parent;
            }
        }
        SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
        ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        break;
    }
    case C_Settings:
        ShellExecuteW(nullptr, L"open", L"notepad.exe", (L"\"" + ExeDir() + L"\\zipshot.ini\"").c_str(), nullptr, SW_SHOWNORMAL);
        break;
    case C_OpenSettings:
        OpenSettingsDialog(ST_General);
        break;
    case C_OpenHotkeys:
        OpenSettingsDialog(ST_Hotkeys);
        break;
    case C_RestartAdmin:
        RestartAsAdmin();
        break;
    case C_Rehook:
        UpdateLowLevelHook(true);
        RegisterHotkeys();
        if (g_failedHotkeys.empty()) Balloon(Tr(L"Все хоткеи активны", L"All hotkeys are active"), NIIF_INFO);
        else Balloon(Tr(L"Заняты: ", L"Taken: ") + g_failedHotkeys);
        break;
    case C_EditLast:
        if (!g_lastPath.empty()) {
            if (IsVideoFile(g_lastPath)) OpenVideoEditor(g_lastPath);
            else {
                auto img = std::make_shared<Image>();
                if (LoadImageFile(g_lastPath, *img)) OpenEditor(img, g_lastPath);
            }
        }
        break;
    case C_Quit:
        // Finish owned encoding/copy work before exiting instead of orphaning an encoder.
        g_quitAfterSave = true;
        tools::ShutdownTools();
        KillTimer(g_main, kTrayClickTimer);
        KillTimer(g_main, kUpdateCheckTimer);
        if (RecorderActive()) RecorderStop();
        if (RecorderBusy() || MainWindowMediaBusy() || CombineBusy() || VideoEditorBusy() || g_stillJobs.load()) SetTimer(g_main, kQuitAfterSaveTimer, 200, nullptr);
        else DestroyWindow(g_main);
        break;
    case C_ShowMain: ShowMainWindow(); break;
    case C_ToggleAutostart: SetAutostart(!AutostartEnabled()); break;
    case C_ToggleSound:
        SetSoundEnabled(!SoundEnabled());
        MainWindowRefresh();
        break;
    case C_CheckUpdate: updater::Check(true); break;
    case C_InstallUpdate: updater::DownloadAndInstall(); break;
    case C_ImportShareX: ImportShareXNow(); break;
    case C_LangRu:
    case C_LangEn:
        SetEnglish(cmd == C_LangEn);
        MainWindowRefresh();
        break;
    case C_ToolQrScan: tools::RunQrScanScreen(); break;
    case C_ToolQrGen: tools::RunQrGenerator(); break;
    case C_ToolOcr: tools::RunOcrScreen(); break;
    case C_ToolColorPicker: tools::RunColorPicker(); break;
    case C_ToolRuler: tools::RunScreenRuler(); break;
    case C_ToolPin: tools::RunPinScreen(); break;
    case C_ToolHash: tools::RunHashCheck(); break;
    }
}

void ShowMenu() {
    HMENU m = CreatePopupMenu();
    auto item = [&](int cmd, const wchar_t* ru, const wchar_t* en) {
        AppendMenuW(m, MF_STRING, cmd, (Tr(ru, en) + HotkeyFor(cmd)).c_str());
    };
    item(C_Region, L"Захват области", L"Capture region");
    item(C_Full, L"Захват всего экрана", L"Capture entire screen");
    item(C_Window, L"Захват активного окна", L"Capture active window");
    item(C_ActiveMonitor, L"Захват активного монитора", L"Capture active monitor");
    RECT lastRegion;
    if (LoadLastRegion(lastRegion)) item(C_LastRegion, L"Захват последней области", L"Capture last region");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    if (RecorderActive()) {
        AppendMenuW(m, MF_STRING, kTrayPause, RecorderPaused() ? Tr(L"Продолжить запись", L"Resume") : Tr(L"Пауза", L"Pause"));
        AppendMenuW(m, MF_STRING, C_Video, Tr(L"Остановить запись", L"Stop recording"));
        AppendMenuW(m, MF_STRING, kTrayAbort, Tr(L"Прервать запись", L"Abort"));
    } else {
        item(C_Video, L"Запись экрана", L"Screen recording");
        item(C_Gif, L"Запись экрана (GIF)", L"Screen recording (GIF)");
    }
    g_audioMenu = CreatePopupMenu();  // filled on WM_INITMENUPOPUP: listing devices runs ffmpeg
    AppendMenuW(g_audioMenu, MF_STRING | MF_GRAYED, 0, Tr(L"Поиск устройств...", L"Searching devices..."));
    AppendMenuW(m, MF_POPUP, (UINT_PTR)g_audioMenu, Tr(L"Источник звука", L"Audio source"));
    HMENU toolsMenu = CreatePopupMenu();
    AppendMenuW(toolsMenu, MF_STRING, C_ToolQrScan, Tr(L"Сканер QR-кодов (с экрана)", L"QR Code scanner (from screen)"));
    AppendMenuW(toolsMenu, MF_STRING, C_ToolQrGen, Tr(L"Генератор QR-кодов...", L"QR Code generator..."));
    AppendMenuW(toolsMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(toolsMenu, MF_STRING, C_ToolOcr, Tr(L"Распознать текст (OCR)", L"Recognize text (OCR)"));
    AppendMenuW(toolsMenu, MF_STRING, C_ToolColorPicker, Tr(L"Пипетка с экрана", L"Screen color picker"));
    AppendMenuW(toolsMenu, MF_STRING, C_ToolRuler, Tr(L"Линейка экрана", L"Screen ruler"));
    AppendMenuW(toolsMenu, MF_STRING, C_ToolPin, Tr(L"Закрепить область на экране", L"Pin region to screen"));
    AppendMenuW(toolsMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(toolsMenu, MF_STRING, C_ToolHash, Tr(L"Проверка хэшей файла...", L"File hash check..."));
    AppendMenuW(m, MF_POPUP, (UINT_PTR)toolsMenu, Tr(L"Инструменты", L"Tools"));
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (g_lastPath.empty() ? MF_GRAYED : 0), C_EditLast,
                Tr(L"Редактировать последний", L"Edit last screenshot"));
    AppendMenuW(m, MF_STRING, C_Folder, Tr(L"Папка со скриншотами...", L"Screenshots folder..."));
    AppendMenuW(m, MF_STRING, C_OpenSettings, Tr(L"Настройки...", L"Settings..."));
    AppendMenuW(m, MF_STRING, C_OpenHotkeys, Tr(L"Настройки хоткеев...", L"Hotkey settings..."));
    AppendMenuW(m, MF_STRING, C_ImportShareX, Tr(L"Импорт настроек из ShareX", L"Import ShareX settings"));
    HMENU lang = CreatePopupMenu();
    AppendMenuW(lang, MF_STRING | (IsEnglish() ? 0 : MF_CHECKED), C_LangRu, L"Русский");
    AppendMenuW(lang, MF_STRING | (IsEnglish() ? MF_CHECKED : 0), C_LangEn, L"English");
    AppendMenuW(m, MF_POPUP, (UINT_PTR)lang, L"Язык / Language");
    AppendMenuW(m, MF_STRING, C_Rehook, Tr(L"Перехватить хоткеи заново", L"Re-register hotkeys"));
    AppendMenuW(m, MF_STRING | (SoundEnabled() ? MF_CHECKED : 0), C_ToggleSound,
                Tr(L"Звуки", L"Sounds"));
    AppendMenuW(m, MF_STRING | (AutostartEnabled() ? MF_CHECKED : 0), C_ToggleAutostart,
                Tr(L"Запускать при входе в Windows", L"Run at Windows startup"));
    if (IsProcessElevated()) {
        AppendMenuW(m, MF_STRING | MF_CHECKED | MF_GRAYED, 0,
                    Tr(L"Режим администратора (макс. приоритет)", L"Administrator mode (max priority)"));
    } else {
        AppendMenuW(m, MF_STRING, C_RestartAdmin,
                    Tr(L"Перезапустить от имени администратора", L"Restart as Administrator"));
    }
    if (updater::HasUpdate() && !updater::Downloading()) {
        std::wstring upd = std::wstring(Tr(L"Обновить до ", L"Update to ")) + updater::AvailableVersion();
        AppendMenuW(m, MF_STRING, C_InstallUpdate, upd.c_str());
    } else {
        AppendMenuW(m, MF_STRING | ((updater::Checking() || updater::Downloading()) ? MF_GRAYED : 0), C_CheckUpdate,
                    updater::Downloading() ? Tr(L"Скачивание обновления...", L"Downloading update...")
                                           : Tr(L"Проверить обновления", L"Check for updates"));
    }
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, C_ShowMain, Tr(L"Открыть главное окно", L"Open main window"));
    AppendMenuW(m, MF_STRING, C_Quit, Tr(L"Выход", L"Exit"));
    POINT p;
    GetCursorPos(&p);
    SetForegroundWindow(g_main);
    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, g_main, nullptr);
    DestroyMenu(m);
    g_audioMenu = nullptr;
    PostMessageW(g_main, WM_NULL, 0, 0);
    if (cmd == kTrayPause) RecorderPauseResume();
    else if (cmd == kTrayAbort) RecorderAbort();
    else if (cmd == kAudioNone || cmd == kAudioWasapiSys || cmd == kAudioWasapiMic || cmd == kAudioWasapiBoth ||
             (cmd >= kAudioDshowBase && cmd < kAudioDshowBase + (int)g_audioDevices.size())) {
        EnsureUnicodeIni();  // device names are often not ASCII
        const wchar_t* val = cmd == kAudioNone ? L""
                           : cmd == kAudioWasapiSys ? L"wasapi:system"
                           : cmd == kAudioWasapiMic ? L"wasapi:mic"
                           : cmd == kAudioWasapiBoth ? L"wasapi:both"
                           : g_audioDevices[cmd - kAudioDshowBase].c_str();
        WritePrivateProfileStringW(L"record", L"AudioSource", val, ZipshotIni().c_str());
    } else if (cmd) Run(cmd);
}

// "Audio source" submenu: native WASAPI (PC loopback, mic, both) + legacy DirectShow devices.
void FillAudioMenu(HMENU menu) {
    static DWORD listedAt = 0;
    if (g_audioDevices.empty() || GetTickCount() - listedAt > 60000) {
        HCURSOR old = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
        g_audioDevices = ListAudioDevices();
        listedAt = GetTickCount();
        SetCursor(old);
    }
    while (GetMenuItemCount(menu) > 0) DeleteMenu(menu, 0, MF_BYPOSITION);
    std::wstring cur = IniString(L"record", L"AudioSource", L"");
    auto isCur = [&](const wchar_t* v) { return _wcsicmp(cur.c_str(), v) == 0; };
    AppendMenuW(menu, MF_STRING | (cur.empty() ? MF_CHECKED : 0), kAudioNone, Tr(L"Нет", L"None"));
    AppendMenuW(menu, MF_STRING | (isCur(L"wasapi:system") ? MF_CHECKED : 0), kAudioWasapiSys,
                Tr(L"Звук системы (ПК)", L"System audio (PC)"));
    AppendMenuW(menu, MF_STRING | (isCur(L"wasapi:mic") ? MF_CHECKED : 0), kAudioWasapiMic,
                Tr(L"Микрофон", L"Microphone"));
    AppendMenuW(menu, MF_STRING | (isCur(L"wasapi:both") ? MF_CHECKED : 0), kAudioWasapiBoth,
                Tr(L"Система + Микрофон", L"System + Microphone"));
    if (!g_audioDevices.empty()) AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    for (size_t i = 0; i < g_audioDevices.size() && i < 200; ++i)
        AppendMenuW(menu, MF_STRING | (cur == g_audioDevices[i] ? MF_CHECKED : 0), kAudioDshowBase + (int)i, g_audioDevices[i].c_str());
    bool isWasapi = isCur(L"wasapi:system") || isCur(L"wasapi:mic") || isCur(L"wasapi:both");
    if (!cur.empty() && !isWasapi && std::find(g_audioDevices.begin(), g_audioDevices.end(), cur) == g_audioDevices.end())
        AppendMenuW(menu, MF_STRING | MF_CHECKED | MF_GRAYED, 0, (cur + Tr(L" (не найдено)", L" (not found)")).c_str());
}

int ParseCmd(const std::wstring& s) {
    if (s == L"--full") return C_Full;
    if (s == L"--region") return C_Region;
    if (s == L"--window") return C_Window;
    if (s == L"--video") return C_Video;
    if (s == L"--gif") return C_Gif;
    if (s == L"--monitor") return C_ActiveMonitor;
    if (s == L"--last-region") return C_LastRegion;
    if (s == L"--import-sharex") return C_ImportShareX;
    if (s == L"--quit") return C_Quit;
    if (s == L"--show-main") return C_ShowMain;
    if (s == L"--qr") return C_ToolQrScan;
    if (s == L"--qr-gen") return C_ToolQrGen;
    if (s == L"--ocr") return C_ToolOcr;
    if (s == L"--picker") return C_ToolColorPicker;
    if (s == L"--ruler") return C_ToolRuler;
    if (s == L"--pin") return C_ToolPin;
    if (s == L"--hash") return C_ToolHash;
    return 0;
}

LRESULT CALLBACK MainProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_HOTKEY:
        if (g_quitAfterSave) return 0;
        if (w >= 1 && w <= g_bound.size()) {
            const auto& b = g_bound[w - 1];
            if (b.registered && b.mods == LOWORD(l) && b.vk == HIWORD(l)) Run(b.cmd);
        }
        return 0;
    case WM_HOOK_HOTKEY:
        if (!g_quitAfterSave) {
            for (const auto& b : g_bound) {
                if (b.cmd == (int)w && b.mods == LOWORD(l) && b.vk == HIWORD(l)) {
                    Run(b.cmd);
                    break;
                }
            }
        }
        return 0;
    case WM_TRAY:
        if (g_quitAfterSave) return 0;
        // Single click = region capture, but only once the double-click time has passed without a second
        // click; a double click opens the main window and takes no screenshot.
        if (LOWORD(l) == WM_LBUTTONUP) {
            if (!g_trayDouble) SetTimer(h, kTrayClickTimer, GetDoubleClickTime(), nullptr);
            g_trayDouble = false;
        } else if (LOWORD(l) == WM_LBUTTONDBLCLK) {
            KillTimer(h, kTrayClickTimer);
            g_trayDouble = true;  // swallow the button-up that follows
            Run(C_ShowMain);
        } else if (LOWORD(l) == WM_RBUTTONUP) {
            ShowMenu();
        }
        return 0;
    case WM_TIMER:
        if (w == kQuitAfterSaveTimer) {
            if (!RecorderBusy() && !MainWindowMediaBusy() && !CombineBusy() && !VideoEditorBusy() && !g_stillJobs.load()) {
                KillTimer(h, kQuitAfterSaveTimer);
                DestroyWindow(h);
            }
            return 0;
        }
        if (w == kTrayClickTimer) {
            KillTimer(h, kTrayClickTimer);
            Run(C_Region);
            return 0;
        }
        if (w == kUpdateCheckTimer) {
            // Periodic FluxCord-style silent check every 30 minutes (rate-limit-free web redirect!).
            SetTimer(h, kUpdateCheckTimer, 30 * 60 * 1000, nullptr);
            if (!g_quitAfterSave && GetSettingBool(L"AutoUpdate", true) && !updater::ReadyToApply()) updater::Check(false);
            return 0;
        }
        break;
    case WM_INITMENUPOPUP:
        if (g_audioMenu && (HMENU)w == g_audioMenu) {
            FillAudioMenu(g_audioMenu);
            return 0;
        }
        break;
    case WM_RUN: {
        auto* fn = (std::function<void()>*)l;
        (*fn)();
        delete fn;
        return 0;
    }
    case WM_COPYDATA: {
        if (g_quitAfterSave) return FALSE;
        auto* cd = (COPYDATASTRUCT*)l;
        // WM_COPYDATA is public IPC: reject malformed/non-wide payloads before reading them.
        if (!cd || !cd->lpData || !cd->cbData || cd->cbData > 128 * 1024 || cd->cbData % sizeof(wchar_t)) return FALSE;
        std::wstring s((const wchar_t*)cd->lpData, cd->cbData / sizeof(wchar_t));
        if (!s.empty() && s.back() == L'\0') s.pop_back();
        if (s.find(L'\0') != std::wstring::npos) return FALSE;
        if (s == L"--printscreen") {
            // A hardware button mapper may run below the integrity level of the foreground app.
            // Resolve the binding here, while the button is pressed, before activating any window.
            const UINT mods = ReadAsyncMods();
            if (SettingsDialogTryCaptureKey(mods, VK_SNAPSHOT)) return TRUE;
            for (const auto& b : g_bound) {
                if (b.ok && b.vk == VK_SNAPSHOT && b.mods == mods) {
                    return PostMessageW(h, WM_HOOK_HOTKEY, b.cmd, MAKELPARAM(mods, VK_SNAPSHOT));
                }
            }
            return FALSE;
        }
        if (s.rfind(L"--edit ", 0) == 0) {
            std::wstring file = s.substr(7);
            RunOnMain([file] {
                if (IsVideoFile(file)) OpenVideoEditor(file);
                else {
                    auto img = std::make_shared<Image>();
                    if (LoadImageFile(file, *img)) OpenEditor(img, file);
                }
            });
        } else if (int c = ParseCmd(s)) {
            RunOnMain([c] { Run(c); });  // return from SendMessage first
        } else return FALSE;
        return TRUE;
    }
    case WM_DESTROY:
        StopLowLevelHook();
        if (RecorderActive()) RecorderStop();
        ShutdownCaptureDda();
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        PostQuitMessage(0);
        return 0;
    }
    if (m == g_taskbarCreated && g_taskbarCreated) {
        AddTray();
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int MessageLoop() {
    MSG msg{};
    BOOL result;
    while ((result = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return result < 0 ? 1 : (int)msg.wParam;
}

// Headless self-tests used during development; they never touch hotkeys or the tray.
int RunTest(int argc, wchar_t** argv) {
    std::wstring t = argv[1];
    if (t == L"--test-full" && argc >= 3) {
        LARGE_INTEGER f, a, b;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&a);
        Image img = CaptureRect(VirtualScreen(), true);
        QueryPerformanceCounter(&b);
        Log(L"test-full: cold grab %.1f ms", (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart);
        QueryPerformanceCounter(&a);
        img = CaptureRect(VirtualScreen(), true);
        QueryPerformanceCounter(&b);
        double grab = (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart;
        std::wstring path = argv[2];
        bool ok = SaveImageAuto(img, path);
        QueryPerformanceCounter(&a);
        Log(L"test-full: %dx%d grab %.1f ms, grab+encode %.1f ms -> %s", img.w, img.h, grab,
            (a.QuadPart - b.QuadPart) * 1000.0 / f.QuadPart + grab, path.c_str());
        return ok ? 0 : 1;
    }
    if (t == L"--test-overlay" && argc >= 3) {
        RECT vs = VirtualScreen();
        Image img = CaptureRect(vs, false);
        POINT cur{-vs.left + 900, 500};
        RECT sel{};
        if (argc >= 4 && std::wstring(argv[3]) == L"drag") sel = {-vs.left + 400, 200, -vs.left + 900, 500};
        return DumpOverlayTest(img, vs, cur, sel, argv[2]) ? 0 : 1;
    }
    if (t == L"--test-editor" && argc >= 4) return EditorTest(argv[2], argv[3]) ? 0 : 1;
    if (t == L"--test-demo" && argc >= 4) return EditorDemoTest(argv[2], argv[3]) ? 0 : 1;
    if (t == L"--test-region" && argc >= 3) return RegionWindowTest(argv[2]) ? 0 : 1;
    if (t == L"--test-stickers") {  // opens and closes the real sticker picker off-screen (the crash path)
        SetEnvironmentVariableW(L"ZIPSHOT_TEST_STICKERS", L"1");
        std::wstring path;
        int size = 64;
        bool ok = shapes_ext::PickSticker(g_main, {0, 0}, 1.5f, path, size);
        Log(L"test-stickers: %s %s", ok ? L"picked" : L"none", path.c_str());
        return ok ? 0 : 1;
    }
    if (t == L"--test-gif-export" && argc >= 4) return GifExportTest(argv[2], argv[3]) ? 0 : 1;
    if (t == L"--test-picker" && argc >= 3) return ColorPickerTest(argv[2]) ? 0 : 1;
    if (t == L"--test-editor-window" && argc >= 4) return EditorWindowTest(argv[2], argv[3]) ? 0 : 1;
    if (t == L"--test-imageops" && argc >= 4) return ImageOpsTest(argv[2], argv[3]) ? 0 : 1;
    if (t == L"--test-record" && argc >= 8) {
        // --test-record gif|video seconds x y w h
        bool gif = std::wstring(argv[2]) == L"gif";
        int secs = _wtoi(argv[3]);
        RECT r{_wtoi(argv[4]), _wtoi(argv[5]), _wtoi(argv[4]) + _wtoi(argv[6]), _wtoi(argv[5]) + _wtoi(argv[7])};
        // Optional 8th argument "pause": pause after a third of the time, resume after two thirds (segments + concat).
        bool pause = argc >= 9 && std::wstring(argv[8]) == L"pause";
        RecorderStart(r, gif);
        if (!RecorderActive()) return 1;
        // ZIPSHOT_TEST_PANEL=<png>: PrintWindow the control panel (it is excluded from screen capture) while recording/paused.
        static wchar_t panelPng[MAX_PATH] = {};
        GetEnvironmentVariableW(L"ZIPSHOT_TEST_PANEL", panelPng, MAX_PATH);
        auto dumpPanel = [](const wchar_t* suffix) {
            if (!*panelPng) return;
            std::wstring out = std::wstring(panelPng) + suffix + L".png";
            RunOnMain([out] {
                HWND p = FindWindowW(L"ZipshotRecPanel", nullptr);
                RECT r;
                if (!p || !GetWindowRect(p, &r)) return;
                Image img;
                img.w = r.right - r.left;
                img.h = r.bottom - r.top;
                void* bits;
                HBITMAP bmp = CreateDib(img.w, img.h, &bits);
                HDC dc = CreateCompatibleDC(nullptr);
                HGDIOBJ old = SelectObject(dc, bmp);
                SendMessageW(p, WM_PRINTCLIENT, (WPARAM)dc, PRF_CLIENT);
                GdiFlush();
                img.px.assign((uint32_t*)bits, (uint32_t*)bits + (size_t)img.w * img.h);
                for (auto& px : img.px) px |= 0xFF000000u;
                SelectObject(dc, old);
                DeleteDC(dc);
                DeleteObject(bmp);
                EncodeImage(img, out, false);
            });
        };
        std::thread([secs, pause, dumpPanel] {
            if (pause) {
                Sleep(secs * 1000 / 3);
                dumpPanel(L"_rec");
                RunOnMain([] { RecorderPauseResume(); });
                Sleep(secs * 1000 / 3);
                dumpPanel(L"_paused");
                RunOnMain([] { RecorderPauseResume(); });
                Sleep(secs * 1000 - 2 * (secs * 1000 / 3));
            } else {
                Sleep(secs * 1000);
            }
            RunOnMain([] { RecorderStop(); });
            for (;;) {
                Sleep(200);
                bool done = false;
                HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                RunOnMain([&done, ev] { done = !RecorderActive() && !RecorderBusy(); SetEvent(ev); });
                WaitForSingleObject(ev, INFINITE);
                CloseHandle(ev);
                if (done) { RunOnMain([] { PostQuitMessage(0); }); return; }
            }
        }).detach();
        MessageLoop();
        Log(L"test-record done");
        return 0;
    }
    if (t == L"--test-video-bench" && argc >= 5) {
        int fps = std::clamp(_wtoi(argv[2]), 10, 120);
        int secs = std::clamp(_wtoi(argv[3]), 1, 30);
        std::wstring outMp4 = argv[4];
        HMONITOR mon = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(mon, &mi);
        gpu_recorder::Config cfg{};
        cfg.monitor = mi.rcMonitor;
        cfg.region = {mi.rcMonitor.left + 100, mi.rcMonitor.top + 100, mi.rcMonitor.left + 900, mi.rcMonitor.top + 550};
        cfg.fps = fps;
        cfg.quality = gpu_recorder::CqToMfQuality(23);
        cfg.maxHeight = 1080;
        cfg.drawCursor = false;
        cfg.syntheticMotion = true;
        gpu_recorder::Recorder rec;
        if (!rec.Start(outMp4, cfg)) return 1;
        Sleep((DWORD)(secs * 1000));
        return rec.Stop() ? 0 : 1;
    }
    if (t == L"--test-hotkey-path" && argc >= 2) {
        // Same code path as Ctrl/Alt/PrtScn without the overlay: full + window.
        g_testMode = true;
        RunOnMain([] { CaptureFull(); });
        return MessageLoop();
    }
    return -1;
}

}  // namespace

void RunCommand(int cmd) { Run(cmd); }

bool LoadLastRegion(RECT& r) {
    int x, y, w, h;
    if (swscanf_s(IniString(L"region", L"LastRegion", L"").c_str(), L"%d , %d , %d , %d", &x, &y, &w, &h) != 4 || w < 1 || h < 1)
        return false;
    r = {x, y, x + w, y + h};
    return true;
}

void SaveLastRegion(const RECT& r) {
    wchar_t b[96];
    swprintf_s(b, L"%d,%d,%d,%d", r.left, r.top, r.right - r.left, r.bottom - r.top);
    WritePrivateProfileStringW(L"region", L"LastRegion", b, ZipshotIni().c_str());
}

std::vector<HotkeyInfo> HotkeyStatus() {
    std::vector<HotkeyInfo> v;
    for (const Bound& b : g_bound) v.push_back({HotkeyDisplayText(b.mods, b.vk), Tr(b.job->ru, b.job->en), b.ok});
    return v;
}

void ReloadHotkeys() {
    ApplyProcessPriority();
    RegisterHotkeys();
    MainWindowRefresh();
}

bool IsProcessElevated() {
    static int cached = -1;
    if (cached >= 0) return cached != 0;
    HANDLE tok = nullptr;
    bool elevated = false;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        TOKEN_ELEVATION te{};
        DWORD cb = sizeof(te);
        if (GetTokenInformation(tok, TokenElevation, &te, sizeof(te), &cb))
            elevated = te.TokenIsElevated != 0;
        CloseHandle(tok);
    }
    cached = elevated ? 1 : 0;
    return elevated;
}

void ApplyProcessPriority() {
    bool high = GetSettingBool(L"HighPriority", true);
    SetPriorityClass(GetCurrentProcess(), high ? HIGH_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS);
}

// Capture residency. When other processes exhaust RAM, Windows trims an idle Zipshot to the
// page file, and the next hotkey first pages code/D3D/D2D back in and then has to evict someone
// else's dirty pages to get ~30 MB for the screen image: 0.3-0.8 s instead of ~40 ms.
// 1) A hard minimum working set keeps every page Zipshot has touched resident (the hot path stays
//    in RAM after the first capture). 2) A touched "ballast" block the size of two virtual-screen
//    images is held while idle and freed right before a grab, so the image allocation takes pages
//    from the free list instantly. It is re-armed in the background after the capture finishes.
namespace {
size_t g_hardMin = 0;
std::atomic<bool> g_rearmQueued{false};

bool EnablePrivilege(const wchar_t* name) {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) return false;
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    bool ok = LookupPrivilegeValueW(nullptr, name, &tp.Privileges[0].Luid) &&
              AdjustTokenPrivileges(tok, FALSE, &tp, sizeof(tp), nullptr, nullptr) &&
              GetLastError() == ERROR_SUCCESS;
    CloseHandle(tok);
    return ok;
}
}  // namespace

void InitCaptureResidency() {
    bool priv = EnablePrivilege(SE_INC_WORKING_SET_NAME);
    MEMORY_PRIORITY_INFORMATION mp{MEMORY_PRIORITY_NORMAL};
    SetProcessInformation(GetCurrentProcess(), ProcessMemoryPriority, &mp, sizeof(mp));
    PROCESS_POWER_THROTTLING_STATE pt{PROCESS_POWER_THROTTLING_CURRENT_VERSION,
                                      PROCESS_POWER_THROTTLING_EXECUTION_SPEED, 0};  // never EcoQoS
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pt, sizeof(pt));
    size_t ballast = ArmCaptureBallast();
    // Floor = ballast (later reused by the screen image) + 160 MB for code, D3D11/D2D and UI.
    g_hardMin = ballast + ((size_t)160 << 20);
    BOOL ws = SetProcessWorkingSetSizeEx(GetCurrentProcess(), g_hardMin, g_hardMin + ((size_t)2048 << 20),
                                         QUOTA_LIMITS_HARDWS_MIN_ENABLE | QUOTA_LIMITS_HARDWS_MAX_DISABLE);
    Log(L"residency: privilege=%d hard-min=%zu MB ws=%d (err %lu) ballast=%zu MB", priv ? 1 : 0,
        g_hardMin >> 20, ws ? 1 : 0, ws ? 0ul : GetLastError(), ballast >> 20);
}

// Called from TrimMemory once a capture is done: re-arm a few seconds later, off the UI thread.
void QueueCaptureBallastRearm() {
    if (g_hardMin == 0 || g_rearmQueued.exchange(true)) return;
    std::thread([] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        Sleep(3000);
        ArmCaptureBallast();
        g_rearmQueued = false;
    }).detach();
}

bool ElevatedAutostartEnabled() {
    return LoginTask(LoginTaskAction::Query) == S_OK;
}

bool SetElevatedAutostart(bool on) {
    if (!IsProcessElevated()) {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        const wchar_t* flag = on ? L"--enable-elevated-autostart" : L"--disable-elevated-autostart";
        HINSTANCE r = ShellExecuteW(nullptr, L"runas", exe, flag, nullptr, SW_SHOWNORMAL);
        return (INT_PTR)r > 32;
    }
    HRESULT hr = LoginTask(on ? LoginTaskAction::Enable : LoginTaskAction::Disable);
    if (FAILED(hr)) {
        Log(L"elevated autostart: scheduling failed (0x%08lX)", static_cast<unsigned long>(hr));
        return false;
    }
    if (on) SetAutostart(false);
    return true;
}

void RunOnMain(std::function<void()> fn) {
    auto* heapFn = new std::function<void()>(std::move(fn));
    if (!g_main || !PostMessageW(g_main, WM_RUN, 0, (LPARAM)heapFn)) {
        delete heapFn;
    }
}

void TrimMemory() {
    ReleaseCaptureStaging();
    QueueCaptureBallastRearm();
}

std::wstring ExeDir() {
    wchar_t buf[MAX_PATH];
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    PathRemoveFileSpecW(buf);
    return buf;
}

void Log(const wchar_t* fmt, ...) {
    wchar_t buf[2048];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, std::size(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    static std::mutex logMu;
    std::lock_guard<std::mutex> lk(logMu);
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    std::wstring logPath = std::wstring(tmp) + L"zipshot.log";
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (GetFileAttributesExW(logPath.c_str(), GetFileExInfoStandard, &fa) &&
        (fa.nFileSizeHigh > 0 || fa.nFileSizeLow > 2 * 1024 * 1024)) {
        MoveFileExW(logPath.c_str(), (logPath + L".old").c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    FILE* f = nullptr;
    if (_wfopen_s(&f, logPath.c_str(), L"a, ccs=UTF-8") == 0 && f) {
        SYSTEMTIME st;
        GetLocalTime(&st);
        fwprintf(f, L"%02d:%02d:%02d.%03d %s\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, buf);
        fclose(f);
    }
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
    g_inst = inst;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    int argIdx = 1;
    std::wstring arg1 = argc > argIdx ? argv[argIdx] : L"";
    bool test = arg1.rfind(L"--test-", 0) == 0;
    bool fromUpdater = false;

    // Self-update handoff: wait up to 30s for the previous process to finish saving/encoding before taking singleton.
    if (arg1 == L"--wait-pid" && argc > argIdx + 1) {
        fromUpdater = true;
        DWORD oldPid = (DWORD)_wtol(argv[argIdx + 1]);
        if (oldPid && oldPid != GetCurrentProcessId()) {
            if (HANDLE hp = OpenProcess(SYNCHRONIZE, FALSE, oldPid)) {
                WaitForSingleObject(hp, 30000);
                CloseHandle(hp);
            }
        }
        argIdx += 2;
        arg1 = argc > argIdx ? argv[argIdx] : L"";
    }
    if (!test) {
        if (arg1 == L"--enable-elevated-autostart" || arg1 == L"--disable-elevated-autostart") {
            bool on = (arg1 == L"--enable-elevated-autostart");
            bool ok = SetElevatedAutostart(on);
            // If we're now elevated and enabled it, also take over from any non-elevated instance.
            if (!ok || !on || !IsProcessElevated()) {
                LocalFree(argv);
                return ok ? 0 : 1;
            }
            arg1 = L"--takeover";
        }
        updater::CleanupOldExe();
    }

    HANDLE mutex = nullptr;
    if (!test) {
        // The singleton is a lifetime marker. A normal launcher only needs to open the
        // existing handle when the tray instance is elevated.
        mutex = CreateMutexExW(nullptr, L"Local\\ZipshotSingleton", 0, SYNCHRONIZE);
        DWORD mutexError = GetLastError();
        if (!mutex && mutexError != ERROR_ACCESS_DENIED) {
            Log(L"singleton: creation failed (%lu)", mutexError);
            LocalFree(argv);
            return 1;
        }
        if (!mutex || mutexError == ERROR_ALREADY_EXISTS) {
            HWND other = FindWindowW(kMainClass, nullptr);
            // If an elevated Zipshot is launched (or --takeover requested), cleanly hand off from the old instance
            // instead of silently exiting and leaving the non-admin Zipshot running!
            bool shouldTakeover = fromUpdater || (arg1 == L"--takeover") || (IsProcessElevated() && arg1.empty());
            if (shouldTakeover && other) {
                DWORD otherPid = 0;
                GetWindowThreadProcessId(other, &otherPid);
                bool otherElevated = false;
                if (otherPid) {
                    if (HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, otherPid)) {
                        HANDLE tok = nullptr;
                        if (OpenProcessToken(hp, TOKEN_QUERY, &tok)) {
                            TOKEN_ELEVATION te{};
                            DWORD cb = sizeof(te);
                            if (GetTokenInformation(tok, TokenElevation, &te, sizeof(te), &cb))
                                otherElevated = te.TokenIsElevated != 0;
                            CloseHandle(tok);
                        }
                        CloseHandle(hp);
                    }
                }
                if (fromUpdater || arg1 == L"--takeover" || !otherElevated) {
                    std::wstring quitMsg = L"--quit";
                    COPYDATASTRUCT cd{0, (DWORD)(quitMsg.size() * sizeof(wchar_t)), quitMsg.data()};
                    DWORD_PTR res = 0;
                    SendMessageTimeoutW(other, WM_COPYDATA, 0, (LPARAM)&cd, SMTO_ABORTIFHUNG | SMTO_BLOCK, 2000, &res);
                    if (otherPid) {
                        if (HANDLE hp = OpenProcess(SYNCHRONIZE, FALSE, otherPid)) {
                            WaitForSingleObject(hp, 4000);
                            CloseHandle(hp);
                        }
                    }
                    if (mutex) CloseHandle(mutex);
                    mutex = CreateMutexExW(nullptr, L"Local\\ZipshotSingleton", 0, SYNCHRONIZE);
                    if (mutex && GetLastError() != ERROR_ALREADY_EXISTS) {
                        arg1.clear();
                        goto acquired_singleton;
                    }
                }
            }
            // Forward the command to the running instance.
            if (other) {
                std::wstring msg = arg1;
                if (arg1 == L"--edit" && argc > argIdx + 1) msg += L" " + std::wstring(argv[argIdx + 1]);
                if (!msg.empty() && msg != L"--takeover") {
                    COPYDATASTRUCT cd{0, (DWORD)(msg.size() * sizeof(wchar_t)), msg.data()};
                    AllowSetForegroundWindow(ASFW_ANY);
                    DWORD_PTR result = 0;
                    LRESULT sent = SendMessageTimeoutW(other, WM_COPYDATA, 0, (LPARAM)&cd, SMTO_ABORTIFHUNG | SMTO_BLOCK, 3000, &result);
                    if (!sent || !result) {
                        Log(L"command forwarding failed or was rejected");
                        if (mutex) CloseHandle(mutex);
                        LocalFree(argv);
                        return 1;
                    }
                }
            }
            if (mutex) CloseHandle(mutex);
            LocalFree(argv);
            return 0;
        }
    }
acquired_singleton:

    OleInitialize(nullptr);  // STA + OLE drag and drop (toast, main window)
    // First start after ShareX: take over its settings once.
    std::wstring importReport;
    bool imported = false;
    if (!test && !GetSettingBool(L"ShareXImported", false)) {
        imported = ImportShareXSettings(importReport);
        if (imported) SetSettingBool(L"ShareXImported", true);
    }
    LoadSettings();
    if (!test) {
        ApplyProcessPriority();
        InitCaptureResidency();
    }
    g_icon =LoadAppIcon(GetSystemMetrics(SM_CXSMICON));
    if (!g_icon) g_icon = MakeIcon(GetSystemMetrics(SM_CXSMICON));

    WNDCLASSW wc{};
    wc.lpfnWndProc = MainProc;
    wc.hInstance = inst;
    wc.lpszClassName = kMainClass;
    RegisterClassW(&wc);
    g_main = CreateWindowExW(WS_EX_TOOLWINDOW, kMainClass, L"Zipshot", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);

    if (test) {
        int rc = RunTest(argc, argv);
        DestroyWindow(g_main);
        LocalFree(argv);
        OleUninitialize();
        return rc;
    }

    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    ChangeWindowMessageFilterEx(g_main, g_taskbarCreated, MSGFLT_ALLOW, nullptr);
    ChangeWindowMessageFilterEx(g_main, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
    AddTray();
    RegisterHotkeys();
    if (!g_failedHotkeys.empty()) Balloon(BusyHotkeysText());
    else if (imported) Balloon(Tr(L"Настройки ShareX импортированы в zipshot.ini", L"ShareX settings imported into zipshot.ini"), NIIF_INFO);
    if (imported) Log(L"%s", importReport.substr(0, 1800).c_str());
    if (arg1 == L"--edit" && argc > argIdx + 1) {
        std::wstring file = argv[argIdx + 1];
        RunOnMain([file] {
            if (IsVideoFile(file)) OpenVideoEditor(file);
            else {
                auto img = std::make_shared<Image>();
                if (LoadImageFile(file, *img)) OpenEditor(img, file);
            }
        });
    } else if (int c = ParseCmd(arg1)) {
        std::wstring ready = c == C_ShowMain && argc > argIdx + 2 && std::wstring(argv[argIdx + 1]) == L"--ready-file"
                                 ? argv[argIdx + 2]
                                 : L"";
        RunOnMain([c, ready] {
            Run(c);
            if (!ready.empty() && !MainWindowWriteReady(ready)) Log(L"main window readiness report failed");
        });
    }
    LocalFree(argv);
    //Silent background update check 4s after startup (FluxTube-style), never blocks launch.
    // (No startup CaptureRect(1x1) so 0 MB of D3D11 staging textures are allocated until the first actual capture!)
    if (GetSettingBool(L"AutoUpdate", true)) SetTimer(g_main, kUpdateCheckTimer, 4000, nullptr);
    int rc = MessageLoop();
    if (mutex) CloseHandle(mutex);
    OleUninitialize();
    return rc;
}
