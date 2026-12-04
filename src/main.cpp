// Slopped Clipper - background replay buffer with a hotkey, no network code at all.

#include "common.h"
#include "config.h"
#include "recorder.h"

#include <shellapi.h>

#include <memory>

using namespace sc;

namespace {

constexpr UINT WM_APP_TRAY = WM_APP + 1;
constexpr int kHotkeyId = 1;
constexpr UINT kTrayId = 1;

enum MenuId : UINT {
    ID_SAVE = 100,
    ID_OPEN_FOLDER,
    ID_EDIT_SETTINGS,
    ID_RELOAD,
    ID_OPEN_LOG,
    ID_EXIT,
};

struct App {
    HWND hwnd = nullptr;
    UINT taskbarCreatedMsg = 0;
    Config cfg;
    Recorder recorder;
    std::wstring lastClip;
    bool hotkeyOk = false;
} g;

void Balloon(const std::wstring& title, const std::wstring& text, DWORD icon, bool sound) {
    NOTIFYICONDATAW nid{sizeof(nid)};
    nid.hWnd = g.hwnd;
    nid.uID = kTrayId;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = icon | (sound ? 0 : NIIF_NOSOUND);
    wcsncpy_s(nid.szInfoTitle, title.c_str(), _TRUNCATE);
    wcsncpy_s(nid.szInfo, text.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void UpdateTip() {
    NOTIFYICONDATAW nid{sizeof(nid)};
    nid.hWnd = g.hwnd;
    nid.uID = kTrayId;
    nid.uFlags = NIF_TIP;
    std::wstring tip = L"Slopped Clipper - ";
    tip += g.recorder.Running() ? (L"recording (" + g.cfg.hotkeyText + L" saves " + std::to_wstring(g.cfg.clipSeconds) + L" s)")
                                : L"stopped";
    wcsncpy_s(nid.szTip, tip.c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void AddTrayIcon() {
    NOTIFYICONDATAW nid{sizeof(nid)};
    nid.hWnd = g.hwnd;
    nid.uID = kTrayId;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_APP_TRAY;
    nid.hIcon = static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE));
    if (!nid.hIcon) nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(nid.szTip, L"Slopped Clipper");
    Shell_NotifyIconW(NIM_ADD, &nid);
    UpdateTip();
}

void RemoveTrayIcon() {
    NOTIFYICONDATAW nid{sizeof(nid)};
    nid.hWnd = g.hwnd;
    nid.uID = kTrayId;
    Shell_NotifyIconW(NIM_DELETE, &nid);
}

void ApplyConfig() {
    std::wstring cfgWarn;
    g.cfg = LoadConfig(ConfigPath(), cfgWarn);
    Log("Config: %d s, %d fps, max %dp, quality %d, monitor %d, audio %d, %s, hotkey %s, folder %s", g.cfg.clipSeconds,
        g.cfg.fps, g.cfg.maxHeight, g.cfg.quality, g.cfg.monitor, g.cfg.audio ? 1 : 0, ToUtf8(g.cfg.encoder).c_str(),
        ToUtf8(g.cfg.hotkeyText).c_str(), ToUtf8(g.cfg.folder).c_str());

    UnregisterHotKey(g.hwnd, kHotkeyId);
    g.hotkeyOk = RegisterHotKey(g.hwnd, kHotkeyId, g.cfg.hotkeyMods | MOD_NOREPEAT, g.cfg.hotkeyVk) != 0;
    if (!g.hotkeyOk) {
        Log("RegisterHotKey(%s) failed: %lu", ToUtf8(g.cfg.hotkeyText).c_str(), GetLastError());
        cfgWarn += (cfgWarn.empty() ? L"" : L"\n") + g.cfg.hotkeyText +
                   L" is already taken by another app. Pick another key in Settings.";
    }

    std::wstring recErr;
    const bool ok = g.recorder.Start(g.cfg, recErr);
    UpdateTip();

    if (!ok) {
        Balloon(L"Slopped Clipper isn't recording", recErr, NIIF_ERROR, true);
    } else if (!recErr.empty() || !cfgWarn.empty()) {
        std::wstring msg = recErr;
        if (!cfgWarn.empty()) msg += (msg.empty() ? L"" : L"\n") + cfgWarn;
        Balloon(L"Slopped Clipper", msg, NIIF_WARNING, false);
    } else if (g.cfg.notify) {
        Balloon(L"Slopped Clipper is recording",
                L"Press " + g.cfg.hotkeyText + L" to save the last " + std::to_wstring(g.cfg.clipSeconds) + L" seconds.",
                NIIF_INFO, false);
    }
}

void OpenFolder() {
    CreateDirectoryW(g.cfg.folder.c_str(), nullptr);
    ShellExecuteW(nullptr, L"open", g.cfg.folder.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void ShowMenu() {
    HMENU m = CreatePopupMenu();
    std::wstring save = L"Save clip now\t" + g.cfg.hotkeyText;
    AppendMenuW(m, MF_STRING | (g.recorder.Running() ? 0 : MF_GRAYED), ID_SAVE, save.c_str());
    AppendMenuW(m, MF_STRING, ID_OPEN_FOLDER, L"Open clips folder");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_EDIT_SETTINGS, L"Edit settings...");
    AppendMenuW(m, MF_STRING, ID_RELOAD, L"Reload settings");
    AppendMenuW(m, MF_STRING, ID_OPEN_LOG, L"Open log");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, ID_EXIT, L"Exit");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(g.hwnd);  // required so the menu closes when clicking elsewhere
    TrackPopupMenu(m, TPM_RIGHTBUTTON, pt.x, pt.y, 0, g.hwnd, nullptr);
    PostMessageW(g.hwnd, WM_NULL, 0, 0);
    DestroyMenu(m);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == g.taskbarCreatedMsg && msg != 0) {  // Explorer restarted
        AddTrayIcon();
        return 0;
    }
    switch (msg) {
    case WM_HOTKEY:
        if (wp == kHotkeyId) g.recorder.SaveClip(hwnd);
        return 0;

    case WM_APP_CLIP_DONE: {
        std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring*>(lp));
        if (wp) {
            g.lastClip = *text;
            const size_t slash = text->find_last_of(L'\\');
            const std::wstring name = slash == std::wstring::npos ? *text : text->substr(slash + 1);
            if (g.cfg.notify) Balloon(L"Clip saved", name, NIIF_INFO, g.cfg.sound);
            else if (g.cfg.sound) MessageBeep(MB_OK);
        } else {
            Balloon(L"Clip failed", *text, NIIF_ERROR, true);
        }
        return 0;
    }

    case WM_APP_TRAY:
        switch (LOWORD(lp)) {
        case WM_RBUTTONUP:
        case WM_CONTEXTMENU:
            ShowMenu();
            break;
        case WM_LBUTTONDBLCLK:
            OpenFolder();
            break;
        case NIN_BALLOONUSERCLICK:
            if (!g.lastClip.empty()) {
                std::wstring args = L"/select,\"" + g.lastClip + L"\"";
                ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
            }
            break;
        }
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case ID_SAVE:
            g.recorder.SaveClip(hwnd);
            break;
        case ID_OPEN_FOLDER:
            OpenFolder();
            break;
        case ID_EDIT_SETTINGS:
            ShellExecuteW(nullptr, L"open", L"notepad.exe", (L"\"" + ConfigPath() + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
            break;
        case ID_RELOAD:
            ApplyConfig();
            break;
        case ID_OPEN_LOG:
            ShellExecuteW(nullptr, L"open", L"notepad.exe", (L"\"" + ExeDir() + L"\\clipper.log\"").c_str(), nullptr,
                          SW_SHOWNORMAL);
            break;
        case ID_EXIT:
            DestroyWindow(hwnd);
            break;
        }
        return 0;

    case WM_DESTROY:
        UnregisterHotKey(hwnd, kHotkeyId);
        RemoveTrayIcon();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void EnablePerMonitorDpiAwareness() {
    // DXGI DuplicateOutput1 requires per-monitor awareness. Looked up dynamically for older SDKs.
    using Fn = BOOL(WINAPI*)(HANDLE);
    if (auto fn = reinterpret_cast<Fn>(
            reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext"))))
        fn(reinterpret_cast<HANDLE>(static_cast<intptr_t>(-4)));  // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
}

}  // namespace

int WINAPI WinMain(HINSTANCE inst, HINSTANCE, LPSTR, int) {
    HANDLE single = CreateMutexW(nullptr, TRUE, L"Local\\SloppedClipper.SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        MessageBoxW(nullptr, L"Slopped Clipper is already running (check the tray).", L"Slopped Clipper", MB_ICONINFORMATION);
        return 0;
    }

    EnablePerMonitorDpiAwareness();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    LogInit(ExeDir() + L"\\clipper.log");
    Log("Slopped Clipper starting");

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"SloppedClipperWnd";
    RegisterClassW(&wc);
    // Hidden top-level window (not message-only: those don't receive the TaskbarCreated broadcast).
    g.hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"Slopped Clipper", WS_POPUP, 0, 0, 0, 0, nullptr,
                             nullptr, inst, nullptr);
    g.taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");

    AddTrayIcon();
    ApplyConfig();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g.recorder.Stop();
    WaitForPendingSaves(10'000);
    Log("Exiting");
    LogShutdown();
    CoUninitialize();
    if (single) CloseHandle(single);
    return 0;
}
