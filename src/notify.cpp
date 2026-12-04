#include "notify.h"

#include <mmsystem.h>

#include <algorithm>

namespace sc {

namespace {

constexpr UINT_PTR kHideTimer = 1;
constexpr UINT kShowMs = 2200;

HWND g_overlay = nullptr;
bool g_captureExcluded = false;
std::wstring g_text;
bool g_error = false;
HFONT g_font = nullptr;
UINT g_fontDpi = 0;

UINT DpiForMonitor(HMONITOR mon) {
    using Fn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    static Fn fn = [] {
        HMODULE shcore = LoadLibraryW(L"shcore.dll");
        return shcore ? reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(shcore, "GetDpiForMonitor"))) : nullptr;
    }();
    UINT x = 96, y = 96;
    if (fn && SUCCEEDED(fn(mon, 0 /*MDT_EFFECTIVE_DPI*/, &x, &y))) return x;
    return 96;
}

HFONT FontFor(UINT dpi) {
    if (g_font && g_fontDpi == dpi) return g_font;
    if (g_font) DeleteObject(g_font);
    g_font = CreateFontW(-MulDiv(11, static_cast<int>(dpi), 72), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                         DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH,
                         L"Segoe UI");
    g_fontDpi = dpi;
    return g_font;
}

LRESULT CALLBACK OverlayProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);
        const UINT dpi = g_fontDpi ? g_fontDpi : 96;
        auto S = [dpi](int v) { return MulDiv(v, static_cast<int>(dpi), 96); };

        HBRUSH bg = CreateSolidBrush(RGB(32, 34, 37));
        FillRect(dc, &rc, bg);
        DeleteObject(bg);
        RECT bar = {0, 0, S(5), rc.bottom};
        HBRUSH accent = CreateSolidBrush(g_error ? RGB(237, 66, 69) : RGB(59, 165, 93));
        FillRect(dc, &bar, accent);
        DeleteObject(accent);

        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(242, 243, 245));
        HGDIOBJ old = SelectObject(dc, FontFor(dpi));
        RECT tr = {S(18), 0, rc.right - S(14), rc.bottom};
        DrawTextW(dc, g_text.c_str(), -1, &tr, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS | DT_NOPREFIX);
        SelectObject(dc, old);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_TIMER:
        if (wp == kHideTimer) {
            KillTimer(hwnd, kHideTimer);
            ShowWindow(hwnd, SW_HIDE);
        }
        return 0;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

bool EnsureOverlay() {
    if (g_overlay) return true;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSW wc{};
    wc.lpfnWndProc = OverlayProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"SloppedClipperOverlay";
    RegisterClassW(&wc);
    g_overlay = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE,
                                wc.lpszClassName, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, inst, nullptr);
    if (!g_overlay) return false;
    SetLayeredWindowAttributes(g_overlay, 0, 240, LWA_ALPHA);
    g_captureExcluded = SetWindowDisplayAffinity(g_overlay, WDA_EXCLUDEFROMCAPTURE) != 0;
    if (!g_captureExcluded)
        Log("Overlay: WDA_EXCLUDEFROMCAPTURE unsupported (needs Windows 10 2004+); popup disabled so it can't be recorded");
    return true;
}

}  // namespace

void ShowOverlay(const std::wstring& text, bool error) {
    if (!EnsureOverlay() || !g_captureExcluded) return;
    g_text = text;
    g_error = error;

    // Put it on the monitor the user is looking at (the game's).
    HWND fg = GetForegroundWindow();
    HMONITOR mon = MonitorFromWindow(fg ? fg : GetDesktopWindow(), MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    const UINT dpi = DpiForMonitor(mon);
    auto S = [dpi](int v) { return MulDiv(v, static_cast<int>(dpi), 96); };

    HDC dc = GetDC(g_overlay);
    HGDIOBJ old = SelectObject(dc, FontFor(dpi));
    RECT tr = {0, 0, 0, 0};
    DrawTextW(dc, text.c_str(), -1, &tr, DT_SINGLELINE | DT_CALCRECT | DT_NOPREFIX);
    SelectObject(dc, old);
    ReleaseDC(g_overlay, dc);

    const int w = std::min<int>(tr.right + S(32), S(520));
    const int h = S(44);
    const int x = mi.rcWork.right - w - S(24);
    const int y = mi.rcWork.top + S(24);
    SetWindowPos(g_overlay, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    SetWindowRgn(g_overlay, CreateRoundRectRgn(0, 0, w + 1, h + 1, S(12), S(12)), TRUE);
    InvalidateRect(g_overlay, nullptr, TRUE);
    SetTimer(g_overlay, kHideTimer, kShowMs, nullptr);
}

void PlayClipSound(const std::wstring& file) {
    if (!file.empty() && PlaySoundW(file.c_str(), nullptr, SND_FILENAME | SND_ASYNC | SND_NODEFAULT)) return;
    if (!file.empty()) Log("Couldn't play sound file %s, using default", ToUtf8(file).c_str());
    PlaySoundW(reinterpret_cast<LPCWSTR>(SND_ALIAS_SYSTEMASTERISK), nullptr, SND_ALIAS_ID | SND_ASYNC);
}

}  // namespace sc
