#include "settings_window.h"

#include "notify.h"
#include "audio_engine.h"    // ListAudioApps, ListMicrophones
#include "video_pipeline.h"  // ListMonitors

#include <commctrl.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <algorithm>
#include <vector>

namespace sc {

namespace {

enum Id : int {
    IDC_SECONDS = 200,
    IDC_FPS,
    IDC_RES,
    IDC_QUALITY,
    IDC_QUALITY_LABEL,
    IDC_MONITOR,
    IDC_ENCODER,
    IDC_AUDIO,
    IDC_FOLDER,
    IDC_FOLDER_BROWSE,
    IDC_HOTKEY,
    IDC_OVERLAY,
    IDC_TOAST,
    IDC_SOUND,
    IDC_SOUND_FILE,
    IDC_SOUND_BROWSE,
    IDC_SOUND_TEST,
    IDC_OPEN_FOLDER,
    IDC_TRACKS,
    IDC_TRACKS_HINT,
    IDC_MIC,
    IDC_MIC_DEVICE,
    IDC_MIC_VOL,
    IDC_MIC_VOL_LABEL,
    IDC_VOICE_APPS,
    IDC_GAME_APPS,
    IDC_BLACKLIST,
    IDC_APP_PICK,
    IDC_ADD_BLOCK,
    IDC_ADD_VOICE,
    IDC_ADD_GAME,
};

const int kResHeights[] = {720, 1080, 1440, 2160, 0};
const wchar_t* kResNames[] = {L"720p", L"1080p", L"1440p", L"2160p (4K)", L"Native"};
const wchar_t* kEncoders[] = {L"h264_nvenc", L"hevc_nvenc", L"av1_nvenc"};
const wchar_t* kEncoderNames[] = {L"H.264 (NVENC) - plays everywhere", L"HEVC (NVENC) - smaller files",
                                  L"AV1 (NVENC, RTX 40+) - smallest"};

struct State {
    HWND hwnd = nullptr;
    Config cfg;
    std::function<void(const Config&)> onSaved;
    std::function<void()> onClosed;
    HFONT font = nullptr;
    HFONT bold = nullptr;
    UINT dpi = 96;
    std::vector<int> resHeights;
    std::vector<std::wstring> encoders;
    std::vector<std::wstring> micIds;  // [0] = "" (Windows default)
    WORD initialHotkey = 0;
} g;

int S(int v) { return MulDiv(v, static_cast<int>(g.dpi), 96); }

UINT DpiOf(HWND hwnd) {
    using Fn = UINT(WINAPI*)(HWND);
    static Fn fn = reinterpret_cast<Fn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow")));
    return fn ? fn(hwnd) : 96;
}

HWND Ctl(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id = 0, DWORD ex = 0) {
    HWND c = CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(h), g.hwnd,
                             reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(g.font), TRUE);
    return c;
}
HWND Label(const wchar_t* text, int x, int y, int w) { return Ctl(L"STATIC", text, SS_LEFT, x, y + 3, w, 20); }
HWND Header(const wchar_t* text, int x, int y) {
    HWND h = Ctl(L"STATIC", text, SS_LEFT, x, y, 440, 20);
    SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(g.bold), TRUE);
    return h;
}
HWND Check(const wchar_t* text, int x, int y, int w, int id, bool on) {
    HWND c = Ctl(L"BUTTON", text, BS_AUTOCHECKBOX | WS_TABSTOP, x, y, w, 22, id);
    SendMessageW(c, BM_SETCHECK, on ? BST_CHECKED : BST_UNCHECKED, 0);
    return c;
}
HWND Item(int id) { return GetDlgItem(g.hwnd, id); }
bool Checked(int id) { return SendMessageW(Item(id), BM_GETCHECK, 0, 0) == BST_CHECKED; }
std::wstring Text(int id) {
    std::wstring s(static_cast<size_t>(GetWindowTextLengthW(Item(id))) + 1, L'\0');
    GetWindowTextW(Item(id), s.data(), static_cast<int>(s.size()));
    s.resize(wcslen(s.c_str()));
    return s;
}
void AddItems(int id, std::initializer_list<const wchar_t*> items) {
    for (auto* s : items) SendMessageW(Item(id), CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(s));
}

// Hotkey control uses HOTKEYF_* bits, RegisterHotKey uses MOD_* bits.
WORD ToHotkeyCtl(UINT mods, UINT vk) {
    BYTE f = 0;
    if (mods & MOD_SHIFT) f |= HOTKEYF_SHIFT;
    if (mods & MOD_CONTROL) f |= HOTKEYF_CONTROL;
    if (mods & MOD_ALT) f |= HOTKEYF_ALT;
    return MAKEWORD(static_cast<BYTE>(vk), f);
}
void FromHotkeyCtl(WORD v, UINT& mods, UINT& vk) {
    vk = LOBYTE(v);
    const BYTE f = HIBYTE(v);
    mods = 0;
    if (f & HOTKEYF_SHIFT) mods |= MOD_SHIFT;
    if (f & HOTKEYF_CONTROL) mods |= MOD_CONTROL;
    if (f & HOTKEYF_ALT) mods |= MOD_ALT;
}

void UpdateQualityLabel() {
    const int q = static_cast<int>(SendMessageW(Item(IDC_QUALITY), TBM_GETPOS, 0, 0));
    SetWindowTextW(Item(IDC_QUALITY_LABEL), (std::to_wstring(q) + L"%").c_str());
}

void UpdateMicVolumeLabel() {
    const int v = static_cast<int>(SendMessageW(Item(IDC_MIC_VOL), TBM_GETPOS, 0, 0));
    SetWindowTextW(Item(IDC_MIC_VOL_LABEL), (std::to_wstring(v) + L"%").c_str());
}

void UpdateAudioEnabled() {
    const BOOL audio = Checked(IDC_AUDIO);
    const BOOL mic = audio && Checked(IDC_MIC);
    for (int id : {IDC_TRACKS, IDC_MIC, IDC_VOICE_APPS, IDC_GAME_APPS, IDC_BLACKLIST, IDC_APP_PICK, IDC_ADD_BLOCK,
                   IDC_ADD_VOICE, IDC_ADD_GAME})
        EnableWindow(Item(id), audio);
    for (int id : {IDC_MIC_DEVICE, IDC_MIC_VOL}) EnableWindow(Item(id), mic);
    const bool separate = SendMessageW(Item(IDC_TRACKS), CB_GETCURSEL, 0, 0) == 0;
    SetWindowTextW(Item(IDC_TRACKS_HINT), separate ? L"Track 1 = Game. Most players only play track 1."
                                                   : L"Everything (and the mic) mixed into one track.");
}

// Appends the picked app to one of the list edits.
void AddPickedApp(int listId) {
    const std::wstring app = Text(IDC_APP_PICK);
    if (app.empty()) return;
    auto list = ParseAppList(Text(listId));
    for (const auto& a : ParseAppList(app))
        if (std::find(list.begin(), list.end(), a) == list.end()) list.push_back(a);
    SetWindowTextW(Item(listId), JoinAppList(list).c_str());
}

void UpdateSoundEnabled() {
    const BOOL on = Checked(IDC_SOUND);
    EnableWindow(Item(IDC_SOUND_FILE), on);
    EnableWindow(Item(IDC_SOUND_BROWSE), on);
    EnableWindow(Item(IDC_SOUND_TEST), on);
}

bool PickPath(bool folder, std::wstring& inout) {
    ComPtr<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return false;
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_FORCEFILESYSTEM | (folder ? FOS_PICKFOLDERS : FOS_FILEMUSTEXIST));
    if (!folder) {
        const COMDLG_FILTERSPEC spec[] = {{L"WAV audio", L"*.wav"}, {L"All files", L"*.*"}};
        dlg->SetFileTypes(2, spec);
    }
    if (!inout.empty()) {
        std::wstring dir = inout;
        if (!folder) {
            const size_t bs = dir.find_last_of(L'\\');
            dir = bs == std::wstring::npos ? L"" : dir.substr(0, bs);
        }
        ComPtr<IShellItem> start;
        if (!dir.empty() && SUCCEEDED(SHCreateItemFromParsingName(dir.c_str(), nullptr, IID_PPV_ARGS(&start))))
            dlg->SetFolder(start.Get());
    }
    if (dlg->Show(g.hwnd) != S_OK) return false;
    ComPtr<IShellItem> item;
    PWSTR path = nullptr;
    if (FAILED(dlg->GetResult(&item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) return false;
    inout = path;
    CoTaskMemFree(path);
    return true;
}

void BuildControls() {
    const Config& c = g.cfg;
    int L = 16, C = 150;  // left column: label x, control x
    int y = 14;

    // ---------------- left column: Recording, Saving
    Header(L"Recording", L, y);
    y += 28;
    Label(L"Clip length", L, y, 130);
    Ctl(WC_COMBOBOXW, L"", CBS_DROPDOWN | WS_VSCROLL | WS_TABSTOP, C, y, 90, 200, IDC_SECONDS);
    AddItems(IDC_SECONDS, {L"15", L"30", L"45", L"60", L"90", L"120", L"180", L"300"});
    SetWindowTextW(Item(IDC_SECONDS), std::to_wstring(c.clipSeconds).c_str());
    Label(L"seconds", C + 98, y, 80);
    y += 32;

    Label(L"Frame rate", L, y, 130);
    Ctl(WC_COMBOBOXW, L"", CBS_DROPDOWN | WS_VSCROLL | WS_TABSTOP, C, y, 90, 200, IDC_FPS);
    AddItems(IDC_FPS, {L"30", L"60", L"120", L"144", L"165", L"240"});
    SetWindowTextW(Item(IDC_FPS), std::to_wstring(c.fps).c_str());
    Label(L"fps", C + 98, y, 80);
    y += 32;

    Label(L"Max resolution", L, y, 130);
    Ctl(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP, C, y, 150, 200, IDC_RES);
    g.resHeights.assign(std::begin(kResHeights), std::end(kResHeights));
    for (auto* n : kResNames) SendMessageW(Item(IDC_RES), CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(n));
    if (std::find(g.resHeights.begin(), g.resHeights.end(), c.maxHeight) == g.resHeights.end()) {
        g.resHeights.push_back(c.maxHeight);
        SendMessageW(Item(IDC_RES), CB_ADDSTRING, 0, reinterpret_cast<LPARAM>((std::to_wstring(c.maxHeight) + L"p").c_str()));
    }
    SendMessageW(Item(IDC_RES), CB_SETCURSEL,
                 std::find(g.resHeights.begin(), g.resHeights.end(), c.maxHeight) - g.resHeights.begin(), 0);
    y += 32;

    Label(L"Quality", L, y, 130);
    HWND tb = Ctl(TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_NOTICKS | WS_TABSTOP, C - 4, y, 250, 26, IDC_QUALITY);
    SendMessageW(tb, TBM_SETRANGE, TRUE, MAKELPARAM(10, 100));
    SendMessageW(tb, TBM_SETPAGESIZE, 0, 5);
    SendMessageW(tb, TBM_SETPOS, TRUE, c.quality);
    Ctl(L"STATIC", L"", SS_LEFT, C + 252, y + 3, 50, 20, IDC_QUALITY_LABEL);
    UpdateQualityLabel();
    y += 24;
    EnableWindow(Label(L"Higher quality = bigger files. 75% is recommended.", C, y, 300), FALSE);
    y += 30;

    Label(L"Monitor", L, y, 130);
    Ctl(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP, C, y, 300, 200, IDC_MONITOR);
    const auto monitors = ListMonitors();
    for (const auto& m : monitors) SendMessageW(Item(IDC_MONITOR), CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(m.c_str()));
    if (monitors.empty()) SendMessageW(Item(IDC_MONITOR), CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Primary"));
    SendMessageW(Item(IDC_MONITOR), CB_SETCURSEL,
                 std::min<int>(c.monitor, std::max<int>(0, static_cast<int>(monitors.size()) - 1)), 0);
    y += 32;

    Label(L"Encoder", L, y, 130);
    Ctl(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP, C, y, 300, 200, IDC_ENCODER);
    g.encoders.assign(std::begin(kEncoders), std::end(kEncoders));
    for (auto* n : kEncoderNames) SendMessageW(Item(IDC_ENCODER), CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(n));
    if (std::find(g.encoders.begin(), g.encoders.end(), c.encoder) == g.encoders.end()) {
        g.encoders.push_back(c.encoder);
        SendMessageW(Item(IDC_ENCODER), CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(c.encoder.c_str()));
    }
    SendMessageW(Item(IDC_ENCODER), CB_SETCURSEL,
                 std::find(g.encoders.begin(), g.encoders.end(), c.encoder) - g.encoders.begin(), 0);
    y += 44;

    Header(L"Saving", L, y);
    y += 28;
    Label(L"Save clips to", L, y, 130);
    Ctl(L"EDIT", c.folder.c_str(), ES_AUTOHSCROLL | WS_TABSTOP, C, y, 224, 24, IDC_FOLDER, WS_EX_CLIENTEDGE);
    Ctl(L"BUTTON", L"Browse...", BS_PUSHBUTTON | WS_TABSTOP, C + 230, y - 1, 70, 26, IDC_FOLDER_BROWSE);
    y += 34;
    Label(L"Clip hotkey", L, y, 130);
    Ctl(HOTKEY_CLASSW, L"", WS_TABSTOP, C, y, 150, 24, IDC_HOTKEY, WS_EX_CLIENTEDGE);
    g.initialHotkey = ToHotkeyCtl(c.hotkeyMods, c.hotkeyVk);
    SendMessageW(Item(IDC_HOTKEY), HKM_SETHOTKEY, g.initialHotkey, 0);
    EnableWindow(Label(L"Click, then press the keys", C + 158, y, 150), FALSE);
    y += 38;

    Header(L"After a clip is saved", L, y);
    y += 28;
    Check(L"Show a popup (auto-closes, never appears in recordings)", L, y, 440, IDC_OVERLAY, c.overlay);
    y += 26;
    Check(L"Windows notification (this one DOES show up in recordings)", L, y, 440, IDC_TOAST, c.toast);
    y += 26;
    Check(L"Play a sound (never recorded)", L, y, 440, IDC_SOUND, c.sound);
    y += 28;
    Label(L"Sound file (.wav)", L + 20, y, 120);
    Ctl(L"EDIT", c.soundFile.c_str(), ES_AUTOHSCROLL | WS_TABSTOP, C, y, 166, 24, IDC_SOUND_FILE, WS_EX_CLIENTEDGE);
    SendMessageW(Item(IDC_SOUND_FILE), EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"Windows default"));
    Ctl(L"BUTTON", L"Browse...", BS_PUSHBUTTON | WS_TABSTOP, C + 172, y - 1, 70, 26, IDC_SOUND_BROWSE);
    Ctl(L"BUTTON", L"Test", BS_PUSHBUTTON | WS_TABSTOP, C + 246, y - 1, 54, 26, IDC_SOUND_TEST);
    UpdateSoundEnabled();
    const int leftBottom = y + 36;

    // ---------------- right column: Audio
    L = 486;
    C = 620;
    y = 14;
    Header(L"Audio", L, y);
    y += 28;
    Check(L"Record audio (this app's own sounds are never recorded)", L, y, 440, IDC_AUDIO, c.audio);
    y += 30;
    Label(L"Tracks", L, y, 130);
    Ctl(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP, C, y, 300, 200, IDC_TRACKS);
    AddItems(IDC_TRACKS, {L"Separate: Game / Voice chat / Desktop / Mic", L"Single mixed track"});
    SendMessageW(Item(IDC_TRACKS), CB_SETCURSEL, c.audioSeparate ? 0 : 1, 0);
    y += 28;
    HWND th = Ctl(L"STATIC", L"", SS_LEFT, C, y, 300, 20, IDC_TRACKS_HINT);
    EnableWindow(th, FALSE);
    y += 30;

    Check(L"Record microphone", L, y, 300, IDC_MIC, c.mic);
    y += 30;
    Label(L"Microphone", L + 20, y, 110);
    Ctl(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, C, y, 300, 240, IDC_MIC_DEVICE);
    g.micIds = {L""};
    SendMessageW(Item(IDC_MIC_DEVICE), CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Windows default"));
    int micSel = 0;
    for (const auto& d : ListMicrophones()) {
        g.micIds.push_back(d.id);
        SendMessageW(Item(IDC_MIC_DEVICE), CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(d.name.c_str()));
        if (d.id == c.micDevice) micSel = static_cast<int>(g.micIds.size()) - 1;
    }
    if (!c.micDevice.empty() && micSel == 0) {
        g.micIds.push_back(c.micDevice);
        SendMessageW(Item(IDC_MIC_DEVICE), CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"(saved device, not connected)"));
        micSel = static_cast<int>(g.micIds.size()) - 1;
    }
    SendMessageW(Item(IDC_MIC_DEVICE), CB_SETCURSEL, micSel, 0);
    y += 32;
    Label(L"Mic volume", L + 20, y, 110);
    HWND mv = Ctl(TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_NOTICKS | WS_TABSTOP, C - 4, y, 250, 26, IDC_MIC_VOL);
    SendMessageW(mv, TBM_SETRANGE, TRUE, MAKELPARAM(0, 200));
    SendMessageW(mv, TBM_SETPAGESIZE, 0, 10);
    SendMessageW(mv, TBM_SETPOS, TRUE, c.micVolume);
    Ctl(L"STATIC", L"", SS_LEFT, C + 252, y + 3, 50, 20, IDC_MIC_VOL_LABEL);
    UpdateMicVolumeLabel();
    y += 40;

    EnableWindow(Label(L"Comma-separated .exe names. steam.exe also covers steamwebhelper.exe.", L, y, 440), FALSE);
    y += 26;
    Label(L"Voice chat apps", L, y, 130);
    Ctl(L"EDIT", JoinAppList(c.voiceApps).c_str(), ES_AUTOHSCROLL | WS_TABSTOP, C, y, 300, 24, IDC_VOICE_APPS,
        WS_EX_CLIENTEDGE);
    y += 32;
    Label(L"Always a game", L, y, 130);
    Ctl(L"EDIT", JoinAppList(c.gameApps).c_str(), ES_AUTOHSCROLL | WS_TABSTOP, C, y, 300, 24, IDC_GAME_APPS,
        WS_EX_CLIENTEDGE);
    SendMessageW(Item(IDC_GAME_APPS), EM_SETCUEBANNER, TRUE,
                 reinterpret_cast<LPARAM>(L"Auto: the last fullscreen app you focused"));
    y += 32;
    Label(L"Never record", L, y, 130);
    Ctl(L"EDIT", JoinAppList(c.blacklist).c_str(), ES_AUTOHSCROLL | WS_TABSTOP, C, y, 300, 24, IDC_BLACKLIST,
        WS_EX_CLIENTEDGE);
    SendMessageW(Item(IDC_BLACKLIST), EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"e.g. steam.exe"));
    y += 34;
    Label(L"Apps playing audio", L, y, 130);
    Ctl(WC_COMBOBOXW, L"", CBS_DROPDOWN | WS_VSCROLL | WS_TABSTOP, C, y, 130, 240, IDC_APP_PICK);
    for (const auto& a : ListAudioApps())
        SendMessageW(Item(IDC_APP_PICK), CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(a.c_str()));
    SendMessageW(Item(IDC_APP_PICK), CB_SETCURSEL, 0, 0);
    Ctl(L"BUTTON", L"Block", BS_PUSHBUTTON | WS_TABSTOP, C + 136, y - 1, 52, 26, IDC_ADD_BLOCK);
    Ctl(L"BUTTON", L"Voice", BS_PUSHBUTTON | WS_TABSTOP, C + 192, y - 1, 52, 26, IDC_ADD_VOICE);
    Ctl(L"BUTTON", L"Game", BS_PUSHBUTTON | WS_TABSTOP, C + 248, y - 1, 52, 26, IDC_ADD_GAME);
    UpdateAudioEnabled();
    y += 36;

    // ---------------- buttons
    y = std::max(y, leftBottom) + 8;
    Ctl(L"BUTTON", L"Open clips folder", BS_PUSHBUTTON | WS_TABSTOP, 16, y, 130, 28, IDC_OPEN_FOLDER);
    Ctl(L"BUTTON", L"Save", BS_DEFPUSHBUTTON | WS_TABSTOP, C + 146, y, 74, 28, IDOK);
    Ctl(L"BUTTON", L"Cancel", BS_PUSHBUTTON | WS_TABSTOP, C + 226, y, 74, 28, IDCANCEL);
    y += 44;

    RECT r = {0, 0, S(C + 316), S(y)};
    AdjustWindowRectEx(&r, GetWindowLongW(g.hwnd, GWL_STYLE), FALSE, GetWindowLongW(g.hwnd, GWL_EXSTYLE));
    SetWindowPos(g.hwnd, nullptr, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
}

bool Collect(Config& out) {
    out = g.cfg;
    auto fail = [](const wchar_t* msg, int focus) {
        MessageBoxW(g.hwnd, msg, L"Slopped Clipper", MB_ICONWARNING);
        SetFocus(Item(focus));
        return false;
    };

    const int secs = _wtoi(Text(IDC_SECONDS).c_str());
    if (secs < 5 || secs > 300) return fail(L"Clip length must be between 5 and 300 seconds.", IDC_SECONDS);
    const int fps = _wtoi(Text(IDC_FPS).c_str());
    if (fps < 10 || fps > 240) return fail(L"Frame rate must be between 10 and 240.", IDC_FPS);
    out.clipSeconds = secs;
    out.fps = fps;
    out.maxHeight = g.resHeights[static_cast<size_t>(SendMessageW(Item(IDC_RES), CB_GETCURSEL, 0, 0))];
    out.quality = static_cast<int>(SendMessageW(Item(IDC_QUALITY), TBM_GETPOS, 0, 0));
    out.monitor = std::max(0, static_cast<int>(SendMessageW(Item(IDC_MONITOR), CB_GETCURSEL, 0, 0)));
    out.encoder = g.encoders[static_cast<size_t>(SendMessageW(Item(IDC_ENCODER), CB_GETCURSEL, 0, 0))];
    out.audio = Checked(IDC_AUDIO);
    out.audioSeparate = SendMessageW(Item(IDC_TRACKS), CB_GETCURSEL, 0, 0) == 0;
    out.mic = Checked(IDC_MIC);
    out.micDevice = g.micIds[static_cast<size_t>(std::max<LRESULT>(0, SendMessageW(Item(IDC_MIC_DEVICE), CB_GETCURSEL, 0, 0)))];
    out.micVolume = static_cast<int>(SendMessageW(Item(IDC_MIC_VOL), TBM_GETPOS, 0, 0));
    out.voiceApps = ParseAppList(Text(IDC_VOICE_APPS));
    out.gameApps = ParseAppList(Text(IDC_GAME_APPS));
    out.blacklist = ParseAppList(Text(IDC_BLACKLIST));

    out.folder = Text(IDC_FOLDER);
    if (out.folder.empty()) return fail(L"Pick a folder to save clips to.", IDC_FOLDER);

    const WORD hk = static_cast<WORD>(SendMessageW(Item(IDC_HOTKEY), HKM_GETHOTKEY, 0, 0));
    if (hk != g.initialHotkey) {  // unchanged keeps the original (the control can't show Win+)
        UINT mods = 0, vk = 0;
        FromHotkeyCtl(hk, mods, vk);
        if (!vk) return fail(L"Set a hotkey for saving clips.", IDC_HOTKEY);
        const bool plainKey = (vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9') || vk == VK_SPACE;
        if (!mods && plainKey) return fail(L"Add Ctrl, Alt or Shift to that hotkey, or it'll fire while you type.", IDC_HOTKEY);
        out.hotkeyMods = mods;
        out.hotkeyVk = vk;
    }
    out.hotkeyText = HotkeyToText(out.hotkeyMods, out.hotkeyVk);

    out.overlay = Checked(IDC_OVERLAY);
    out.toast = Checked(IDC_TOAST);
    out.sound = Checked(IDC_SOUND);
    out.soundFile = Text(IDC_SOUND_FILE);
    return true;
}

LRESULT CALLBACK SettingsProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_HSCROLL:
        if (reinterpret_cast<HWND>(lp) == Item(IDC_QUALITY)) UpdateQualityLabel();
        if (reinterpret_cast<HWND>(lp) == Item(IDC_MIC_VOL)) UpdateMicVolumeLabel();
        return 0;
    case WM_CTLCOLORSTATIC: {  // plain window background instead of the dialog grey
        HDC dc = reinterpret_cast<HDC>(wp);
        SetBkColor(dc, GetSysColor(COLOR_WINDOW));
        if (!IsWindowEnabled(reinterpret_cast<HWND>(lp))) SetTextColor(dc, GetSysColor(COLOR_GRAYTEXT));
        return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_SOUND:
            UpdateSoundEnabled();
            break;
        case IDC_AUDIO:
        case IDC_MIC:
            UpdateAudioEnabled();
            break;
        case IDC_TRACKS:
            if (HIWORD(wp) == CBN_SELCHANGE) UpdateAudioEnabled();
            break;
        case IDC_ADD_BLOCK:
            AddPickedApp(IDC_BLACKLIST);
            break;
        case IDC_ADD_VOICE:
            AddPickedApp(IDC_VOICE_APPS);
            break;
        case IDC_ADD_GAME:
            AddPickedApp(IDC_GAME_APPS);
            break;
        case IDC_FOLDER_BROWSE: {
            std::wstring p = Text(IDC_FOLDER);
            if (PickPath(true, p)) SetWindowTextW(Item(IDC_FOLDER), p.c_str());
            break;
        }
        case IDC_SOUND_BROWSE: {
            std::wstring p = Text(IDC_SOUND_FILE);
            if (PickPath(false, p)) SetWindowTextW(Item(IDC_SOUND_FILE), p.c_str());
            break;
        }
        case IDC_SOUND_TEST:
            PlayClipSound(Text(IDC_SOUND_FILE));
            break;
        case IDC_OPEN_FOLDER: {
            const std::wstring f = Text(IDC_FOLDER);
            CreateDirectoryW(f.c_str(), nullptr);
            ShellExecuteW(hwnd, L"open", f.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            break;
        }
        case IDOK: {
            Config c;
            if (!Collect(c)) break;
            if (g.onSaved) g.onSaved(c);
            DestroyWindow(hwnd);
            break;
        }
        case IDCANCEL:
            DestroyWindow(hwnd);
            break;
        }
        return 0;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY: {
        g.hwnd = nullptr;
        if (g.font) DeleteObject(g.font);
        if (g.bold) DeleteObject(g.bold);
        g.font = g.bold = nullptr;
        auto onClosed = std::move(g.onClosed);
        g.onSaved = nullptr;
        if (onClosed) onClosed();
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

HWND SettingsHwnd() { return g.hwnd; }

void OpenSettings(const Config& current, std::function<void(const Config&)> onSaved, std::function<void()> onClosed) {
    if (g.hwnd) {
        ShowWindow(g.hwnd, SW_RESTORE);
        SetForegroundWindow(g.hwnd);
        return;
    }
    static bool registered = [] {
        INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES | ICC_BAR_CLASSES | ICC_HOTKEY_CLASS};
        InitCommonControlsEx(&icc);
        WNDCLASSW wc{};
        wc.lpfnWndProc = SettingsProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
        wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        wc.lpszClassName = L"SloppedClipperSettings";
        return RegisterClassW(&wc) != 0;
    }();
    (void)registered;

    g.cfg = current;
    g.onSaved = std::move(onSaved);
    g.onClosed = std::move(onClosed);
    g.hwnd = CreateWindowExW(WS_EX_CONTROLPARENT, L"SloppedClipperSettings", L"Slopped Clipper - Settings",
                             WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, CW_USEDEFAULT, CW_USEDEFAULT,
                             100, 100, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    g.dpi = DpiOf(g.hwnd);
    g.font = CreateFontW(-MulDiv(9, static_cast<int>(g.dpi), 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                         OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    g.bold = CreateFontW(-MulDiv(10, static_cast<int>(g.dpi), 72), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                         DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH,
                         L"Segoe UI");
    BuildControls();

    // Center on the monitor under the cursor.
    POINT pt;
    GetCursorPos(&pt);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY), &mi);
    RECT wr;
    GetWindowRect(g.hwnd, &wr);
    const int w = wr.right - wr.left, h = wr.bottom - wr.top;
    SetWindowPos(g.hwnd, nullptr, mi.rcWork.left + (mi.rcWork.right - mi.rcWork.left - w) / 2,
                 mi.rcWork.top + (mi.rcWork.bottom - mi.rcWork.top - h) / 2, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    ShowWindow(g.hwnd, SW_SHOW);
    SetForegroundWindow(g.hwnd);
}

}  // namespace sc
