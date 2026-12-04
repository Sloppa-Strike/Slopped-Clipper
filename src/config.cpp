#include "config.h"

#include <algorithm>
#include <cstdio>
#include <cwctype>
#include <vector>

namespace sc {

namespace {

const wchar_t kDefaultIni[] =
    L"; Slopped Clipper settings. Use \"Reload settings\" in the tray menu after editing.\r\n"
    L"\r\n"
    L"[clip]\r\n"
    L"; Seconds of footage saved when the hotkey is pressed (5-300).\r\n"
    L"seconds=30\r\n"
    L"; Capture frame rate (10-240).\r\n"
    L"fps=60\r\n"
    L"; Maximum output height; larger displays are downscaled on the GPU. 0 = native.\r\n"
    L"max_height=1080\r\n"
    L"; 10-100. Higher = better quality and bigger files. 75 is a good default.\r\n"
    L"quality=75\r\n"
    L"\r\n"
    L"[capture]\r\n"
    L"; 0 = primary monitor, 1 = next monitor, ...\r\n"
    L"monitor=0\r\n"
    L"; 1 = record desktop audio (whatever plays on the default output device).\r\n"
    L"audio=1\r\n"
    L"; HDR monitors only: brightness (nits) that becomes white in the SDR clip. 0 = use Windows'\r\n"
    L"; \"SDR content brightness\" setting. Raise it if clips look too bright, lower it if too dark.\r\n"
    L"hdr_white_nits=0\r\n"
    L"\r\n"
    L"[audio]\r\n"
    L"; tracks=separate: track 1 Game, 2 Voice chat, 3 Desktop (everything else), 4 Microphone.\r\n"
    L";   Most players / Discord / browsers only play track 1. Use tracks=mixed for one combined track.\r\n"
    L"tracks=separate\r\n"
    L"mic=0\r\n"
    L"; Microphone endpoint ID (pick it in Settings). Empty = Windows default microphone.\r\n"
    L"mic_device=\r\n"
    L"mic_volume=100\r\n"
    L"; Comma-separated .exe names. A name also covers helpers named after it (steam.exe covers\r\n"
    L"; steamwebhelper.exe) but never games a launcher started.\r\n"
    L"voice_apps=discord.exe, discordptb.exe, discordcanary.exe\r\n"
    L"; Always treated as the game, even windowed. Otherwise the game is the last fullscreen app in focus.\r\n"
    L"game_apps=\r\n"
    L"; Never recorded, on any track.\r\n"
    L"blacklist=\r\n"
    L"\r\n"
    L"[encoder]\r\n"
    L"; h264_nvenc, hevc_nvenc or av1_nvenc (av1 needs an RTX 40 series or newer).\r\n"
    L"codec=h264_nvenc\r\n"
    L"\r\n"
    L"[output]\r\n"
    L"folder=%USERPROFILE%\\Videos\\Slopped Clips\r\n"
    L"; On-screen popup after saving. It is hidden from recordings and closes by itself.\r\n"
    L"overlay=1\r\n"
    L"; Windows notification after saving (these DO show up in recordings).\r\n"
    L"toast=0\r\n"
    L"sound=1\r\n"
    L"; Custom .wav to play on save. Empty = Windows default. Never recorded into clips.\r\n"
    L"sound_file=\r\n"
    L"\r\n"
    L"[hotkey]\r\n"
    L"; Modifiers: Ctrl, Alt, Shift, Win. Keys: A-Z, 0-9, F1-F24, PrintScreen, Insert, Delete,\r\n"
    L"; Home, End, PageUp, PageDown, Pause, ScrollLock, Space, Up, Down, Left, Right, Num0-Num9,\r\n"
    L"; or a virtual-key code like 0xC0.\r\n"
    L"save=Alt+C\r\n";

std::wstring ReadStr(const std::wstring& path, const wchar_t* sec, const wchar_t* key, const wchar_t* def) {
    std::vector<wchar_t> buf(1024);
    DWORD n = GetPrivateProfileStringW(sec, key, def, buf.data(), static_cast<DWORD>(buf.size()), path.c_str());
    return std::wstring(buf.data(), n);
}

int ReadInt(const std::wstring& path, const wchar_t* sec, const wchar_t* key, int def, int lo, int hi) {
    int v = static_cast<int>(GetPrivateProfileIntW(sec, key, def, path.c_str()));
    return std::clamp(v, lo, hi);
}

std::wstring Expand(const std::wstring& s) {
    DWORD n = ExpandEnvironmentStringsW(s.c_str(), nullptr, 0);
    if (!n) return s;
    std::wstring out(n, L'\0');
    ExpandEnvironmentStringsW(s.c_str(), out.data(), n);
    out.resize(n - 1);
    return out;
}

std::wstring Trim(const std::wstring& s) {
    size_t a = 0, b = s.size();
    while (a < b && iswspace(s[a])) ++a;
    while (b > a && iswspace(s[b - 1])) --b;
    return s.substr(a, b - a);
}

std::wstring Lower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}

struct NamedKey {
    UINT vk;
    const wchar_t* name;
};
const NamedKey kNamedKeys[] = {
    {VK_SNAPSHOT, L"PrintScreen"}, {VK_INSERT, L"Insert"}, {VK_DELETE, L"Delete"}, {VK_HOME, L"Home"},
    {VK_END, L"End"},              {VK_PRIOR, L"PageUp"},  {VK_NEXT, L"PageDown"}, {VK_PAUSE, L"Pause"},
    {VK_SCROLL, L"ScrollLock"},    {VK_SPACE, L"Space"},   {VK_UP, L"Up"},         {VK_DOWN, L"Down"},
    {VK_LEFT, L"Left"},            {VK_RIGHT, L"Right"},
};

}  // namespace

std::wstring ConfigPath() { return ExeDir() + L"\\clipper.ini"; }

int QualityToCq(int quality) {
    quality = std::clamp(quality, 10, 100);
    // 10% -> cq 38, 75% -> cq 24, 100% -> cq 18
    return static_cast<int>(38.0 - (quality - 10) * (20.0 / 90.0) + 0.5);
}

bool ParseHotkey(const std::wstring& text, UINT& mods, UINT& vk) {
    mods = 0;
    vk = 0;
    std::wstring rest = text;
    std::vector<std::wstring> parts;
    size_t pos;
    while ((pos = rest.find(L'+')) != std::wstring::npos) {
        parts.push_back(Trim(rest.substr(0, pos)));
        rest = rest.substr(pos + 1);
    }
    parts.push_back(Trim(rest));

    for (size_t i = 0; i < parts.size(); ++i) {
        const std::wstring p = Lower(parts[i]);
        const bool last = (i + 1 == parts.size());
        if (p == L"ctrl" || p == L"control") { mods |= MOD_CONTROL; continue; }
        if (p == L"alt") { mods |= MOD_ALT; continue; }
        if (p == L"shift") { mods |= MOD_SHIFT; continue; }
        if (p == L"win") { mods |= MOD_WIN; continue; }
        if (!last || vk) return false;

        if (p.size() == 1 && ((p[0] >= L'a' && p[0] <= L'z') || (p[0] >= L'0' && p[0] <= L'9'))) {
            vk = static_cast<UINT>(towupper(p[0]));
        } else if (p.size() >= 2 && p[0] == L'f' && iswdigit(p[1])) {
            int n = _wtoi(p.c_str() + 1);
            if (n < 1 || n > 24) return false;
            vk = VK_F1 + (n - 1);
        } else if (p.size() == 4 && p.compare(0, 3, L"num") == 0 && iswdigit(p[3])) {
            vk = VK_NUMPAD0 + (p[3] - L'0');
        } else if (p.size() > 2 && p.compare(0, 2, L"0x") == 0) {
            vk = static_cast<UINT>(wcstoul(p.c_str() + 2, nullptr, 16));
            if (vk == 0 || vk > 0xFE) return false;
        } else if (p == L"prtsc") {
            vk = VK_SNAPSHOT;
        } else {
            for (const auto& nk : kNamedKeys)
                if (p == Lower(nk.name)) vk = nk.vk;
            if (!vk) return false;
        }
    }
    return vk != 0;
}

std::vector<std::wstring> ParseAppList(const std::wstring& s) {
    std::vector<std::wstring> out;
    size_t start = 0;
    while (start <= s.size()) {
        size_t end = s.find_first_of(L",;", start);
        if (end == std::wstring::npos) end = s.size();
        std::wstring item = Lower(Trim(s.substr(start, end - start)));
        if (!item.empty()) {
            if (item.size() < 4 || item.compare(item.size() - 4, 4, L".exe") != 0) item += L".exe";
            if (std::find(out.begin(), out.end(), item) == out.end()) out.push_back(item);
        }
        start = end + 1;
    }
    return out;
}

std::wstring JoinAppList(const std::vector<std::wstring>& v) {
    std::wstring s;
    for (const auto& x : v) s += (s.empty() ? L"" : L", ") + x;
    return s;
}

std::wstring HotkeyToText(UINT mods, UINT vk) {
    std::wstring s;
    if (mods & MOD_CONTROL) s += L"Ctrl+";
    if (mods & MOD_ALT) s += L"Alt+";
    if (mods & MOD_SHIFT) s += L"Shift+";
    if (mods & MOD_WIN) s += L"Win+";
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return s + static_cast<wchar_t>(vk);
    if (vk >= VK_F1 && vk <= VK_F24) return s + L"F" + std::to_wstring(vk - VK_F1 + 1);
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return s + L"Num" + std::to_wstring(vk - VK_NUMPAD0);
    for (const auto& nk : kNamedKeys)
        if (nk.vk == vk) return s + nk.name;
    wchar_t hex[8];
    swprintf(hex, 8, L"0x%02X", vk);
    return s + hex;
}

bool SaveConfig(const std::wstring& path, const Config& c) {
    std::wstring warn;
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) LoadConfig(path, warn);  // create commented file
    const wchar_t* f = path.c_str();
    auto put = [&](const wchar_t* sec, const wchar_t* key, const std::wstring& v) {
        return WritePrivateProfileStringW(sec, key, v.c_str(), f) != 0;
    };
    auto num = [](int v) { return std::to_wstring(v); };
    bool ok = put(L"clip", L"seconds", num(c.clipSeconds));
    ok &= put(L"clip", L"fps", num(c.fps));
    ok &= put(L"clip", L"max_height", num(c.maxHeight));
    ok &= put(L"clip", L"quality", num(c.quality));
    ok &= put(L"capture", L"monitor", num(c.monitor));
    ok &= put(L"capture", L"audio", num(c.audio));
    ok &= put(L"capture", L"hdr_white_nits", num(c.hdrWhiteNits));
    ok &= put(L"audio", L"tracks", c.audioSeparate ? L"separate" : L"mixed");
    ok &= put(L"audio", L"mic", num(c.mic));
    ok &= put(L"audio", L"mic_device", c.micDevice);
    ok &= put(L"audio", L"mic_volume", num(c.micVolume));
    ok &= put(L"audio", L"voice_apps", JoinAppList(c.voiceApps));
    ok &= put(L"audio", L"game_apps", JoinAppList(c.gameApps));
    ok &= put(L"audio", L"blacklist", JoinAppList(c.blacklist));
    ok &= put(L"encoder", L"codec", c.encoder);
    ok &= put(L"output", L"folder", c.folder);
    ok &= put(L"output", L"overlay", num(c.overlay));
    ok &= put(L"output", L"toast", num(c.toast));
    ok &= put(L"output", L"sound", num(c.sound));
    ok &= put(L"output", L"sound_file", c.soundFile);
    ok &= put(L"hotkey", L"save", HotkeyToText(c.hotkeyMods, c.hotkeyVk));
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, f);  // flush the profile cache
    return ok;
}

Config LoadConfig(const std::wstring& path, std::wstring& warning) {
    warning.clear();
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
        // UTF-16LE with BOM so GetPrivateProfileString handles non-ASCII folder names.
        if (FILE* f = _wfopen(path.c_str(), L"wb")) {
            const unsigned char bom[2] = {0xFF, 0xFE};
            fwrite(bom, 1, 2, f);
            fwrite(kDefaultIni, sizeof(wchar_t), wcslen(kDefaultIni), f);
            fclose(f);
        }
    }

    Config c;
    c.clipSeconds = ReadInt(path, L"clip", L"seconds", 30, 5, 300);
    c.fps = ReadInt(path, L"clip", L"fps", 60, 10, 240);
    c.maxHeight = ReadInt(path, L"clip", L"max_height", 1080, 0, 4320);
    if (c.maxHeight != 0 && c.maxHeight < 240) c.maxHeight = 240;
    c.quality = ReadInt(path, L"clip", L"quality", 75, 10, 100);
    c.monitor = ReadInt(path, L"capture", L"monitor", 0, 0, 16);
    c.audio = ReadInt(path, L"capture", L"audio", 1, 0, 1) != 0;
    c.hdrWhiteNits = ReadInt(path, L"capture", L"hdr_white_nits", 0, 0, 1000);
    c.audioSeparate = Lower(Trim(ReadStr(path, L"audio", L"tracks", L"separate"))) != L"mixed";
    c.mic = ReadInt(path, L"audio", L"mic", 0, 0, 1) != 0;
    c.micDevice = Trim(ReadStr(path, L"audio", L"mic_device", L""));
    c.micVolume = ReadInt(path, L"audio", L"mic_volume", 100, 0, 200);
    c.voiceApps = ParseAppList(ReadStr(path, L"audio", L"voice_apps", L"discord.exe, discordptb.exe, discordcanary.exe"));
    c.gameApps = ParseAppList(ReadStr(path, L"audio", L"game_apps", L""));
    c.blacklist = ParseAppList(ReadStr(path, L"audio", L"blacklist", L""));
    c.encoder = Trim(ReadStr(path, L"encoder", L"codec", L"h264_nvenc"));
    if (c.encoder.empty()) c.encoder = L"h264_nvenc";
    c.folder = Expand(Trim(ReadStr(path, L"output", L"folder", L"%USERPROFILE%\\Videos\\Slopped Clips")));
    if (c.folder.empty()) c.folder = Expand(L"%USERPROFILE%\\Videos\\Slopped Clips");
    c.overlay = ReadInt(path, L"output", L"overlay", 1, 0, 1) != 0;
    c.toast = ReadInt(path, L"output", L"toast", 0, 0, 1) != 0;
    c.sound = ReadInt(path, L"output", L"sound", 1, 0, 1) != 0;
    c.soundFile = Expand(Trim(ReadStr(path, L"output", L"sound_file", L"")));

    std::wstring hk = Trim(ReadStr(path, L"hotkey", L"save", L"Alt+C"));
    UINT mods = 0, vk = 0;
    if (ParseHotkey(hk, mods, vk)) {
        c.hotkeyText = hk;
        c.hotkeyMods = mods;
        c.hotkeyVk = vk;
    } else {
        warning = L"Couldn't parse hotkey \"" + hk + L"\", using Alt+C.";
    }
    return c;
}

}  // namespace sc
