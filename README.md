# BeforeEmpty

A native Windows 11 tray utility that reads battery levels across Bluetooth peripherals, true-wireless earbuds (left, right, and case), and 2.4 GHz receivers on demand—with zero background polling by default.

<p>
  <img src="docs/dark.png" alt="BeforeEmpty flyout panel in dark theme" width="360">
  <img src="docs/light.png" alt="BeforeEmpty flyout panel in light theme" width="360">
</p>

## Overview

| Attribute | Detail |
|---|---|
| Implementation | Single C++ Win32 + Direct2D binary (`src/main.cpp`, ~2,015 lines) |
| Binary Size | ~520 KB self-contained `.exe` (no installer, runtime, admin rights, or telemetry) |
| Idle Footprint | 0% CPU while idle; ~4 MB private memory before first open, ~10 MB after |
| Theme Integration | Windows 11 light/dark mode, accent colour, transparency, high contrast, Text size, and per-monitor DPI |
| Accessibility | Full keyboard navigation, focus rings, and Narrator row/refresh announcements |
| Freshness Indicator | Full accent-coloured bar for current readings; thinner grey bar with timestamp (e.g. `Last read 2:05 PM`) for cached values |

Readings are taken only when the flyout opens or refreshes (re-opening within 3 seconds reuses the latest snapshot). Cached readings are stored so stale data is never presented as live.

## Download and Quick Start

1. Download `BeforeEmpty.exe` from the [latest release](../../releases/latest) and run it directly.
2. The battery icon appears in the Windows 11 notification area (drag it out of the overflow `^` menu if you want it pinned).
3. Because the binary is not code-signed, Windows SmartScreen may prompt on first launch; choose **More info > Run anyway**, or build from source below.
4. Optional: open the **gear** icon inside the panel and enable **Start with Windows**.

## Supported Devices and Protocols

| Device Category | Read Mechanism | Notes |
|---|---|---|
| Paired Bluetooth peripherals (mice, keyboards, headphones, controllers) | Windows device properties (same source as *Settings > Bluetooth & devices*) | Automatic for any paired device that reports battery |
| Bluetooth LE devices with standard Battery Service | Uncached GATT read of Battery Level (`0x2A19`) | Read-only; skips HID-over-GATT devices already reported by Windows |
| True-wireless earbuds (Left / Right) | Dual GATT Battery Services tagged via Presentation Format (`0x010D` / `0x010E`) | Supports split L/R reporting (e.g. Qualcomm-based earbuds) |
| Earbuds charging case (and L/R) | Passive Google Fast Pair BLE advertisement scanning | Scanned only while panel is open, for paired devices only |
| Standard USB / 2.4 GHz wireless receivers | HID *Get Report* for Generic Device Controls / Battery Strength (`0x06` / `0x20`) | Read-only, once per panel open |
| ATK 2.4 GHz receivers (mouse `373B:10F0`, V75X keyboard `320F:5088`) | Built-in read-only vendor profiles (`MouseWork`, `KbWork` in `src/main.cpp`) | Mouse query retries up to 3 times if unanswered. The mouse reports no charging state and keeps reporting its last level while on charge; the new level appears after unplugging |

Receivers using proprietary protocols that omit standard HID Battery Strength (such as Logitech Unifying/Bolt or Razer receivers) are not supported. Read-only vendor profile contributions are welcome.

Bluetooth devices disconnected for more than 7 days or that have never reported a battery level are hidden. Plugged-in receivers whose peripheral is asleep show their last remembered value (or `Asleep` with a hint).

## Read-Only Safety and Storage

BeforeEmpty never writes configuration or firmware state to any peripheral. Outbound device traffic is limited strictly to read requests: GATT reads, standard HID *Get Report* queries, and the two fixed ATK read frames. No network connections are made.

- **Cache and Settings:** `%LOCALAPPDATA%\BeforeEmpty\state.txt` and `settings.txt`
- **Startup Entry (when enabled):** `HKCU\Software\Microsoft\Windows\CurrentVersion\Run` (`BeforeEmpty`)

## Optional Low Battery Notifications

Low battery alerts are disabled by default. Turning on **Low battery notifications** in the panel Settings page:

- Subscribes to Windows' event-driven Bluetooth battery property updates (zero extra Bluetooth traffic or idle polling).
- Checks plugged-in 2.4 GHz receivers once every 20 minutes, only when the PC has had recent user input, using the same single read request as opening the panel so sleeping devices stay asleep.
- Fires one Windows toast notification per device (including cached earbud cases) when battery drops to the configured **Low battery level** (`10%`, `15%`, `20%` default, or `30%`), and does not re-notify until recharged.
- Measured overhead with notifications enabled: 0 ms CPU between checks, ~12-15 ms CPU per receiver check, ~7.5 MB private memory.

## Controls

- **Open / Close:** Click the tray icon (or focus and press `Enter`); click outside or press `Esc` to dismiss.
- **Keyboard Navigation:** `Tab` and arrow keys move focus, `Enter` activates controls, `F5` or the Refresh button reads every device again (even while the first read is still running).
- **Settings View:** Select the footer gear button to toggle **Low battery notifications**, **Start with Windows**, and **Low battery level** (`Back` or `Esc` returns to devices).
- **Tray Context Menu:** Right-click the tray icon for **Refresh** and **Exit**. Hover tooltip lists the app name plus any low device (with a small red badge on the tray icon while low).

## Build from Source

Requires an [llvm-mingw](https://github.com/mstorsjo/llvm-mingw) `clang++` toolchain whose sysroot includes C++/WinRT headers (the toolchain bundled with [Windhawk](https://windhawk.net) works out of the box).

```powershell
.\build.ps1                                 # Auto-detects Windhawk's clang++ or PATH clang++
.\build.ps1 -Clang C:\llvm-mingw\bin\clang++.exe
```

Builds output to `bin\BeforeEmpty.exe` with embedded resources (`src\version.res`, generated via `tools\make_version_res.py`).

### Developer CLI Flags

| Flag | Behaviour |
|---|---|
| `--debug` | Write diagnostics to `%LOCALAPPDATA%\BeforeEmpty\debug.log` |
| `--open`, `--close`, `--exit`, `--refresh`, `--bg-read` | Send control command to the running instance |
| `--shot <path.png>` | Capture rendered flyout screenshot |
| `--force-light`, `--force-alpha`, `--text-scale <1-2.25>` | Override theme, transparency, or Windows text scale |
| `--offline`, `--fixture`, `--fixture-many`, `--fixture-bt-off`, `--fixture-empty` | Render deterministic synthetic device lists with zero hardware I/O |

## Uninstall

1. Disable **Start with Windows** in the Settings page.
2. Right-click the tray icon and select **Exit**.
3. Delete `BeforeEmpty.exe` and `%LOCALAPPDATA%\BeforeEmpty`.

## License

Code is licensed under the [MIT License](LICENSE). UI icons are from [Lucide](https://lucide.dev) (ISC License); see [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).
