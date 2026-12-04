# Slopped Clipper

A lightweight background clipper for Windows. It works like Discord Clips or ShadowPlay Instant Replay: it records your screen and desktop audio into memory, and pressing a hotkey saves the last *N* seconds as an MP4.

**No telemetry, no accounts, no network code.** The program never opens a socket. The FFmpeg DLLs contain network protocol support, but it's only used when you give FFmpeg a URL, and this program only ever passes local file paths. You can check this yourself: `src/` has no `http`, `socket`, `WinHttp` or `WinINet` anywhere.

## Status: prototype (v0.1)

- Captures the whole monitor with DXGI Desktop Duplication.
- Encodes on the GPU with NVENC (H.264, HEVC or AV1). Frames never leave the GPU.
- Records audio per app, on separate tracks: **1 Game · 2 Voice chat · 3 Desktop · 4 Microphone**. There's also a single-mixed-track option. Apps can be blacklisted, and the clipper's own sounds and Windows system sounds are never recorded.
- Keeps the buffer in RAM: roughly 100–150 MB for 30 s at 1080p60.
- Saves with a hotkey (default **Alt+C**) without re-encoding, so saving is instant.
- Has a settings window: double-click the tray icon, or right-click → Settings.
- After a save, it can show a small popup that closes itself after 2 s. The popup is hidden from capture, so it never shows up in clips.
- It can play a custom `.wav` (or the Windows default sound) when a clip is saved. The clipper's own audio is excluded from capture through process loopback, so the sound never ends up in your clips either.

Not done yet: window-only capture, cursor capture, AMD/Intel encoders, and an in-app clip trimmer.

## Use

1. Download `SloppedClipper-win64` from the latest [Actions](../../actions) run, or build it yourself (below).
2. Run `SloppedClipper.exe`. It goes to the tray and starts recording. Run `SloppedClipper.exe --settings` to open the settings window straight away.
3. Press **Alt+C** to save.
4. Clips go to `%USERPROFILE%\Videos\Slopped Clips` by default.

Settings are stored in `clipper.ini` next to the exe. Changing the length, FPS, resolution, quality, monitor, encoder or audio restarts the buffer. The other settings apply immediately and keep the buffer. If you edit the file by hand, use tray → Advanced → Reload clipper.ini.

| Setting | Default | Notes |
|---|---|---|
| `[clip] seconds` | 30 | 5–300 |
| `[clip] fps` | 60 | |
| `[clip] max_height` | 1080 | Downscaled on the GPU. 0 = native |
| `[clip] quality` | 75 | 10–100, mapped to NVENC constant quality (75 → `-cq 24`) |
| `[capture] monitor` | 0 | 0 = primary |
| `[capture] audio` | 1 | Desktop audio |
| `[capture] hdr_white_nits` | 0 | HDR monitors only. 0 = follow Windows' "SDR content brightness". Raise it if clips look too bright, lower it if too dark |
| `[audio] tracks` | separate | `separate` = Game / Voice chat / Desktop / Mic tracks. `mixed` = one track |
| `[audio] mic`, `mic_device`, `mic_volume` | 0, default, 100 | Volume is 0–200% |
| `[audio] voice_apps` | discord.exe, discordptb.exe, discordcanary.exe | Routed to the Voice chat track |
| `[audio] game_apps` | (empty) | Always the game. Otherwise the game is the last fullscreen app you focused |
| `[audio] blacklist` | (empty) | Never recorded. `steam.exe` also covers `steamwebhelper.exe` |
| `[encoder] codec` | h264_nvenc | `hevc_nvenc`, `av1_nvenc` (RTX 40+) |
| `[output] folder` | `%USERPROFILE%\Videos\Slopped Clips` | Environment variables are expanded |
| `[output] overlay` | 1 | Popup after saving; excluded from capture (Windows 10 2004+) |
| `[output] toast` | 0 | Windows notification; **does** appear in recordings |
| `[output] sound` / `sound_file` | 1 / empty | `.wav` file; empty = Windows Asterisk sound |
| `[hotkey] save` | Alt+C | For example `Ctrl+Shift+F9` or `Alt+PrintScreen` |

### Audio tracks

With `tracks=separate`, track 1 is the game. **Most players, browsers and Discord only play track 1**, so a clip you share straight from the folder will only have game audio. Editors (Premiere, Resolve, Shotcut, Vegas) show every track. Use `tracks=mixed` if you mostly share clips unedited.

- **Game:** the last app that held the foreground with a window covering its whole monitor (exclusive or borderless fullscreen). It stays the game until another fullscreen app takes focus, so alt-tabbing to Discord doesn't move it. For windowed games, add the exe to *Always a game*.
- **Voice chat:** Discord's voice and its notification pings come from the same process, so they always end up on the same track.
- **Launchers:** a launcher that started the game (e.g. `steam.exe`) isn't captured separately while the game runs, because capturing it would capture the game too. Its helper processes (`steamwebhelper.exe`) are still captured.
- **Microphone:** this is the raw device signal, with no noise suppression or push-to-talk. If you play on speakers, the mic also picks up the game.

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
per-app process loopback ──QPC timeline──► Game / Voice / Desktop / Mic mixers ──► AAC ×N ────┘     (trimmed on keyframes)
                                                                                                         │ hotkey
                                                                                                         ▼
                                                                                              remux to MP4 (no re-encode)
```

- On an HDR desktop, frames are duplicated as FP16 scRGB and tone-mapped on the GPU: scaled so Windows' SDR white becomes 1.0, highlights rolled off, then sRGB-encoded. Asking Windows for 8-bit instead clips everything above 80 nits, which is what made clips look blown out.
- The encode loop runs at a fixed rate and reuses the last desktop frame when nothing has changed. Timestamps come from QPC, so dropped frames don't cause drift.
- GOP is 1 s with no B-frames, so a clip starts at most 1 s before the requested length.
- Audio: every app with an audio session gets its own process-loopback stream (include mode, covering its process tree), and sessions are re-scanned every second. Each stream is placed on a shared 48 kHz timeline from WASAPI's QPC timestamps and summed into its track. A track is encoded once it's 300 ms old, so apps that start, stop or stall just leave silence and never drift. On Windows older than 10 2004 it falls back to one loopback of the default output device.

## License

No license has been chosen yet. The FFmpeg DLLs shipped next to the exe are LGPL 2.1 (see `FFMPEG-LICENSE.txt` in the package).
