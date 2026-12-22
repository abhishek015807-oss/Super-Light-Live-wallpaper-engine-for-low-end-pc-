# LE LIVE

[![Build](https://github.com/abhishek015807-oss/Super-Light-Live-wallpaper-engine-for-low-end-pc-/actions/workflows/build.yml/badge.svg)](https://github.com/abhishek015807-oss/Super-Light-Live-wallpaper-engine-for-low-end-pc-/actions/workflows/build.yml)
[![Release](https://img.shields.io/github/v/release/abhishek015807-oss/Super-Light-Live-wallpaper-engine-for-low-end-pc-?style=flat-square&color=00b8d4)](https://github.com/abhishek015807-oss/Super-Light-Live-wallpaper-engine-for-low-end-pc-/releases/latest)
[![Platform](https://img.shields.io/badge/platform-Windows%2010%2F11%20x64-3b82f6?style=flat-square)](https://github.com/abhishek015807-oss/Super-Light-Live-wallpaper-engine-for-low-end-pc-/releases/latest)
[![Size](https://img.shields.io/badge/binary-320%20KB-22c55e?style=flat-square)](https://github.com/abhishek015807-oss/Super-Light-Live-wallpaper-engine-for-low-end-pc-/releases/latest)
[![License](https://img.shields.io/badge/license-MIT-a855f7?style=flat-square)](LICENSE)

```text
 ██╗     ███████╗    ██╗     ██╗██╗   ██╗███████╗
 ██║     ██╔════╝    ██║     ██║██║   ██║██╔════╝
 ██║     █████╗      ██║     ██║██║   ██║█████╗
 ██║     ██╔══╝      ██║     ██║╚██╗ ██╔╝██╔══╝
 ███████╗███████╗    ███████╗██║ ╚████╔╝ ███████╗
 ╚══════╝╚══════╝    ╚══════╝╚═╝  ╚═══╝  ╚══════╝
   ULTRA-LIGHT LIVE WALLPAPER ENGINE  |  D3D11 + HW DECODE  |  v1.0
```

An ultra-lightweight live wallpaper engine for **Windows 10 & Windows 11 (64-bit)** built in pure C++ with Win32, Direct3D 11, Media Foundation, and WIC.

**[Download `lelive.exe` (Latest Release)](https://github.com/abhishek015807-oss/Super-Light-Live-wallpaper-engine-for-low-end-pc-/releases/latest)**

- **Single ~320 KB standalone `.exe`** — zero installer, zero external DLLs, zero VCRedist, zero Electron/WebView2/Chromium, zero bundled ffmpeg.
- **Built for weaker PCs** — hardware-accelerated decoding via DXGI/D3D11, event-driven auto-pause (fullscreen, maximized windows, battery/saver, lock screen, RDP, low free RAM), and automatic working-set trimming.
- **Windows 10 & Windows 11 24H2+ ready** — supports both classic sibling `WorkerW` layouts and modern `Progman` child layouts, plus automatic Explorer restart recovery.
- **Three ways to use it** — arrow-key interactive terminal UI (just double-click `lelive.exe`), drag & drop a video/image onto `lelive.exe`, or scriptable CLI commands.
- **Built-in hardware video optimizer** — converts heavy 4K/60fps wallpapers into crisp, tiny, monitor-matched H.264 MP4s using native Windows Media Foundation (no ffmpeg required).

---

## Real Measurements (Intel Core i3-1005G1, 2C/4T, 3.8 GB RAM, Windows 11 Build 26300)

### Playback Footprint

| Wallpaper | CPU | Working Set RAM | FPS |
|---|---:|---:|---:|
| Static PNG (`320x180`) | **0.00%** | **0.6–0.7 MB** | static (no timer) |
| Animated GIF (`160x90`) | **0.20%** | **5.8–6.0 MB** | ~8 FPS (file delay) |
| Built-in `test:gradient` (`1920x1080`) | **0.39%** | **2.5 MB** | 30 cap |
| Optimized H.264 MP4 (`1920x1080 @ 30fps`) | **1.37%** | **60.5 MB** | 30.0 / 30 |
| Original 4K60 MP4 (`3840x2160 @ 60fps`) | 4.10% | 203.1 MB | 34.0 / 30 |
| **Paused** (manual or auto-paused) | **0.00%** | **0.2–0.7 MB** | — |

*(Note: driver-side private commit during video decode is higher than working set and depends on the GPU driver and resolution.)*

### Built-In Optimizer (`--profile perfect`, Intel QuickSync HW Encode)

| Clip | Original | Optimized | Reduction |
|---|---|---|---:|
| 16.1s 4K60 (`40.2 Mbps`) | 77.34 MB | **11.29 MB** (`1920x1080 @ 30fps`, 6.2 Mbps) | **85% smaller** |
| 28.0s 4K60 (`28.6 Mbps`) | 95.35 MB | **20.64 MB** (`1920x1080 @ 30fps`, 6.2 Mbps) | **78% smaller** |

---

## Supported Formats

- **Video:** `.mp4`, `.m4v`, `.mov`, `.wmv` (and `.mkv` / `.webm` where OS Media Foundation decoders are installed) — H.264 recommended for widest hardware support.
- **Images:** `.gif` (animated), `.png`, `.jpg`, `.jpeg`, `.bmp`, `.webp` (animated where OS WIC codec supports it), `.tif`, `.tiff`.
- **Built-in test:** `test:gradient` (no media file required).

---

## Quick Start

1. Download `lelive.exe` from the **Releases** page (or build it below).
2. **Double-click `lelive.exe`** to open the arrow-key menu:
   - `Up / Down` (or `W/S`, `J/K`, `Home/End`) to move
   - `Enter / Space` to select
   - `Esc / Q` to go back or exit (active wallpaper stays running in the background)
   - Number keys `1`–`9` / `0` also jump directly
3. Or **drag & drop** any video/GIF/image straight onto `lelive.exe`.
4. Minimize maximized windows to see your live wallpaper behind desktop icons (auto-pause on maximized windows is **on** by default).

---

## CLI Reference

```powershell
# Inspect OS build, desktop layout, GPU, monitors, RAM & decoders
lelive doctor

# Set a live wallpaper
lelive set "C:\path\to\wallpaper.mp4" --fps 30 --fit cover

# Extra-light tuning for older PCs
lelive set "C:\path\to\wallpaper.mp4" --fps 24 --scale 0.75 --pause-battery on --min-ram-mb 400

# Optimize a heavy 4K/60fps clip into a crisp, lightweight H.264 MP4 and apply it
lelive optimize "C:\path\to\4k_wallpaper.mp4" --profile perfect --apply
# Profiles: perfect (<=1080p, 30fps), ultra (<=1080p, 60fps), lite (<=720p, 24fps)

# Presets
lelive add mywall "C:\path\to\wallpaper.mp4"
lelive use mywall
lelive list
lelive rm mywall

# Control
lelive pause
lelive resume
lelive status
lelive autostart on    # or off (HKCU\...\Run, no Windows service)
lelive stop            # exits daemon & restores normal desktop wallpaper
```

### Flags for `set`
| Flag | Default | Description |
|---|---|---|
| `--fps <1..120>` | `30` | Frame rate cap |
| `--scale <0.25..1.0\|25..100>` | `100` | Backbuffer resolution scale |
| `--fit <cover\|contain\|stretch>` | `cover` | Aspect ratio mode |
| `--volume <0..100>` / `--mute` | `0` (muted) | Audio volume |
| `--monitor <all\|0\|1\|...>` | `0` | Target monitor (`all` shares one decoder) |
| `--pause-fullscreen <on\|off>` | `on` | Pause on fullscreen apps/games |
| `--pause-maximized <on\|off>` | `on` | Pause when maximized windows cover the monitor |
| `--pause-battery <on\|off>` | `on` | Pause on battery / Battery Saver |
| `--min-ram-mb <N>` | `0` (off) | Pause when system free RAM drops below `N` MB |
| `--debug` | off | Write log to `%APPDATA%\lelive\lelive.log` |

Config, presets, and default optimized outputs are stored in `%APPDATA%\lelive\`.

---

## Build from Source

Requires **LLVM-MinGW (UCRT)** (no Visual Studio needed):

```powershell
winget install MartinStorsjo.LLVM-MinGW.UCRT
.\build.ps1
# Output: .\build\lelive.exe
```

If LLVM-MinGW is in a custom folder:
```powershell
.\build.ps1 -ToolchainRoot "D:\path\to\llvm-mingw"
```

---

## Project Layout

```text
├── .github/workflows/build.yml   # GitHub Actions Windows x64 build
├── build.ps1                     # Single-command LLVM-MinGW build
├── LICENSE                       # MIT License
├── README.md
└── src/
    ├── main.cpp                  # CLI parser, arrow-key TUI, daemon loop, IPC dispatch
    ├── desktop.h / desktop.cpp   # Win10 & Win11 24H2+ Progman/WorkerW host & recovery
    ├── renderer.h / renderer.cpp # D3D11 flip swapchain, Media Foundation video & WIC GIF/image
    ├── optimizer.h / optimizer.cpp # Native Media Foundation video transcoder (HW/SW)
    ├── watcher.h / watcher.cpp   # Fullscreen, maximized, lock, RDP, battery & RAM pause
    ├── ipc.h / ipc.cpp           # Local session-scoped Named Pipe IPC (no open ports)
    ├── config.h / config.cpp     # Plain INI config, presets & HKCU autostart
    └── log.h / log.cpp           # Optional --debug file logger
```

---

## Notes

- **SmartScreen:** Because release builds are unsigned, Windows may display *"Windows protected your PC"* — choose **More info → Run anyway**, or build from source with `build.ps1`.
- **Windows "N" editions:** Require the Microsoft Media Feature Pack for video playback.
- **Autostart:** Put `lelive.exe` in a permanent folder before enabling Autostart.

---

## License

[MIT](LICENSE)
