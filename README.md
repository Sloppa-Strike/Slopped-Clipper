# Slopped Clipper

A lightweight background clipper for Windows. It works like Discord Clips or ShadowPlay Instant Replay: it records your screen and desktop audio into memory, and pressing a hotkey saves the last *N* seconds as an MP4.

**No telemetry, no accounts, no network code.** The program never opens a socket. The FFmpeg DLLs contain network protocol support, but it's only used when you give FFmpeg a URL, and this program only ever passes local file paths. You can check this yourself: `src/` has no `http`, `socket`, `WinHttp` or `WinINet` anywhere.

## Status: prototype (v0.1)

- Captures the whole monitor with DXGI Desktop Duplication.
- Encodes on the GPU with NVENC (H.264, HEVC or AV1). Frames never leave the GPU.
- Records desktop audio (WASAPI loopback of the default output) as AAC.
- Keeps the buffer in RAM: roughly 100–150 MB for 30 s at 1080p60.
- Saves with a hotkey (default **Alt+C**) without re-encoding, so saving is instant.
- Runs from the tray icon: save, open the clips folder, edit or reload settings, open the log.

Not done yet: microphone, window-only capture, cursor capture, AMD/Intel encoders, and an in-app clip trimmer.

## Use

1. Download `SloppedClipper-win64` from the latest [Actions](../../actions) run, or build it yourself (below).
2. Run `SloppedClipper.exe`. It goes to the tray and starts recording.
3. Press **Alt+C** to save. A notification pops up, and clicking it shows the file in Explorer.
4. Clips go to `%USERPROFILE%\Videos\Slopped Clips` by default.

Settings are in `clipper.ini`, which is created next to the exe on first run. After editing it, choose **Reload settings** in the tray menu.

| Setting | Default | Notes |
|---|---|---|
| `[clip] seconds` | 30 | 5–300 |
| `[clip] fps` | 60 | |
| `[clip] max_height` | 1080 | Downscaled on the GPU. 0 = native |
| `[clip] quality` | 75 | 10–100, mapped to NVENC constant quality (75 → `-cq 24`) |
| `[capture] monitor` | 0 | 0 = primary |
| `[capture] audio` | 1 | Desktop audio |
| `[encoder] codec` | h264_nvenc | `hevc_nvenc`, `av1_nvenc` (RTX 40+) |
| `[output] folder` | `%USERPROFILE%\Videos\Slopped Clips` | Environment variables are expanded |
| `[output] notify` / `sound` | 1 / 1 | |
| `[hotkey] save` | Alt+C | For example `Ctrl+Shift+F9` or `Alt+PrintScreen` |

### Games and fullscreen

Desktop Duplication captures what the compositor shows. **Borderless or windowed fullscreen always works.** True exclusive fullscreen usually works on Windows 10/11 because of fullscreen optimizations. If a game records black, switch it to borderless.

If something goes wrong, check `clipper.log` next to the exe.

## Build

Requires Visual Studio 2022 (Desktop C++) and CMake 3.21+.

```
cmake -S . -B build -A x64
cmake --build build --config Release
```

CMake downloads a prebuilt LGPL FFmpeg 8.1 (shared) from BtbN/FFmpeg-Builds. To use your own, pass `-DFFMPEG_ROOT=C:\path\to\ffmpeg`. MinGW-w64 also builds it, including cross-compiling from Linux.

`tests/run_linux.sh` runs the clip writer against synthetic streams on Linux. It checks keyframe-aligned cutting and A/V sync. CI runs it together with the Windows build.

## How it works

```
Desktop Duplication ──copy──► BGRA texture ──D3D11 VideoProcessor (scale + RGB→NV12)──► NVENC ─┐
                                                                                              ├─► RAM ring of encoded packets
WASAPI loopback (+ silent keep-alive stream) ──swresample──► AAC ─────────────────────────────┘     (trimmed on keyframes)
                                                                                                         │ hotkey
                                                                                                         ▼
                                                                                              remux to MP4 (no re-encode)
```

- The encode loop runs at a fixed rate and reuses the last desktop frame when nothing has changed. Timestamps come from QPC, so dropped frames don't cause drift.
- GOP is 1 s with no B-frames, so a clip starts at most 1 s before the requested length.
- Audio timestamps come from WASAPI's QPC stamps. Gaps (device switch, driver hiccup) are filled with silence, and clock drift is re-anchored, so audio stays in sync over long sessions.

## License

No license has been chosen yet. The FFmpeg DLLs shipped next to the exe are LGPL 2.1 (see `FFMPEG-LICENSE.txt` in the package).
