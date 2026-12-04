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

    // [encoder]
    std::wstring encoder = L"h264_nvenc";

    // [output]
    std::wstring folder;    // expanded path
    bool notify = true;     // tray balloon after a clip is saved
    bool sound = true;

    // [hotkey]
    std::wstring hotkeyText = L"Alt+C";
    UINT hotkeyMods = MOD_ALT;
    UINT hotkeyVk = 'C';
};

std::wstring ConfigPath();

// Loads the INI at `path`, writing a commented default file first if it does not exist.
// Invalid values are clamped; a bad hotkey string falls back to Alt+C and sets `warning`.
Config LoadConfig(const std::wstring& path, std::wstring& warning);

bool ParseHotkey(const std::wstring& text, UINT& mods, UINT& vk);

// NVENC -cq value for a 10..100 quality percentage.
int QualityToCq(int quality);

}  // namespace sc
