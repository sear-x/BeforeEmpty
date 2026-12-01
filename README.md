# BeforeEmpty

A tiny Windows 11 tray app that shows the battery of your wireless peripherals (earbuds with left / right / case, headphones, mice, keyboards, controllers) so you see it **before it's empty**.

<p>
  <img src="docs/dark.png" alt="BeforeEmpty flyout, dark theme" width="360">
  <img src="docs/light.png" alt="BeforeEmpty flyout, light theme" width="360">
</p>

- Native Win32 + Direct2D, one ~520 KB `.exe`, no installer, no runtime, no admin rights, no network, no telemetry.
- **Zero work while idle** by default: nothing is polled. Devices are read only when you open the panel (or press Refresh; re-opening within 3 seconds reuses the readings just taken). Measured: ~4 MB private memory before the first open, ~10 MB after, 0 CPU while idle.
- **Optional low battery notifications** (off by default, see below): one Windows notification per device when it runs low, at a measured cost of 0 CPU between checks.
- Looks like it shipped with Windows 11: Quick Settings–style panel, follows light / dark mode, your accent colour, transparency, high contrast and per-monitor DPI.
- Honest readings: a full accent-coloured meter was read just now; a thinner grey meter shows a remembered value with *"Last read 2:05 PM"* (times follow your Windows clock format). Old values are never shown as current.
- Accessible: full keyboard navigation, focus rings, every row is announced by Narrator as a sentence, Narrator hears when a refresh finishes, and the panel follows Windows **Text size**. Long device lists scroll instead of running off the screen.

## Download

Grab `BeforeEmpty.exe` from the [latest release](../../releases/latest) and run it. The battery icon appears in the notification area (drag it out of the overflow `^` if you want it always visible).

The exe is not code-signed, so SmartScreen may warn on first run (**More info → Run anyway**). You can build it yourself instead (below).

**Start with Windows (optional):** open the panel, select the **gear** button and turn on **Start with Windows**.

## What it can read

| Device | How | Notes |
|---|---|---|
| Any paired Bluetooth device that reports its battery to Windows (mice, keyboards, headphones, controllers…) | Windows device properties (same source as *Settings › Bluetooth & devices*) | automatic |
| Bluetooth LE devices with the standard Battery Service | GATT read of Battery Level (0x2A19), uncached | read-only; skipped for HID-over-GATT mice/keyboards Windows already reports |
| True-wireless earbuds: **Left / Right** | two Battery Services labelled left/right (GATT Presentation Format 0x010D / 0x010E) | e.g. Qualcomm-based earbuds |
| Earbuds **case** (and L/R) | Google Fast Pair battery data in BLE advertisements | passive listening, only while the panel is open, paired devices only |
| USB / 2.4 GHz receivers that publish the standard **HID Battery Strength** value | standard HID *Get Report* (Generic Device Controls 0x06 / 0x20) | read-only, once per open |
| ATK 2.4 GHz receivers (mouse `373B:10F0`, keyboard V75X `320F:5088`) | built-in vendor profile: one fixed read request each (the mouse's is re-sent up to 3 times if unanswered) | see `src/main.cpp` (`MouseWork`, `KbWork`) |

Receivers that use a proprietary protocol and don't publish the standard battery value (for example Logitech Unifying/Bolt, Razer) are not supported yet. Contributions of other **read-only** vendor profiles are welcome.

Bluetooth devices not connected for more than 7 days are hidden, and so are Bluetooth devices that never reported a battery level. A plugged-in receiver whose device is asleep is shown with its last reading (or "Asleep") and a hint such as "move it".

## Safety

BeforeEmpty never writes settings to a device. The only things it ever sends are read requests: GATT reads, standard HID *Get Report* for the battery value, and the two fixed ATK read frames. Nothing leaves your PC. The last readings are cached in `%LOCALAPPDATA%\BeforeEmpty\state.txt` so the panel can show "last read" values; your choices live in `settings.txt` beside it. **Start with Windows** adds a `BeforeEmpty` value under `HKCU\Software\Microsoft\Windows\CurrentVersion\Run` (and removes it, or a Startup-folder shortcut to the app, when turned off). Nothing else on your PC is changed.

## Low battery notifications (optional)

Open the panel, select the **gear** button and turn on **Low battery notifications**. While it is on, BeforeEmpty:

- listens for the battery level Windows already keeps for paired Bluetooth devices (event-driven: no polling, no Bluetooth traffic of its own);
- every 20 minutes, and only if you used the PC in that time, sends the same single read request to plugged-in receivers as opening the panel does (an asleep device simply doesn't answer, so it is not woken);
- shows one notification per device when it drops to the **Low battery level** (10 / 15 / 20 / 30 %, default 20 %), and not again until it has been charged.

Measured on a Lenovo LOQ laptop: 0 ms CPU between checks, ~12–15 ms CPU per receiver check, ~7.5 MB private memory. Earbud cases report their battery only while the case is open, so a case warning comes from the last time the panel saw it.

## Use

- **Click** the tray icon (or select it and press **Enter**) to open the panel; click outside or press **Esc** to close.
- In the panel: **Tab / arrow keys** move focus, **Enter** activates, **F5** refreshes.
- **Settings:** the gear button in the panel's footer opens the Settings page: **Low battery notifications** and **Start with Windows** switches, and the **Low battery level** (10 / 15 / 20 / 30 %). Changes apply immediately; **Back** or **Esc** returns to your devices.
- Right-click the tray icon for **Refresh** and **Exit**.
- Hovering the tray icon shows only the app name, plus a line for any device that's low (earbud cases included); the tray icon also gets a small red dot while something is low.
- The footer says how many devices were actually read just now ("Updated 2 of 3 just now"); the others show their last reading in grey, with when it was taken.

## Build

Requires an [llvm-mingw](https://github.com/mstorsjo/llvm-mingw) clang whose sysroot includes the C++/WinRT headers. The toolchain bundled with [Windhawk](https://windhawk.net) works out of the box.

```powershell
.\build.ps1                       # finds Windhawk's clang++ or clang++ on PATH
.\build.ps1 -Clang C:\llvm-mingw\bin\clang++.exe
```

Developer switches: `--debug` (log to `%LOCALAPPDATA%\BeforeEmpty\debug.log`), `--open` / `--close` / `--exit` / `--refresh` / `--bg-read` (sent to the running instance), `--shot <png>`, `--force-light`, `--force-alpha`, `--text-scale <1–2.25>`, `--offline`, `--fixture` / `--fixture-many` / `--fixture-bt-off` / `--fixture-empty` (synthetic devices, no device I/O).

## Uninstall

In the panel's Settings page (gear), turn off **Start with Windows**; then right-click the tray icon → **Exit**. Delete `BeforeEmpty.exe` and `%LOCALAPPDATA%\BeforeEmpty` (readings cache and settings).

## License

MIT, see [LICENSE](LICENSE). Icons from [Lucide](https://lucide.dev) (ISC), see [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).
