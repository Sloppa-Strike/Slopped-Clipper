#pragma once

#include "common.h"

namespace sc {

struct Config {
    // [clip]
    int clipSeconds = 30;   // length of the saved clip
    int fps = 60;           // capture/encode frame rate
    int maxHeight = 1080;   // downscale cap; 0 = native resolution
    int quality = 75;       // 10..100, mapped to NVENC constant-quality

    // [capture]
    int monitor = 0;        // 0 = primary, then DXGI enumeration order
    bool audio = true;      // desktop audio (WASAPI loopback of default output)
    int hdrWhiteNits = 0;   // HDR desktops: nits that map to SDR white. 0 = Windows "SDR content brightness"

    // [encoder]
    std::wstring encoder = L"h264_nvenc";

    // [output]
    std::wstring folder;    // expanded path
    bool overlay = true;    // small on-screen popup, hidden from capture, auto-closes
    bool toast = false;     // Windows notification (visible in recordings)
    bool sound = true;
    std::wstring soundFile; // .wav; empty = Windows "Asterisk" sound

    // [hotkey]
    std::wstring hotkeyText = L"Alt+C";
    UINT hotkeyMods = MOD_ALT;
    UINT hotkeyVk = 'C';
};

std::wstring ConfigPath();

// Loads the INI at `path`, writing a commented default file first if it does not exist.
// Invalid values are clamped; a bad hotkey string falls back to Alt+C and sets `warning`.
Config LoadConfig(const std::wstring& path, std::wstring& warning);

// Writes every setting back to the INI (comments in the file are preserved).
bool SaveConfig(const std::wstring& path, const Config& c);

bool ParseHotkey(const std::wstring& text, UINT& mods, UINT& vk);
std::wstring HotkeyToText(UINT mods, UINT vk);

// NVENC -cq value for a 10..100 quality percentage.
int QualityToCq(int quality);

}  // namespace sc
