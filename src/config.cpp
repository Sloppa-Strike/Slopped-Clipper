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
    L"\r\n"
    L"[encoder]\r\n"
    L"; h264_nvenc, hevc_nvenc or av1_nvenc (av1 needs an RTX 40 series or newer).\r\n"
    L"codec=h264_nvenc\r\n"
    L"\r\n"
    L"[output]\r\n"
    L"folder=%USERPROFILE%\\Videos\\Slopped Clips\r\n"
    L"; Tray notification after a clip is saved.\r\n"
    L"notify=1\r\n"
    L"sound=1\r\n"
    L"\r\n"
    L"[hotkey]\r\n"
    L"; Modifiers: Ctrl, Alt, Shift, Win. Keys: A-Z, 0-9, F1-F24, PrintScreen, Insert, Home,\r\n"
    L"; End, PageUp, PageDown, Pause, ScrollLock, Num0-Num9.\r\n"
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
        } else if (p == L"printscreen" || p == L"prtsc") {
            vk = VK_SNAPSHOT;
        } else if (p == L"insert") {
            vk = VK_INSERT;
        } else if (p == L"home") {
            vk = VK_HOME;
        } else if (p == L"end") {
            vk = VK_END;
        } else if (p == L"pageup") {
            vk = VK_PRIOR;
        } else if (p == L"pagedown") {
            vk = VK_NEXT;
        } else if (p == L"pause") {
            vk = VK_PAUSE;
        } else if (p == L"scrolllock") {
            vk = VK_SCROLL;
        } else {
            return false;
        }
    }
    return vk != 0;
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
    c.encoder = Trim(ReadStr(path, L"encoder", L"codec", L"h264_nvenc"));
    if (c.encoder.empty()) c.encoder = L"h264_nvenc";
    c.folder = Expand(Trim(ReadStr(path, L"output", L"folder", L"%USERPROFILE%\\Videos\\Slopped Clips")));
    if (c.folder.empty()) c.folder = Expand(L"%USERPROFILE%\\Videos\\Slopped Clips");
    c.notify = ReadInt(path, L"output", L"notify", 1, 0, 1) != 0;
    c.sound = ReadInt(path, L"output", L"sound", 1, 0, 1) != 0;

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
