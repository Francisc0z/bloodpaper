# BloodPaper

Ultra-low-RAM animated video wallpaper engine for **Windows 10/11**, written in **Blood** (`blood 0.0.26`) with a minimal C11 Win32 + Direct3D 11 + Media Foundation zero-copy bridge.

## Why BloodPaper uses a fraction of Wallpaper Engine's RAM

- **Zero Chromium / Zero WebView / Zero UI in background**: The daemon runs headless; all control happens via a tiny CLI over loopback JSON-line IPC (`127.0.0.1:47821`).
- **Zero-copy GPU streaming decode**: Uses Windows Media Foundation (`IMFMediaEngine` + `IMFDXGIDeviceManager`) with DXVA2/D3D11 hardware decode directly into a 2-buffer `DXGI_SWAP_EFFECT_FLIP_DISCARD` swapchain (`TransferVideoFrame`). Decoded frames **never** touch CPU RAM.
- **Zero-GC Blood core + zero-alloc hot path**: The auto-pause governor (`evaluate_monitor`) is verified at runtime with Blood's `@budget(max_heap_allocs: 0)` to allocate **0 bytes** per tick.
- **Aggressive RAM & VRAM trimming on pause**: When fullscreen/maximized apps, battery saver, or per-app rules pause playback, BloodPaper halts Media Foundation decode, calls `IDXGIDevice3::Trim()`, and trims the Win32 process working set (`SetProcessWorkingSetSize`).
- **Windows 10 & Windows 11 24H2+ `WorkerW` injection**: Spawns `WorkerW` via `Progman` (`0x052C`) behind desktop icons, with automatic fallback for Windows 11 24H2+ `RaisedDesktop` layouts.

## Project Structure

- `package.blood` — Blood manifest with Windows PE `VERSIONINFO` and `Ffi.{windows,linux}` C11 link rules.
- `csrc/bp_bridge.h` — Minimal C11 ABI contract between Blood and the OS layer.
- `csrc/win32_wallpaper.c` — Win32 `WorkerW` injection, D3D11 + DXGI 1.2 swapchain, Media Foundation hardware streaming, foreground/power queries, and working-set trimming.
- `csrc/stub_linux.c` — POSIX stub so `blood check`, `blood lint`, `blood test`, and `blood build` run cleanly on Linux hosts.
- `src/config.blood` — Declarative JSON config (`@derive(std.Json)`), refinement types (`FpsCap`, `VolumePct`), and defaults.
- `src/policy.blood` — Pure, zero-allocation auto-pause, per-monitor isolation, battery throttling, per-app rules, and Alt-Tab debounce hysteresis.
- `src/ipc.blood` — Loopback JSON-line IPC server/client.
- `src/ffi.blood` — Blood `extern service Win32Bridge` and swappable `service WallpaperBackend`.
- `src/daemon.blood` — Frame-paced headless daemon loop.
- `main.blood` — CLI entrypoint (`daemon`, `set`, `pause`, `resume`, `status`, `reload`, `stop`, `init-config`).
- `src/engine_tests.blood` — Unit tests, property tests (`std.Tape`), `@budget(max_heap_allocs: 0)` proof, and simulated daemon tests.

## Building on Windows 10/11

Requirements: Blood `0.0.26+`, Clang 16+, `lld-link`, MSVC C++ Build Tools, and Windows SDK (see Blood's Windows guide).

```powershell
# Generate default config
blood build bloodpaper.main --release -o bloodpaper.exe
.\bloodpaper.exe init-config

# Start the headless daemon (in background)
Start-Process .\bloodpaper.exe -ArgumentList "daemon --config bloodpaper.json" -WindowStyle Hidden

# Assign a looping hardware-decoded video to monitor 0 at 30 FPS (muted)
.\bloodpaper.exe set "C:\Wallpapers\loop.mp4" --monitor 0 --fps 30 --volume 0

# Inspect live RAM usage & monitor states
.\bloodpaper.exe status

# Pause / Resume / Stop
.\bloodpaper.exe pause
.\bloodpaper.exe resume
.\bloodpaper.exe stop
```

## Verifying & Testing

```sh
blood check
blood test
blood lint
blood build bloodpaper.main --release -o ./bloodpaper
```
