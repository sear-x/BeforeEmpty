// BeforeEmpty - Windows 11 tray flyout that shows peripheral batteries before they run empty (C++/WinRT + Win32 + Direct2D + UIA).
// READ-ONLY toward devices:
//  - Windows.Devices.Enumeration property reads (paired Bluetooth devices, battery + last-connected properties)
//  - Earbuds: GATT Battery Service READS (uncached), passive Fast Pair advertisement watcher (only while the flyout is open)
//  - ATK 2.4 GHz receivers: only the two verified read frames (see MouseWork / KbWork), once per open
// No writes to devices beyond those read frames, no CCCD subscriptions, no pairing, no network.
// Default mode does no work while idle. Opt-in "Low battery notifications" adds exactly two things (see Monitoring):
// a Windows device-property watcher (event-driven, no polling) and one receiver read every 20 minutes while the PC is in use.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <commctrl.h>
#include <uxtheme.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <winioctl.h>
#include <hidclass.h>
#include <uiautomation.h>
#include <d2d1.h>
#include <dwrite.h>
#include <algorithm>
using std::min; using std::max;
#include <gdiplus.h>
#include <string>
#include <vector>
#include <map>
#include <mutex>
#include <atomic>
#include <thread>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <functional>
#include <array>
#include <cmath>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Devices.Enumeration.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Bluetooth.Advertisement.h>
#include <winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h>
#include <winrt/Windows.Devices.Radios.h>
#include <shlobj.h>
#include <shobjidl.h>

namespace G = Gdiplus;
namespace wf = winrt::Windows::Foundation;
namespace ws = winrt::Windows::Storage::Streams;
namespace wde = winrt::Windows::Devices::Enumeration;
namespace wbt = winrt::Windows::Devices::Bluetooth;
namespace wadv = winrt::Windows::Devices::Bluetooth::Advertisement;
namespace wgatt = winrt::Windows::Devices::Bluetooth::GenericAttributeProfile;

// ================================================================ constants
enum { WM_TRAY = WM_APP + 1, WM_RESULT = WM_APP + 2 };
enum { IDM_REFRESH = 101, IDM_EXIT = 102, IDM_WATCH = 103, IDM_STARTUP = 104, IDM_LOW0 = 110, TRAY_UID = 1, TIMER_ANIM = 1, TIMER_WATCH = 2 };
static const int kLowChoices[] = {10, 15, 20, 30};
static const wchar_t* kMsgClass = L"BeforeEmptyTrayMsg";
static const wchar_t* kFlyClass = L"BeforeEmptyFlyout";
static const wchar_t* kVersion = L"1.1.2";
static const float kBaseW = 360.f;             // flyout width (DIP) at 100 % text size, same as Quick Settings
static const float kPad = 16.f;                // horizontal padding
static const int64_t kWeek = 7 * 24 * 3600;
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif
#define DWMWA_BORDER_COLOR_ 34
#define DWMWA_SYSTEMBACKDROP_TYPE_ 38
#define DWMWA_USE_IMMERSIVE_DARK_MODE_ 20
// Segoe Fluent Icons
#define GL_DEVICES   L""
#define GL_MOUSE     L""
#define GL_KEYBOARD  L""
#define GL_HEADPHONE L""
#define GL_BLUETOOTH L""
#define GL_REFRESH   L""
#define GL_SETTINGS  L""
#define GL_BACK      L"\uE72B"
#define GL_BOLT      L""
#define GL_TRAY      GL_HEADPHONE   // crispest Fluent glyph at 16 px (the "devices" glyph E772 is mush at 16 px)

// ================================================================ model
// src > 0 means "read during the current flyout open" (fresh); 0 = remembered from earlier.
struct Val { int pct = -1; bool chg = false; int64_t ts = 0; int64_t chgTs = 0; int src = 0; };
enum Kind { K_EARBUDS, K_HEADPHONES, K_MOUSE, K_KEYBOARD, K_GAMEPAD, K_SPEAKER, K_PHONE, K_WATCH, K_OTHER };
enum Source { S_BT, S_HID, S_ATK };            // Bluetooth (Windows + GATT + Fast Pair), standard HID battery, ATK vendor profile
enum RxState { RX_IDLE, RX_READING, RX_OK, RX_ASLEEP, RX_NORX, RX_FAIL };
enum { SLOT_BAT, SLOT_L, SLOT_R, SLOT_C, SLOT_N };
struct Dev {
    std::wstring key, name; Kind kind = K_OTHER; int src = S_BT;
    bool connected = false, parts = false;     // parts: Left / Right / Case values (true wireless earbuds)
    int64_t lastConn = 0; Val v[SLOT_N]; int state = RX_IDLE;
    std::wstring wake;                         // receivers: what wakes the device ("move it", "press a key")
};
struct Snap {
    std::vector<Dev> devs; bool enumDone = false, gattBusy = false, btOff = false;
    int64_t updated = 0; bool pending = false;
    std::vector<std::wstring> notified;                          // monitoring: devices already warned about in this discharge
    std::vector<std::pair<winrt::guid, std::wstring>> btContainers;   // paired Bluetooth container -> device key (from the last enumeration)
};
static std::mutex g_mx;
static Snap g_m;                       // guarded by g_mx
static std::atomic<bool> g_open{false};
static std::atomic<bool> g_bg{false};  // monitoring: a background receiver read is running (flyout closed)
static bool Reading() { return g_open.load() || g_bg.load(); }
struct Settings { bool watch = false; int low = 20; bool tipShown = false; };
static Settings g_set;                 // UI thread only
static float g_ts = 1.f, g_tsForced = 0.f;   // Windows "Text size" (Accessibility) factor, 1..2.25; dev override
static UINT g_watchMs = 20 * 60 * 1000;      // monitoring: receiver read interval
static Dev* FindDevLocked(const std::wstring& key) { for (auto& d : g_m.devs) if (d.key == key) return &d; return nullptr; }
static Dev& UpsertLocked(const std::wstring& key) { if (Dev* d = FindDevLocked(key)) return *d; g_m.devs.emplace_back(); g_m.devs.back().key = key; return g_m.devs.back(); }

static HWND g_msg = nullptr, g_fly = nullptr;
static HINSTANCE g_hi;
static UINT g_wmTaskbar;
static ULONG_PTR g_gdipToken;
static HICON g_trayIcon = nullptr;
static bool g_debug = false, g_sticky = false, g_forceAlpha = false, g_forceLight = false, g_offline = false, g_fixture = false, g_fixtureMany = false, g_fixtureBtOff = false, g_fixtureEmpty = false; // offline/fixture: dev screenshots, no device I/O
static ULONGLONG g_lastClose = 0, g_openTick = 0;
static LARGE_INTEGER g_qpf, g_qpOpen; static bool g_firstPaintLogged = true;

static int64_t NowEpoch() { return (int64_t)time(nullptr); }
static bool SameDay(int64_t a, int64_t b) { __time64_t x = a, y = b; tm l{}, n{}; _localtime64_s(&l, &x); _localtime64_s(&n, &y); return l.tm_year == n.tm_year && l.tm_yday == n.tm_yday; }
static std::wstring FmtTime(int64_t ts) {   // user locale: 12/24-hour clock and month names follow Windows settings
    if (ts <= 0) return L"";
    ULARGE_INTEGER u; u.QuadPart = (ULONGLONG)(ts + 11644473600LL) * 10000000ULL; FILETIME ft{u.LowPart, u.HighPart}, lft; SYSTEMTIME st;
    FileTimeToLocalFileTime(&ft, &lft); FileTimeToSystemTime(&lft, &st);
    wchar_t t[64] = L"", d[64] = L"";
    GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &st, nullptr, t, 64);
    if (SameDay(ts, NowEpoch())) return t;
    GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &st, L"d MMM", d, 64, nullptr);
    return std::wstring(d) + L" " + t;
}
// Row captions: the time today, otherwise just the day ("yesterday", "Monday", "24 Nov"): short enough never to truncate.
static std::wstring FmtWhen(int64_t ts) {
    if (ts <= 0) return L"";
    int64_t now = NowEpoch(); if (SameDay(ts, now)) return FmtTime(ts);
    if (SameDay(ts, now - 24 * 3600)) return L"yesterday";
    ULARGE_INTEGER u; u.QuadPart = (ULONGLONG)(ts + 11644473600LL) * 10000000ULL; FILETIME ft{u.LowPart, u.HighPart}, lft; SYSTEMTIME st;
    FileTimeToLocalFileTime(&ft, &lft); FileTimeToSystemTime(&lft, &st); wchar_t d[64] = L"";
    GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &st, now - ts < 6 * 24 * 3600 ? L"dddd" : L"d MMM", d, 64, nullptr);
    return d;
}
static std::string U8(const std::wstring& w) { if (w.empty()) return ""; int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), 0, 0, 0, 0); std::string s(n, 0); WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, 0, 0); return s; }
static std::wstring W8(const std::string& s) { if (s.empty()) return L""; int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), 0, 0); std::wstring w(n, 0); MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n); return w; }
static void Log(const wchar_t* fmt, ...) {
    if (!g_debug) return;
    wchar_t dir[MAX_PATH]; if (!GetEnvironmentVariableW(L"LOCALAPPDATA", dir, MAX_PATH)) return;
    std::wstring dd = std::wstring(dir) + L"\\BeforeEmpty"; CreateDirectoryW(dd.c_str(), nullptr); std::wstring p = dd + L"\\debug.log";
    FILE* f = _wfopen(p.c_str(), L"ab"); if (!f) return;
    wchar_t b[512]; va_list a; va_start(a, fmt); _vsnwprintf(b, 511, fmt, a); va_end(a); b[511] = 0;
    SYSTEMTIME st; GetLocalTime(&st); char h[32]; snprintf(h, sizeof h, "%02d:%02d:%02d.%03d ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    std::string line = std::string(h) + U8(b) + "\r\n"; fwrite(line.data(), 1, line.size(), f); fclose(f);
}
static std::wstring Lower(std::wstring s) { for (auto& c : s) c = (wchar_t)towlower(c); return s; }
static Kind KindFromName(const std::wstring& n) {   // last resort when the device reports no class / appearance
    std::wstring l = Lower(n); auto has = [&](const wchar_t* k) { return l.find(k) != std::wstring::npos; };
    if (has(L"buds") || has(L"airpods") || has(L"earbud") || has(L"tws")) return K_EARBUDS;
    if (has(L"mouse") || has(L"mx master") || has(L"mx anywhere")) return K_MOUSE;
    if (has(L"keyboard") || has(L"keychron") || has(L"kbd")) return K_KEYBOARD;
    if (has(L"controller") || has(L"gamepad") || has(L"dualsense") || has(L"xbox")) return K_GAMEPAD;
    if (has(L"headphone") || has(L"headset") || has(L"wh-1000") || has(L"jbl live")) return K_HEADPHONES;
    if (has(L"speaker") || has(L"soundlink") || has(L"flip")) return K_SPEAKER;
    if (has(L"watch") || has(L"band")) return K_WATCH;
    return K_OTHER;
}

// ================================================================ persistence (%LOCALAPPDATA%\BeforeEmpty\state.txt; one device per D line, one value per V line)
static std::wstring StatePath(bool mk) {
    wchar_t dir[MAX_PATH]; if (!GetEnvironmentVariableW(L"LOCALAPPDATA", dir, MAX_PATH)) return L"";
    std::wstring d = std::wstring(dir) + L"\\BeforeEmpty"; if (mk) CreateDirectoryW(d.c_str(), nullptr);
    return d + L"\\state.txt";
}
static std::string Field(const std::wstring& w) { std::string c; for (char ch : U8(w)) if (ch != '\t' && (unsigned char)ch >= 32) c += ch; return c; }
static void SaveStateLocked() { // caller holds g_mx
    if (g_offline) return;              // dev screenshot modes never write state
    std::wstring p = StatePath(true); if (p.empty()) return;
    std::string o = "peripherals-state\t3\n"; char b[160];
    for (auto& d : g_m.devs) {
        snprintf(b, sizeof b, "D\t%d\t%d\t%lld\t%d\t", (int)d.kind, d.src, (long long)d.lastConn, d.parts ? 1 : 0);
        o += b + Field(d.key) + "\t" + Field(d.name) + "\n";
        for (int s = 0; s < SLOT_N; s++) if (d.v[s].pct >= 0) { snprintf(b, sizeof b, "V\t%d\t%d\t%lld\t%d\t", s, d.v[s].pct, (long long)d.v[s].ts, d.v[s].chg ? 1 : 0); o += b + Field(d.key) + "\n"; }
    }
    for (auto& k : g_m.notified) o += "N\t" + Field(k) + "\n";   // older versions ignore unknown line types
    std::wstring tmp = p + L".tmp"; FILE* f = _wfopen(tmp.c_str(), L"wb"); if (!f) return; fwrite(o.data(), 1, o.size(), f); fclose(f);
    MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING);
}
static void LoadState() {
    std::wstring p = StatePath(false); if (p.empty()) return;
    FILE* f = _wfopen(p.c_str(), L"rb"); if (!f) return; std::string s; char b[512]; size_t n; while ((n = fread(b, 1, sizeof b, f)) > 0) s.append(b, n); fclose(f);
    std::lock_guard<std::mutex> lk(g_mx);
    size_t pos = 0;
    while (pos < s.size()) {
        size_t e = s.find('\n', pos); if (e == std::string::npos) e = s.size();
        std::string line = s.substr(pos, e - pos); pos = e + 1; if (!line.empty() && line.back() == '\r') line.pop_back();
        std::vector<std::string> f2; size_t a = 0; for (;;) { size_t t = line.find('\t', a); f2.push_back(line.substr(a, t == std::string::npos ? std::string::npos : t - a)); if (t == std::string::npos) break; a = t + 1; }
        if (f2.size() >= 7 && f2[0] == "D") {
            Dev& d = UpsertLocked(W8(f2[5])); d.kind = (Kind)std::clamp(atoi(f2[1].c_str()), 0, (int)K_OTHER); d.src = atoi(f2[2].c_str());
            d.lastConn = atoll(f2[3].c_str()); d.parts = f2[4] == "1"; d.name = W8(f2[6]);
        } else if (f2.size() >= 6 && f2[0] == "V") {
            Dev* d = FindDevLocked(W8(f2[5])); int sl = atoi(f2[1].c_str()); if (!d || sl < 0 || sl >= SLOT_N) continue;
            d->v[sl].pct = std::clamp(atoi(f2[2].c_str()), -1, 100); d->v[sl].ts = atoll(f2[3].c_str()); d->v[sl].chg = f2[4] == "1";
        } else if (f2.size() >= 2 && f2[0] == "N") g_m.notified.push_back(W8(f2[1]));
    }
}
// Settings live beside the cache in settings.txt (key=value lines). "Start with Windows" is not stored: it is read from Windows itself.
static std::wstring SettingsPath(bool mk) { std::wstring p = StatePath(mk); return p.empty() ? p : p.substr(0, p.size() - 9) + L"settings.txt"; }
static bool LoadSettings() {   // false: no settings file yet (first run)
    FILE* f = _wfopen(SettingsPath(false).c_str(), L"rb"); if (!f) return false;
    char line[128];
    while (fgets(line, sizeof line, f)) {
        int v = 0;
        if (sscanf(line, "watch=%d", &v) == 1) g_set.watch = v != 0;
        else if (sscanf(line, "low=%d", &v) == 1) { for (int c : kLowChoices) if (c == v) g_set.low = v; }
        else if (sscanf(line, "tip=%d", &v) == 1) g_set.tipShown = v != 0;
    }
    fclose(f); return true;
}
static void SaveSettings() {
    if (g_offline) return;   // dev screenshot modes never write
    std::wstring p = SettingsPath(true); if (p.empty()) return; FILE* f = _wfopen(p.c_str(), L"wb"); if (!f) return;
    fprintf(f, "watch=%d\nlow=%d\ntip=%d\n", g_set.watch ? 1 : 0, g_set.low, g_set.tipShown ? 1 : 0); fclose(f);
}

// ================================================================ WinRT helpers
template <class Op> static bool WaitOp(Op const& op, int ms) {
    if (op.wait_for(std::chrono::milliseconds(std::max(ms, 1))) == wf::AsyncStatus::Completed) return true;
    try { op.Cancel(); } catch (...) {}
    return false;
}
static wf::IPropertyValue Pv(wde::DeviceInformation const& d, const wchar_t* k) { auto v = d.Properties().TryLookup(k); if (!v) return nullptr; return v.try_as<wf::IPropertyValue>(); }
static bool PropBool(wde::DeviceInformation const& d, const wchar_t* k) { try { auto pv = Pv(d, k); if (pv && pv.Type() == wf::PropertyType::Boolean) return pv.GetBoolean(); } catch (...) {} return false; }
static int PropInt(wde::DeviceInformation const& d, const wchar_t* k) {
    try { auto pv = Pv(d, k); if (!pv) return -1; switch (pv.Type()) { case wf::PropertyType::UInt8: return pv.GetUInt8(); case wf::PropertyType::Int16: return pv.GetInt16(); case wf::PropertyType::UInt16: return pv.GetUInt16(); case wf::PropertyType::Int32: return pv.GetInt32(); case wf::PropertyType::UInt32: return (int)pv.GetUInt32(); default: return -1; } } catch (...) {} return -1;
}
static bool PropGuid(wde::DeviceInformation const& d, const wchar_t* k, winrt::guid& out) { try { auto pv = Pv(d, k); if (pv && pv.Type() == wf::PropertyType::Guid) { out = pv.GetGuid(); return true; } } catch (...) {} return false; }
static int64_t PropTime(wde::DeviceInformation const& d, const wchar_t* k) { try { auto pv = Pv(d, k); if (pv && pv.Type() == wf::PropertyType::DateTime) return (int64_t)winrt::clock::to_time_t(pv.GetDateTime()); } catch (...) {} return 0; }
static std::wstring GuidStr(winrt::guid const& g) {
    wchar_t b[64]; swprintf(b, 64, L"{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}", (unsigned long)g.Data1, g.Data2, g.Data3, g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]); return b;
}
static std::vector<uint8_t> Bytes(ws::IBuffer const& b) { std::vector<uint8_t> v(b.Length()); if (!v.empty()) { auto r = ws::DataReader::FromBuffer(b); r.ReadBytes(v); } return v; }
static const wchar_t* kBatKey2 = L"{104EA319-6EE2-4701-BD47-8DDBF425BBE5} 2";
static const wchar_t* kBatKey7 = L"{104EA319-6EE2-4701-BD47-8DDBF425BBE5} 7";
static const wchar_t* kLastConnKey = L"{2BD67D8B-8BEB-48D5-87E0-6CDA3428040A} 11"; // DEVPKEY_Bluetooth_LastConnectedTime

static void PostResult() { if (g_msg) PostMessageW(g_msg, WM_RESULT, 0, 0); }

// ================================================================ job runner (one running per kind; re-runs once if kicked meanwhile)
struct Job { std::atomic<bool> busy{false}; bool again = false; std::mutex m; void (*fn)(); explicit Job(void (*f)()) : fn(f) {} };
static void Kick(Job& j) {
    { std::lock_guard<std::mutex> lk(j.m); if (j.busy) { j.again = true; return; } j.busy = true; j.again = false; }
    std::thread([&j] {
        for (;;) {
            try { j.fn(); } catch (...) {}
            std::lock_guard<std::mutex> lk(j.m);   // decide under the lock: a kick that lands now is never lost
            if (j.again && Reading()) { j.again = false; continue; }
            j.again = false; j.busy = false; break;
        }
        PostResult();
    }).detach();
}

// ================================================================ paired Bluetooth devices (Windows' own battery + last-connected properties)
static uint64_t ParseMac(const std::wstring& s) {   // "70:5a:6f:6d:cf:c9" or the tail of an Aep id
    uint64_t v = 0; int n = 0;
    for (wchar_t c : s) { int h = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1; if (h < 0) continue; v = (v << 4) | h; n++; }
    return n == 12 ? v : 0;
}
static std::wstring BtKey(uint64_t a) { wchar_t b[24]; swprintf(b, 24, L"bt:%012llx", (unsigned long long)a); return b; }
static Kind KindFromCod(int major, int minor) {
    if (major == 4) { if (minor == 5 || minor == 10) return K_SPEAKER; return K_HEADPHONES; }          // audio/video
    if (major == 5) { int t = minor & 0x30, sub = minor & 0x0F; if (sub == 1 || sub == 2) return K_GAMEPAD; if (t == 0x20) return K_MOUSE; if (t == 0x10 || t == 0x30) return K_KEYBOARD; } // peripheral
    if (major == 2) return K_PHONE;
    if (major == 7) return K_WATCH;
    return K_OTHER;
}
static Kind KindFromAppearance(int a) {
    if (a <= 0) return K_OTHER; int cat = a >> 6, sub = a & 0x3F;
    if (cat == 0x0F) return sub == 1 ? K_KEYBOARD : sub == 2 ? K_MOUSE : (sub == 3 || sub == 4) ? K_GAMEPAD : K_OTHER;
    if (cat == 0x25) return sub == 1 ? K_EARBUDS : sub == 5 ? K_SPEAKER : K_HEADPHONES;   // wearable audio device
    if (cat == 0x01) return K_PHONE; if (cat == 0x03) return K_WATCH;
    return K_OTHER;
}
static std::atomic<bool> g_enumRunning{false};   // GATT waits for the device list of this open
static void EnumWork() {
    struct Done { ~Done() { g_enumRunning = false; } } done; g_enumRunning = true;
    winrt::init_apartment(); struct Un { ~Un() { winrt::uninit_apartment(); } } un_;
    auto props = [] { return winrt::single_threaded_vector<winrt::hstring>({L"System.Devices.Aep.IsConnected", L"System.Devices.Aep.ContainerId", L"System.Devices.Aep.DeviceAddress",
        L"System.Devices.Aep.Bluetooth.Cod.Major", L"System.Devices.Aep.Bluetooth.Cod.Minor", L"System.Devices.Aep.Bluetooth.Le.Appearance"}); };
    auto a = wde::DeviceInformation::FindAllAsync(wbt::BluetoothDevice::GetDeviceSelectorFromPairingState(true), props());
    auto b = wde::DeviceInformation::FindAllAsync(wbt::BluetoothLEDevice::GetDeviceSelectorFromPairingState(true), props());
    struct Grp { uint64_t addr = 0; std::wstring name; bool classicName = false, conn = false; Kind kind = K_OTHER; std::vector<winrt::guid> cids; int bat = -1; int64_t bts = 0, lastConn = 0; };
    std::vector<Grp> gs;
    auto take = [&](auto& op, bool le) -> bool {
        if (!WaitOp(op, 6000)) return false;
        for (auto const& d : op.GetResults()) {
            std::wstring name = d.Name().c_str(); if (name.empty()) continue;
            uint64_t addr = 0; try { auto pv = Pv(d, L"System.Devices.Aep.DeviceAddress"); if (pv && pv.Type() == wf::PropertyType::String) addr = ParseMac(pv.GetString().c_str()); } catch (...) {}
            if (!addr) addr = ParseMac(std::wstring(d.Id().c_str()).substr(std::max<int>(0, (int)d.Id().size() - 17)));
            if (!addr) continue;
            winrt::guid cid0; bool hasCid = PropGuid(d, L"System.Devices.Aep.ContainerId", cid0);
            Grp* g = nullptr; for (auto& x : gs) if (x.addr == addr) g = &x;   // a dual-mode device's classic + LE identities share one address...
            if (!g && hasCid) for (auto& x : gs) for (auto& c : x.cids) if (c == cid0) g = &x;   // ...or one container
            if (!g) { gs.emplace_back(); g = &gs.back(); g->addr = addr; }
            if (!le || g->name.empty()) { if (!le || !g->classicName) g->name = name; if (!le) g->classicName = true; }
            g->conn = g->conn || PropBool(d, L"System.Devices.Aep.IsConnected");
            winrt::guid cid; if (PropGuid(d, L"System.Devices.Aep.ContainerId", cid)) g->cids.push_back(cid);
            Kind k = le ? KindFromAppearance(PropInt(d, L"System.Devices.Aep.Bluetooth.Le.Appearance")) : KindFromCod(PropInt(d, L"System.Devices.Aep.Bluetooth.Cod.Major"), PropInt(d, L"System.Devices.Aep.Bluetooth.Cod.Minor"));
            if (k != K_OTHER && (g->kind == K_OTHER || k == K_EARBUDS)) g->kind = k;
        }
        return true;
    };
    bool okA = take(a, false), okB = take(b, true);
    bool btOff = false;   // radio state (read-only): explains why paired devices show old readings
    try {
        auto ao = wbt::BluetoothAdapter::GetDefaultAsync();
        if (WaitOp(ao, 2000)) { if (auto ad = ao.GetResults()) { auto ro = ad.GetRadioAsync(); if (WaitOp(ro, 2000)) if (auto r = ro.GetResults()) btOff = r.State() != winrt::Windows::Devices::Radios::RadioState::On; } }
    } catch (...) {}
    int64_t now = NowEpoch();
    std::wstring aqs; for (auto& g : gs) for (auto& c : g.cids) { if (!aqs.empty()) aqs += L" OR "; aqs += L"System.Devices.ContainerId:=\"" + GuidStr(c) + L"\""; }
    if (!aqs.empty()) {
        auto np = winrt::single_threaded_vector<winrt::hstring>({L"System.Devices.ContainerId", kBatKey2, kBatKey7, kLastConnKey});
        auto op = wde::DeviceInformation::FindAllAsync(aqs, np, wde::DeviceInformationKind::Device);
        if (WaitOp(op, 6000)) for (auto const& n : op.GetResults()) {
            winrt::guid cid; if (!PropGuid(n, L"System.Devices.ContainerId", cid)) continue;
            int bat = PropInt(n, kBatKey2); int64_t ts = std::min(PropTime(n, kBatKey7), now);
            int64_t lc = std::min(PropTime(n, kLastConnKey), now);   // stored as local time by the BT stack; clamp the skew
            for (auto& g : gs) { bool mine = false; for (auto& c : g.cids) if (c == cid) mine = true; if (!mine) continue;
                if (bat >= 0 && bat <= 100 && (g.bat < 0 || ts > g.bts)) { g.bat = bat; g.bts = ts; }
                g.lastConn = std::max(g.lastConn, lc); }
        }
    }
    {
        std::lock_guard<std::mutex> lk(g_mx);
        std::vector<std::wstring> paired; g_m.btOff = btOff; g_m.btContainers.clear();
        for (auto& g : gs) {
            std::wstring key = BtKey(g.addr); paired.push_back(key);
            for (auto& c : g.cids) if (std::none_of(g_m.btContainers.begin(), g_m.btContainers.end(), [&](auto& p) { return p.first == c; })) g_m.btContainers.push_back({c, key});
            Dev& d = UpsertLocked(key); d.src = S_BT; d.name = g.name; d.connected = g.conn;
            Kind k = g.kind != K_OTHER ? g.kind : KindFromName(g.name); if (!d.parts) d.kind = k; else d.kind = K_EARBUDS;
            d.lastConn = std::max({d.lastConn, g.lastConn, g.conn ? now : 0});
            if (g.bat >= 0) { Val& v = d.v[SLOT_BAT]; v.ts = g.conn ? now : (g.bts ? g.bts : (v.pct == g.bat && v.ts ? v.ts : g.lastConn)); v.pct = g.bat; v.src = g.conn ? 2 : 0; }   // never invent "now" for a remembered value
        }
        if (okA && okB) std::erase_if(g_m.devs, [&](const Dev& d) { return d.src == S_BT && std::find(paired.begin(), paired.end(), d.key) == paired.end(); });   // unpaired (only when both queries succeeded)
        if (okA || okB) g_m.enumDone = true;   // a failed enumeration is retried
        SaveStateLocked();
    }
    Log(L"enum: %d paired Bluetooth devices, radio %ls", (int)gs.size(), btOff ? L"off" : L"on");
}

// ================================================================ Fast Pair battery advertisements (earbuds + case), passive, only while the flyout is open
static std::atomic<int> g_adsSeen{0}, g_adsMine{0};
static std::mutex g_wmx; static wadv::BluetoothLEAdvertisementWatcher g_watcher{nullptr}; static winrt::event_token g_wtok;
static void ParseFastPair(uint64_t addr, const std::vector<uint8_t>& d /*after UUID*/) {
    if (d.size() < 4) return;                       // 3 bytes = discoverable model id, no battery
    if (d[0] == 0x40 || d[0] == 0x41) return;       // Find My Device frames, not battery data
    size_t i = 1; int64_t now = NowEpoch(); bool changed = false;
    while (i < d.size()) {
        int len = d[i] >> 4, type = d[i] & 0xF; i++;
        if (i + len > d.size()) break;
        if ((type == 3 || type == 4) && len >= 3) {  // battery notification: L, R, Case; bit7 charging, 0x7F unknown
            std::lock_guard<std::mutex> lk(g_mx);
            Dev* dv = FindDevLocked(BtKey(addr)); if (!dv) return;
            auto apply = [&](Val& v, uint8_t raw, bool allowValue) {
                if (raw == 0x7F) return; int p = raw & 0x7F; bool c = (raw & 0x80) != 0; if (p > 100) return;
                if (allowValue) { if (v.pct != p || v.src == 0) changed = true; v.pct = p; v.ts = now; v.src = 1; }
                if (v.chg != c) changed = true; v.chg = c; v.chgTs = now;
            };
            apply(dv->v[SLOT_L], d[i], dv->v[SLOT_L].src < 2); apply(dv->v[SLOT_R], d[i + 1], dv->v[SLOT_R].src < 2); apply(dv->v[SLOT_C], d[i + 2], true);
            if (!dv->parts) { dv->parts = true; dv->kind = K_EARBUDS; changed = true; }
            if (changed) SaveStateLocked();
        }
        i += len;
    }
    if (changed) PostResult();
}
static void StopWatcher() {
    std::lock_guard<std::mutex> lk(g_wmx);
    if (g_watcher) { Log(L"watcher stopped: FE2C ads seen=%d from paired=%d", g_adsSeen.load(), g_adsMine.load()); try { g_watcher.Stop(); g_watcher.Received(g_wtok); } catch (...) {} g_watcher = nullptr; }
}
static void StartWatcher(const std::vector<uint64_t>& addrs) {
    std::lock_guard<std::mutex> lk(g_wmx);
    if (!g_open.load() || g_watcher || addrs.empty()) return;
    wadv::BluetoothLEAdvertisementWatcher w;
    w.ScanningMode(wadv::BluetoothLEScanningMode::Passive);
    try {
        wadv::BluetoothLEAdvertisementBytePattern bp; bp.DataType(0x16); bp.Offset(0);
        ws::DataWriter dw; dw.WriteBytes(std::array<uint8_t, 2>{0x2C, 0xFE}); bp.Data(dw.DetachBuffer());
        wadv::BluetoothLEAdvertisementFilter f; f.BytePatterns().Append(bp); w.AdvertisementFilter(f);
    } catch (...) {}
    g_wtok = w.Received([addrs](wadv::BluetoothLEAdvertisementWatcher const&, wadv::BluetoothLEAdvertisementReceivedEventArgs const& e) {
        g_adsSeen++; uint64_t a = e.BluetoothAddress();
        if (std::find(addrs.begin(), addrs.end(), a) == addrs.end()) return;   // only paired devices
        g_adsMine++;
        for (auto const& ds : e.Advertisement().DataSections()) {
            if (ds.DataType() != 0x16) continue;
            auto b = Bytes(ds.Data()); if (b.size() >= 2 && b[0] == 0x2C && b[1] == 0xFE) ParseFastPair(a, std::vector<uint8_t>(b.begin() + 2, b.end()));
        }
    });
    g_adsSeen = 0; g_adsMine = 0;
    try { w.Start(); g_watcher = w; } catch (...) { Log(L"watcher could not start (Bluetooth off?)"); return; }
    Log(L"watcher started for %d paired LE devices", (int)addrs.size());
}

// ================================================================ Bluetooth LE battery via GATT (reads only): any recent paired LE device; earbuds expose L/R as two Battery Services
static bool EnumBusy();   // the enumeration job (incl. a queued re-run) is still going
static void GattWork() {
    winrt::init_apartment(); struct Un { ~Un() { winrt::uninit_apartment(); } } un_;
    using clk = std::chrono::steady_clock;
    { std::lock_guard<std::mutex> lk(g_mx); g_m.gattBusy = true; }
    PostResult();
    if (g_offline) { Sleep(300); std::lock_guard<std::mutex> lk(g_mx); g_m.gattBusy = false; return; }
    for (int i = 0; i < 160 && (g_enumRunning.load() || EnumBusy()); i++) Sleep(50);   // the enumeration decides which devices are recent / audio
    { std::lock_guard<std::mutex> lk(g_mx); if (g_m.btOff) { g_m.gattBusy = false; Log(L"gatt: Bluetooth is off, nothing to read"); return; } }
    const winrt::guid kBatSvc{0x0000180f, 0, 0x1000, {0x80, 0, 0, 0x80, 0x5f, 0x9b, 0x34, 0xfb}};
    const winrt::guid kBatChr{0x00002a19, 0, 0x1000, {0x80, 0, 0, 0x80, 0x5f, 0x9b, 0x34, 0xfb}};
    const winrt::guid kPres{0x00002904, 0, 0x1000, {0x80, 0, 0, 0x80, 0x5f, 0x9b, 0x34, 0xfb}};
    try {
        auto props = winrt::single_threaded_vector<winrt::hstring>({L"System.Devices.Aep.IsConnected", L"System.Devices.Aep.DeviceAddress"});
        auto fa = wde::DeviceInformation::FindAllAsync(wbt::BluetoothLEDevice::GetDeviceSelectorFromPairingState(true), props);
        if (!WaitOp(fa, 3000)) throw 0;
        struct T { std::wstring id; uint64_t addr; bool conn; };
        std::vector<T> targets; std::vector<uint64_t> addrs; int64_t now = NowEpoch();
        for (auto const& di : fa.GetResults()) {
            uint64_t addr = 0; try { auto pv = Pv(di, L"System.Devices.Aep.DeviceAddress"); if (pv && pv.Type() == wf::PropertyType::String) addr = ParseMac(pv.GetString().c_str()); } catch (...) {}
            if (!addr) continue; addrs.push_back(addr);
            bool conn = PropBool(di, L"System.Devices.Aep.IsConnected"), want = conn;
            {   // HID-over-GATT mice/keyboards already report battery through Windows; only read audio/other recent devices
                std::lock_guard<std::mutex> lk(g_mx); Dev* d = FindDevLocked(BtKey(addr));
                if (d) want = (conn || (d->lastConn && now - d->lastConn <= kWeek)) && d->kind != K_MOUSE && d->kind != K_KEYBOARD && d->kind != K_GAMEPAD;
            }
            if (want) targets.push_back({di.Id().c_str(), addr, conn});
        }
        std::stable_sort(targets.begin(), targets.end(), [](const T& x, const T& y) { return x.conn > y.conn; });   // connected devices can't be starved by unreachable ones
        StartWatcher(addrs);
        auto deadline = clk::now() + std::chrono::milliseconds(9000);
        for (auto& tg : targets) {
            if (!g_open.load() || clk::now() >= deadline) break;
            auto devDeadline = std::min(deadline, clk::now() + std::chrono::milliseconds(6000));
            auto rem = [&] { return (int)std::max<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(devDeadline - clk::now()).count(), 1); };
            int gotL = -1, gotR = -1, single = -1;
            auto dop = wbt::BluetoothLEDevice::FromIdAsync(tg.id);
            if (!WaitOp(dop, rem())) continue;
            auto dev = dop.GetResults(); if (!dev) continue;
            auto sop = dev.GetGattServicesAsync(wbt::BluetoothCacheMode::Uncached);
            if (WaitOp(sop, rem()) && sop.GetResults().Status() == wgatt::GattCommunicationStatus::Success) {
                for (auto const& svc : sop.GetResults().Services()) {
                    if (svc.Uuid() != kBatSvc) continue;
                    auto cop = svc.GetCharacteristicsAsync(wbt::BluetoothCacheMode::Uncached);
                    if (!WaitOp(cop, rem()) || cop.GetResults().Status() != wgatt::GattCommunicationStatus::Success) continue;
                    for (auto const& ch : cop.GetResults().Characteristics()) {
                        if (ch.Uuid() != kBatChr) continue;
                        auto rop = ch.ReadValueAsync(wbt::BluetoothCacheMode::Uncached);
                        if (!WaitOp(rop, rem())) continue; auto rr = rop.GetResults();
                        if (rr.Status() != wgatt::GattCommunicationStatus::Success) continue;
                        auto lv = Bytes(rr.Value()); if (lv.empty() || lv[0] > 100) continue;
                        unsigned desc = 0;
                        auto dpop = ch.GetDescriptorsAsync(wbt::BluetoothCacheMode::Uncached);
                        if (WaitOp(dpop, rem()) && dpop.GetResults().Status() == wgatt::GattCommunicationStatus::Success)
                            for (auto const& de : dpop.GetResults().Descriptors()) {
                                if (de.Uuid() != kPres) continue;
                                auto dr = de.ReadValueAsync(wbt::BluetoothCacheMode::Uncached);
                                if (!WaitOp(dr, rem())) continue; auto drr = dr.GetResults();
                                if (drr.Status() != wgatt::GattCommunicationStatus::Success) continue;
                                auto pb = Bytes(drr.Value()); if (pb.size() >= 7) desc = pb[5] | (pb[6] << 8);   // presentation-format description
                            }
                        if (desc == 0x010D) gotL = lv[0]; else if (desc == 0x010E) gotR = lv[0]; else if (single < 0) single = lv[0];   // 0x010D left, 0x010E right (GATT namespace)
                    }
                }
                for (auto const& svc : sop.GetResults().Services()) { try { svc.Close(); } catch (...) {} }
            }
            try { dev.Close(); } catch (...) {}
            Log(L"gatt %012llx: L=%d R=%d single=%d", (unsigned long long)tg.addr, gotL, gotR, single);
            std::lock_guard<std::mutex> lk(g_mx); Dev* d = FindDevLocked(BtKey(tg.addr)); if (!d) continue; int64_t t = NowEpoch();
            if (gotL >= 0 || gotR >= 0) {
                d->parts = true; d->kind = K_EARBUDS; d->state = RX_OK;
                if (gotL >= 0) { d->v[SLOT_L].pct = gotL; d->v[SLOT_L].ts = t; d->v[SLOT_L].src = 2; }   // charging comes only from this open's Fast Pair data (cleared at open)
                if (gotR >= 0) { d->v[SLOT_R].pct = gotR; d->v[SLOT_R].ts = t; d->v[SLOT_R].src = 2; }
            } else if (single >= 0) { d->state = RX_OK; d->v[SLOT_BAT].pct = single; d->v[SLOT_BAT].ts = t; d->v[SLOT_BAT].src = 2; d->v[SLOT_BAT].chg = false; }
            SaveStateLocked();
        }
    } catch (winrt::hresult_error const& e) { Log(L"gatt exception %08x", (unsigned)e.code().value); } catch (...) {}
    { std::lock_guard<std::mutex> lk(g_mx); g_m.gattBusy = false; }
}

// ================================================================ HID helpers
static std::vector<std::wstring> HidPaths(const wchar_t* vidpid /* nullptr = all */) {
    std::vector<std::wstring> r; GUID g; HidD_GetHidGuid(&g);
    HDEVINFO s = SetupDiGetClassDevsW(&g, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE); if (s == INVALID_HANDLE_VALUE) return r;
    SP_DEVICE_INTERFACE_DATA d{}; d.cbSize = sizeof d;
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(s, nullptr, &g, i, &d); i++) {
        DWORD need = 0; SetupDiGetDeviceInterfaceDetailW(s, &d, nullptr, 0, &need, nullptr); if (!need) continue;
        std::vector<BYTE> buf(need); auto* det = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)buf.data(); det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (SetupDiGetDeviceInterfaceDetailW(s, &d, det, need, nullptr, nullptr)) { std::wstring p = det->DevicePath; if (!vidpid || Lower(p).find(vidpid) != std::wstring::npos) r.push_back(p); }
    }
    SetupDiDestroyDeviceInfoList(s); return r;
}
// Find a collection by usage without touching others: caps via a zero-access handle, read/write only on the match.
static HANDLE OpenCollection(const std::vector<std::wstring>& paths, USHORT up, USHORT u, HIDP_CAPS& caps) {
    for (auto& p : paths) {
        HANDLE q = CreateFileW(p.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (q == INVALID_HANDLE_VALUE) continue;
        PHIDP_PREPARSED_DATA pp = nullptr; HIDP_CAPS c{}; bool match = false;
        if (HidD_GetPreparsedData(q, &pp)) { match = HidP_GetCaps(pp, &c) == HIDP_STATUS_SUCCESS && c.UsagePage == up && c.Usage == u; HidD_FreePreparsedData(pp); }
        CloseHandle(q);
        if (!match) continue;
        HANDLE h = CreateFileW(p.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (h != INVALID_HANDLE_VALUE) { caps = c; return h; }
    }
    return INVALID_HANDLE_VALUE;
}
static bool ReadMatch(HANDLE h, DWORD len, const std::function<bool(const uint8_t*, DWORD)>& ok, DWORD ms, std::vector<uint8_t>& out) {
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr); ULONGLONG end = GetTickCount64() + ms; bool got = false; std::vector<uint8_t> b(len);
    while (!got) {
        ULONGLONG now = GetTickCount64(); if (now >= end) break;
        OVERLAPPED ov{}; ov.hEvent = ev; ResetEvent(ev); DWORD n = 0;
        if (!ReadFile(h, b.data(), len, nullptr, &ov) && GetLastError() != ERROR_IO_PENDING) break;
        if (WaitForSingleObject(ev, (DWORD)(end - now)) != WAIT_OBJECT_0) { CancelIoEx(h, &ov); GetOverlappedResult(h, &ov, &n, TRUE); break; }
        if (!GetOverlappedResult(h, &ov, &n, FALSE)) break;
        if (ok(b.data(), n)) { out.assign(b.begin(), b.begin() + n); got = true; }
    }
    CloseHandle(ev); return got;
}
static void StoreRx(const wchar_t* key, int state, int pct, bool chg) {
    std::lock_guard<std::mutex> lk(g_mx); Dev* d = FindDevLocked(key); if (!d) return;
    d->state = state;
    if (state == RX_OK) { int64_t now = NowEpoch(); Val& v = d->v[SLOT_BAT]; v.pct = pct; v.chg = chg; v.ts = now; v.chgTs = chg ? now : 0; v.src = 2; d->lastConn = now; SaveStateLocked(); }
}
static void EnsureRx(const wchar_t* key, const wchar_t* name, Kind k, int src, const wchar_t* wake) {
    std::lock_guard<std::mutex> lk(g_mx); Dev& d = UpsertLocked(key); d.name = name; d.kind = k; d.src = src; d.wake = wake; d.state = RX_READING;
}

// ================================================================ vendor profile: ATK 2.4 GHz receivers (verified read frames ONLY, once per open)
static const wchar_t* kAtkMouse = L"atk:373b:10f0"; static const wchar_t* kAtkKb = L"atk:320f:5088";
// Mouse receiver 373B:10F0, vendor collection 0xFF10/0x01: feature report [00 82 00 x7] (GetConfigData); reply = input report with byte1 == 0x82.
static const uint8_t kMouseFrame[9] = {0x00, 0x82, 0, 0, 0, 0, 0, 0, 0};
static void MouseWork() {
    auto paths = HidPaths(L"vid_373b&pid_10f0");
    if (paths.empty()) { std::lock_guard<std::mutex> lk(g_mx); if (Dev* d = FindDevLocked(kAtkMouse)) d->state = RX_NORX; return; }
    EnsureRx(kAtkMouse, L"ATK mouse", K_MOUSE, S_ATK, L"move it"); PostResult();
    if (g_offline) { Sleep(300); StoreRx(kAtkMouse, RX_ASLEEP, 0, false); return; }
    HIDP_CAPS c{}; HANDLE h = OpenCollection(paths, 0xFF10, 0x0001, c);
    if (h == INVALID_HANDLE_VALUE) { StoreRx(kAtkMouse, RX_FAIL, 0, false); return; }
    if (c.FeatureReportByteLength != sizeof kMouseFrame || c.InputReportByteLength < 11) { CloseHandle(h); Log(L"atk mouse: unexpected caps, nothing sent"); StoreRx(kAtkMouse, RX_FAIL, 0, false); return; }
    HidD_FlushQueue(h);
    std::vector<uint8_t> r; bool got = false, sendFailed = false;
    for (int a = 0; a < 4 && !got && Reading(); a++) {   // the same read frame, re-sent at most 3 times if unanswered
        uint8_t f[sizeof kMouseFrame]; memcpy(f, kMouseFrame, sizeof f);
        if (!HidD_SetFeature(h, f, sizeof f)) { sendFailed = true; break; }
        got = ReadMatch(h, c.InputReportByteLength, [](const uint8_t* b, DWORD n) { return n > 10 && b[1] == 0x82; }, 500, r);
    }
    CloseHandle(h);
    if (!got) { Log(L"atk mouse: %ls", sendFailed ? L"send failed" : L"no reply (asleep)"); StoreRx(kAtkMouse, sendFailed ? RX_FAIL : RX_ASLEEP, 0, false); return; }
    int pct = r[9] & 0x7F, link = r[10];
    // r[9] bit 7 was documented as "charging" but stayed set while the battery drained (verified 2026-11-25): not trusted, never shown.
    { wchar_t hx[3 * 64 + 1] = {0}; for (size_t i = 0; i < r.size() && i < 64; i++) swprintf(hx + 3 * i, 4, L"%02x ", r[i]); Log(L"atk mouse: raw=%02x pct=%d link=%d reply=%ls", r[9], pct, link, hx); }
    if (link == 0) StoreRx(kAtkMouse, RX_ASLEEP, 0, false); else if (pct > 100) StoreRx(kAtkMouse, RX_FAIL, 0, false); else StoreRx(kAtkMouse, RX_OK, pct, false);
}
// Keyboard receiver 320F:5088 ("ATK V75X 2.4G Dongle"), vendor collection 0xFF1C/0x92: output report [04 cnt_lo cnt_hi 1A 00..] (power_info), reply matched by counter.
static uint16_t g_kbCounter = 0;
static void KbWork() {
    auto paths = HidPaths(L"vid_320f&pid_5088");
    if (paths.empty()) { std::lock_guard<std::mutex> lk(g_mx); if (Dev* d = FindDevLocked(kAtkKb)) d->state = RX_NORX; return; }
    EnsureRx(kAtkKb, L"ATK V75X", K_KEYBOARD, S_ATK, L"press a key"); PostResult();
    if (g_offline) { Sleep(300); StoreRx(kAtkKb, RX_ASLEEP, 0, false); return; }
    HIDP_CAPS c{}; HANDLE h = OpenCollection(paths, 0xFF1C, 0x0092, c);
    if (h == INVALID_HANDLE_VALUE) { StoreRx(kAtkKb, RX_FAIL, 0, false); return; }
    if (c.OutputReportByteLength != 64 || c.InputReportByteLength < 10) { CloseHandle(h); Log(L"atk kb: unexpected caps, nothing sent"); StoreRx(kAtkKb, RX_FAIL, 0, false); return; }
    HidD_FlushQueue(h);
    uint16_t cnt = ++g_kbCounter; if (!cnt) cnt = ++g_kbCounter;
    uint8_t o[64] = {0}; o[0] = 0x04; o[1] = (uint8_t)(cnt & 0xFF); o[2] = (uint8_t)(cnt >> 8); o[3] = 0x1A;
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr); OVERLAPPED ov{}; ov.hEvent = ev; DWORD n = 0; bool wrote = false;
    if (WriteFile(h, o, sizeof o, nullptr, &ov) || GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ev, 1000) == WAIT_OBJECT_0) wrote = GetOverlappedResult(h, &ov, &n, FALSE) != FALSE;
        else { CancelIoEx(h, &ov); GetOverlappedResult(h, &ov, &n, TRUE); }
    }
    CloseHandle(ev);
    std::vector<uint8_t> r; bool got = false;
    if (wrote) { uint8_t lo = o[1], hi = o[2]; got = ReadMatch(h, c.InputReportByteLength, [lo, hi](const uint8_t* b, DWORD k) { return k > 9 && b[0] == 0x04 && b[1] == lo && b[2] == hi; }, 1500, r); }
    CloseHandle(h);
    if (!wrote) { StoreRx(kAtkKb, RX_FAIL, 0, false); return; }
    if (!got || r[3] == 0xFF) { Log(L"atk kb: asleep/not linked"); StoreRx(kAtkKb, RX_ASLEEP, 0, false); return; }
    int pct = r[8]; bool chg = r[9] == 2; Log(L"atk kb: pct=%d chg=%d", pct, (int)chg);
    if (pct > 100) StoreRx(kAtkKb, RX_FAIL, 0, false); else StoreRx(kAtkKb, RX_OK, pct, chg);
}

// ================================================================ any USB / 2.4 GHz device that publishes the standard HID Battery Strength value (Generic Device Controls 0x06 / 0x20)
static bool HidGetReport(HANDLE h, bool feature, char* buf, DWORD len) {
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr); OVERLAPPED ov{}; ov.hEvent = ev; DWORD n = 0; bool ok = false;
    DWORD code = feature ? IOCTL_HID_GET_FEATURE : IOCTL_HID_GET_INPUT_REPORT;
    if (DeviceIoControl(h, code, buf, len, buf, len, &n, &ov)) ok = true;
    else if (GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(ev, 500) == WAIT_OBJECT_0) ok = GetOverlappedResult(h, &ov, &n, FALSE) != FALSE;
        else { CancelIoEx(h, &ov); GetOverlappedResult(h, &ov, &n, TRUE); }
    }
    CloseHandle(ev); return ok;
}
static bool IsVendorProfiled(USHORT vid, USHORT pid) { return (vid == 0x373B && pid == 0x10F0) || (vid == 0x320F && pid == 0x5088); }   // these only ever get their verified frames
static void HidBatteryWork() {
    if (g_offline) return;
    struct Found { std::wstring key, name; Kind kind = K_OTHER; int pct = -1; bool readFailed = false; };
    std::map<std::wstring, Found> found; std::map<std::wstring, Kind> kindOf;
    for (auto& p : HidPaths(nullptr)) {
        std::wstring lp = Lower(p);
        if (lp.find(L"bthenum") != std::wstring::npos || lp.find(L"bthledevice") != std::wstring::npos || lp.find(L"{00001812") != std::wstring::npos) continue;   // Bluetooth: Windows already reports these
        HANDLE q = CreateFileW(p.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (q == INVALID_HANDLE_VALUE) continue;
        HIDD_ATTRIBUTES at{}; at.Size = sizeof at; PHIDP_PREPARSED_DATA pp = nullptr; HIDP_CAPS c{};
        if (!HidD_GetAttributes(q, &at) || IsVendorProfiled(at.VendorID, at.ProductID) || !HidD_GetPreparsedData(q, &pp)) { CloseHandle(q); continue; }
        wchar_t kb[32]; swprintf(kb, 32, L"hid:%04x:%04x", at.VendorID, at.ProductID); std::wstring key = kb;
        if (HidP_GetCaps(pp, &c) == HIDP_STATUS_SUCCESS) {
            if (c.UsagePage == 0x01 && c.Usage == 0x02) kindOf[key] = K_MOUSE;
            else if (c.UsagePage == 0x01 && c.Usage == 0x06 && kindOf[key] != K_MOUSE) kindOf[key] = K_KEYBOARD;
            else if (c.UsagePage == 0x01 && (c.Usage == 0x04 || c.Usage == 0x05)) kindOf[key] = K_GAMEPAD;
            for (HIDP_REPORT_TYPE type : {HidP_Feature, HidP_Input}) {
                USHORT nvc = type == HidP_Feature ? c.NumberFeatureValueCaps : c.NumberInputValueCaps; if (!nvc) continue;
                std::vector<HIDP_VALUE_CAPS> vc(nvc); if (HidP_GetValueCaps(type, vc.data(), &nvc, pp) != HIDP_STATUS_SUCCESS) continue;
                for (USHORT i = 0; i < nvc; i++) {
                    const auto& v = vc[i];
                    bool batt = v.UsagePage == 0x06 && (v.IsRange ? (v.Range.UsageMin <= 0x20 && 0x20 <= v.Range.UsageMax) : v.NotRange.Usage == 0x20);
                    if (!batt) continue;
                    USHORT len = type == HidP_Feature ? c.FeatureReportByteLength : c.InputReportByteLength; if (!len) continue;
                    std::vector<char> buf(len, 0); buf[0] = (char)v.ReportID;
                    bool ok = false;   // standard GET_REPORT (read-only), overlapped with a timeout
                    for (DWORD acc : {(DWORD)GENERIC_READ, (DWORD)(GENERIC_READ | GENERIC_WRITE)}) {
                        HANDLE rd = CreateFileW(p.c_str(), acc, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
                        if (rd == INVALID_HANDLE_VALUE) continue;
                        ok = HidGetReport(rd, type == HidP_Feature, buf.data(), len); CloseHandle(rd); if (ok) break;
                    }
                    Found& fd = found[key]; fd.key = key;
                    if (fd.name.empty()) { wchar_t nm[128] = {0}; if (HidD_GetProductString(q, nm, sizeof nm)) fd.name = nm; }
                    ULONG raw = 0;
                    if (ok && HidP_GetUsageValue(type, 0x06, v.LinkCollection, 0x20, &raw, pp, buf.data(), len) == HIDP_STATUS_SUCCESS) {
                        LONG lo = v.LogicalMin, hi = v.LogicalMax; if (hi <= lo) { lo = 0; hi = 100; }
                        int pct = (int)std::clamp<long long>(((long long)raw - lo) * 100 / (hi - lo), 0, 100);
                        if (raw != 0) fd.pct = pct;          // many receivers report 0 while the device sleeps: treat as unknown
                        Log(L"hid battery %ls (%ls): raw=%lu [%ld..%ld] -> %d%%", key.c_str(), fd.name.c_str(), raw, v.LogicalMin, v.LogicalMax, pct);
                    } else fd.readFailed = true;
                }
            }
        }
        HidD_FreePreparsedData(pp); CloseHandle(q);
    }
    std::lock_guard<std::mutex> lk(g_mx); int64_t now = NowEpoch();
    for (auto& d : g_m.devs) if (d.src == S_HID) d.state = RX_NORX;   // not present unless found below
    for (auto& [key, fd] : found) {
        Dev& d = UpsertLocked(key); d.src = S_HID; d.name = fd.name.empty() ? L"USB device" : fd.name;
        auto k = kindOf.find(key); d.kind = k != kindOf.end() ? k->second : KindFromName(d.name); if (d.kind == K_OTHER) d.kind = KindFromName(d.name);
        d.wake = L"use it";
        if (fd.pct >= 0) { d.state = RX_OK; Val& v = d.v[SLOT_BAT]; v.pct = fd.pct; v.ts = now; v.src = 2; v.chg = false; d.lastConn = now; }
        else d.state = fd.readFailed ? RX_FAIL : RX_ASLEEP;
    }
    SaveStateLocked();
}

// ================================================================ dev fixture: deterministic synthetic devices covering every row state (no device I/O, nothing saved)
static void FixtureWork() {
    { std::lock_guard<std::mutex> lk(g_mx); g_m.gattBusy = true; }
    PostResult(); Sleep(600);
    std::lock_guard<std::mutex> lk(g_mx); int64_t now = NowEpoch(), yday = now - 26 * 3600;
    g_m.btOff = g_fixtureBtOff;
    if (g_fixtureEmpty) { g_m.gattBusy = false; g_m.enumDone = true; return; }
    auto dev = [&](const wchar_t* key, const wchar_t* name, Kind k, int src, bool conn, int state) -> Dev& {
        Dev& d = UpsertLocked(key); d.name = name; d.kind = k; d.src = src; d.connected = conn; d.state = state; d.lastConn = conn ? now : yday; return d; };
    auto val = [](Val& v, int pct, bool fresh, int64_t ts, bool chg = false) { v.pct = pct; v.src = fresh ? 2 : 0; v.ts = ts; v.chg = chg; };
    Dev& e = dev(L"fx:buds", L"EarFun Air Pro 4+", K_EARBUDS, S_BT, true, RX_OK); e.parts = true;
    val(e.v[SLOT_L], 82, true, now); val(e.v[SLOT_R], 79, true, now); val(e.v[SLOT_C], 12, true, now);
    Dev& m = dev(L"fx:mouse", L"ATK mouse", K_MOUSE, S_ATK, false, RX_ASLEEP); m.wake = L"move it"; val(m.v[SLOT_BAT], 11, false, now - 2 * 3600);
    Dev& k = dev(L"fx:kb", L"ATK V75X", K_KEYBOARD, S_ATK, false, RX_OK); val(k.v[SLOT_BAT], 64, true, now, true);
    Dev& h = dev(L"fx:hp", L"WH-1000XM5", K_HEADPHONES, S_BT, false, RX_IDLE); val(h.v[SLOT_BAT], 45, false, yday);
    static int runs = 0;
    if (++runs >= 3) {   // a device that turns up on a later read sorts above the others: focus must stay on its device, not its position
        Dev& a = dev(L"fx:late", L"AirPods Pro", K_EARBUDS, S_BT, true, RX_OK); a.parts = true;
        val(a.v[SLOT_L], 57, true, now); val(a.v[SLOT_R], 61, true, now);
    }
    if (g_fixtureMany) {
        Dev& a = dev(L"fx:m2", L"Logitech G Pro X Superlight 2 Lightspeed Wireless Gaming Mouse", K_MOUSE, S_HID, false, RX_OK); a.wake = L"use it"; val(a.v[SLOT_BAT], 73, true, now);
        Dev& b = dev(L"fx:pad", L"DualSense Wireless Controller", K_GAMEPAD, S_BT, true, RX_IDLE); val(b.v[SLOT_BAT], 100, true, now);
        Dev& c = dev(L"fx:qc", L"Bose QuietComfort Ultra", K_HEADPHONES, S_BT, true, RX_IDLE); val(c.v[SLOT_BAT], 0, true, now);
        Dev& d = dev(L"fx:kb2", L"Ünïcödé Tastatur — 日本語", K_KEYBOARD, S_BT, true, RX_IDLE); val(d.v[SLOT_BAT], 55, true, now);
        Dev& s = dev(L"fx:spk", L"JBL Flip 6", K_SPEAKER, S_BT, false, RX_IDLE); val(s.v[SLOT_BAT], 30, false, yday);
        Dev& w = dev(L"fx:watch", L"Galaxy Watch6", K_WATCH, S_BT, true, RX_IDLE); val(w.v[SLOT_BAT], 8, true, now);
        Dev& t = dev(L"fx:trk", L"Magic Trackpad", K_OTHER, S_BT, true, RX_IDLE); val(t.v[SLOT_BAT], 90, true, now);
        Dev& u = dev(L"fx:rx", L"USB receiver", K_OTHER, S_HID, false, RX_ASLEEP); u.wake = L"use it";
        Dev& g = dev(L"fx:hfp", L"Galaxy Buds2", K_EARBUDS, S_BT, true, RX_IDLE); val(g.v[SLOT_BAT], 66, true, now);   // earbuds Windows reports as one battery (HFP only)
        Dev& p = dev(L"fx:pb", L"Pixel Buds Pro 2", K_EARBUDS, S_BT, false, RX_IDLE); p.parts = true;
        val(p.v[SLOT_L], 40, false, yday); val(p.v[SLOT_R], 38, false, yday);
    }
    if (g_fixtureBtOff) for (auto& d : g_m.devs) if (d.src == S_BT) { d.connected = false; for (auto& v : d.v) v.src = 0; }   // nothing Bluetooth can be read
    g_m.gattBusy = false; g_m.enumDone = true;
}

static Job g_enumJob(EnumWork), g_gattJob(GattWork), g_mouseJob(MouseWork), g_kbJob(KbWork), g_hidJob(HidBatteryWork), g_fixJob(FixtureWork);
static bool EnumBusy() { return g_enumJob.busy.load(); }
static bool AnyBusy() { return g_enumJob.busy || g_gattJob.busy || g_mouseJob.busy || g_kbJob.busy || g_hidJob.busy || g_fixJob.busy; }
static ULONGLONG g_lastKick = 0;
// One read per open. A user Refresh always reads again: a job still running finishes and then runs once more (Kick's "again"),
// so a Refresh pressed while the first read is still in progress is never dropped; repeats within 1 s are one press (never a burst of device requests).
static bool KickAll(bool user = false) {
    ULONGLONG now = GetTickCount64();
    if (user && now - g_lastKick < 1000) return false;
    g_lastKick = now;
    { std::lock_guard<std::mutex> lk(g_mx); g_m.pending = true; }
    if (g_fixture) { Kick(g_fixJob); return true; }
    g_enumRunning = true; Kick(g_enumJob); Kick(g_gattJob); Kick(g_mouseJob); Kick(g_kbJob); Kick(g_hidJob);
    return true;
}
// Monitoring: receivers only (Bluetooth values arrive through the property watcher). No Bluetooth enumeration, GATT or advertisement scan.
static void BackgroundRead() {
    if (g_open.load() || AnyBusy()) return;
    g_bg = true; Log(L"monitor: background receiver read");
    if (g_fixture) { Kick(g_fixJob); return; }   // dev: exercises the notification logic with synthetic values
    Kick(g_mouseJob); Kick(g_kbJob); Kick(g_hidJob);
}

// ================================================================ presentation model: one source for paint, UIA and tooltip
struct Meter { std::wstring label; Val v; };
struct Row {
    std::wstring key; int id = 0;              // id: stable per device for this session (focus + UIA identity survive reordering)
    Kind kind; int src = S_BT; bool parts = false; std::wstring name, line1, lowLead, spoken; std::vector<Meter> meters;   // parts: Left/Right/Case columns; lowLead: "Case low" prefix of line1
    bool lowLeadFresh = false;
    bool low = false, fresh = false; std::wstring lowTip;   // fresh: read during this open (footer counts these)
};
static std::map<std::wstring, int> g_rowIds;   // UI thread only
static int RowId(const std::wstring& key) { auto it = g_rowIds.find(key); if (it != g_rowIds.end()) return it->second; int id = (int)g_rowIds.size() + 1; g_rowIds[key] = id; return id; }
static bool Fresh(const Val& v) { return v.src > 0; }
static bool Charging(const Val& v) { return v.pct >= 0 && v.chg && Fresh(v); }   // only from a reading taken during this open
static bool Low(const Val& v) { return v.pct >= 0 && v.pct <= g_set.low && !Charging(v); }
static std::wstring Pct(const Val& v) { return v.pct >= 0 ? std::to_wstring(v.pct) + L"%" : L"—"; }
static std::wstring Spoken(const Val& v) {
    if (v.pct < 0) return L"unknown";
    std::wstring s = std::to_wstring(v.pct) + L"%"; if (Low(v)) s += L", low"; if (Charging(v)) s += L", charging"; return s;
}
static int Rank(Kind k) { switch (k) { case K_EARBUDS: return 0; case K_HEADPHONES: return 1; case K_MOUSE: return 2; case K_KEYBOARD: return 3; case K_GAMEPAD: return 4; default: return 5; } }
static std::vector<Row> BuildRows(const Snap& s, bool forFlyout) {
    std::vector<Row> rows; int64_t now = NowEpoch(); const std::wstring dot = L" · ";
    auto recent = [&](int64_t t) { return t > 0 && now - t <= kWeek; };
    std::vector<const Dev*> ds; for (auto& d : s.devs) ds.push_back(&d);
    std::stable_sort(ds.begin(), ds.end(), [](const Dev* a, const Dev* b) { return Rank(a->kind) != Rank(b->kind) ? Rank(a->kind) < Rank(b->kind) : a->name < b->name; });
    for (const Dev* dp : ds) {
        const Dev& d = *dp; Row r; r.key = d.key; r.kind = d.kind; r.src = d.src; r.name = d.name;
        const bool btOff = d.src == S_BT && s.btOff;   // Bluetooth radio off: say why nothing new can be read
        if (d.parts) {
            const Val &L = d.v[SLOT_L], &R = d.v[SLOT_R], &C = d.v[SLOT_C];
            int64_t lrTs = std::max(L.ts, R.ts);
            if (!(d.connected || recent(std::max({d.lastConn, lrTs, C.ts})))) continue;
            bool lrFresh = Fresh(L) || Fresh(R); r.fresh = lrFresh;
            if (btOff) r.line1 = (lrTs > 0 ? L"Last read " + FmtWhen(lrTs) + dot : L"") + L"Bluetooth is off";
            else if (forFlyout && s.gattBusy && !lrFresh) r.line1 = L"Reading…";
            else if (lrFresh) r.line1 = std::wstring(d.connected ? L"Connected" : L"Case open") + (Fresh(C) ? L"" : dot + L"open the lid to read the case");
            else if (lrTs > 0) r.line1 = L"Last read " + FmtWhen(lrTs) + dot + L"open the case lid to refresh";
            else r.line1 = L"Open the case lid to refresh";
            r.meters = {{L"Left", L}, {L"Right", R}, {L"Case", C}}; r.parts = true;
            {   // low parts (the case counts: a flat case can't recharge the buds): text cue in the caption, the columns have no room
                std::vector<std::wstring> lows; for (auto& m : r.meters) if (Low(m.v)) lows.push_back(lows.empty() ? m.label : Lower(m.label));
                std::wstring list; for (size_t i = 0; i < lows.size(); i++) list += (i == 0 ? L"" : i + 1 == lows.size() ? L" and " : L", ") + lows[i];
                if (!list.empty()) { r.lowLead = list + L" low"; for (auto& m : r.meters) if (Low(m.v) && Fresh(m.v)) r.lowLeadFresh = true; r.line1 = r.lowLead + dot + r.line1; }
                std::wstring tip;
                for (auto& m : r.meters) if (Low(m.v)) tip += (tip.empty() ? L"" : L", ") + Lower(m.label) + L" " + Pct(m.v);
                if (!tip.empty()) { r.low = true; r.lowTip = r.name + L" " + tip + dot + L"read " + FmtTime(std::max(lrTs, C.ts)); }
            }
            r.spoken = r.name + L". Left " + Spoken(L) + L", right " + Spoken(R) + L", case " + Spoken(C) + L". " + r.line1;
            rows.push_back(r); continue;
        }
        const Val& v = d.v[SLOT_BAT]; r.fresh = Fresh(v);
        if (d.src == S_BT) {
            if (v.pct < 0 || !(d.connected || recent(d.lastConn))) continue;   // no empty rows, nothing older than a week
            if (btOff) r.line1 = (v.ts ? L"Last read " + FmtWhen(v.ts) + dot : L"") + L"Bluetooth is off";
            else r.line1 = d.connected ? (Charging(v) ? L"Connected" + dot + L"charging" : L"Connected") : (v.ts ? L"Last read " + FmtWhen(v.ts) + dot + L"not connected" : L"Not connected");
        } else {
            bool present = d.state != RX_NORX;
            if (!(present && (forFlyout ? (v.pct >= 0 || d.state != RX_IDLE) : v.pct >= 0)) && !recent(v.ts)) continue;
            if (v.pct < 0 && !present) continue;
            std::wstring last = v.ts ? L"last read " + FmtWhen(v.ts) : L"", Last = last.empty() ? L"" : L"L" + last.substr(1);
            std::wstring via = d.src == S_ATK ? L"2.4 GHz receiver" : L"USB receiver";
            switch (d.state) {
            case RX_OK: r.line1 = via + (Charging(v) ? dot + L"charging" : L""); break;
            case RX_ASLEEP: r.line1 = (Last.empty() ? L"Asleep" : Last) + dot + d.wake; break;
            case RX_NORX: r.line1 = Last.empty() ? L"Receiver unplugged" : Last + dot + L"receiver unplugged"; break;
            case RX_FAIL: r.line1 = L"Couldn’t read" + (last.empty() ? L"" : dot + last); break;
            default: r.line1 = forFlyout ? L"Reading…" : Last; break;
            }
        }
        r.meters = {{L"", v}};
        r.spoken = r.name + L". Battery " + Spoken(v) + L". " + r.line1;
        if (Low(v)) { r.low = true; r.lowTip = r.name + L" " + Pct(v) + dot + L"read " + FmtTime(v.ts); }
        rows.push_back(r);
    }
    for (auto& r : rows) {
        r.id = RowId(r.key);
        for (size_t p; (p = r.spoken.find(dot)) != std::wstring::npos;) r.spoken.replace(p, dot.size(), L", ");   // Narrator would read "·" aloud
    }
    return rows;
}

// ================================================================ theme (Fluent tokens; high contrast uses system colours)
struct Theme {
    bool dark = true, alpha = false, hc = false;
    G::Color content, footer, border, divider, text, text2, text3, accent, track, stale, crit, focusOuter, focusInner, btnHover, btnPress, btnGlyph;
    G::Color onAccent, strong;   // text/glyph on an accent fill (toggle knob, radio dot); strong control stroke (off toggle, empty radio)
};
static DWORD RegDword(const wchar_t* sub, const wchar_t* name, DWORD def) { DWORD v = def, sz = sizeof v; RegGetValueW(HKEY_CURRENT_USER, sub, name, RRF_RT_REG_DWORD, nullptr, &v, &sz); return v; }
static const wchar_t* kPers = L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize";
static G::Color Sys(int i, BYTE a = 255) { COLORREF c = GetSysColor(i); return G::Color(a, GetRValue(c), GetGValue(c), GetBValue(c)); }
static bool AccentFromPalette(bool dark, G::Color& out) {   // AccentPalette: 8 x RGBA; [1] = AccentLight2 (dark theme), [4] = AccentDark1 (light theme)
    BYTE p[32]; DWORD sz = sizeof p;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Accent", L"AccentPalette", RRF_RT_REG_BINARY, nullptr, p, &sz) != ERROR_SUCCESS || sz < 32) return false;
    int i = dark ? 1 : 4; out = G::Color(255, p[i * 4], p[i * 4 + 1], p[i * 4 + 2]); return true;
}
static Theme LoadTheme() {
    Theme t; HIGHCONTRASTW hc{sizeof hc}; SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof hc, &hc, 0);
    t.hc = (hc.dwFlags & HCF_HIGHCONTRASTON) != 0;
    if (t.hc) {
        t.dark = true; t.alpha = false;
        t.content = t.footer = Sys(COLOR_WINDOW); t.border = t.divider = t.text = t.text2 = t.text3 = t.track = t.focusOuter = Sys(COLOR_WINDOWTEXT);
        t.accent = t.crit = Sys(COLOR_HIGHLIGHT); t.stale = Sys(COLOR_GRAYTEXT); t.focusInner = Sys(COLOR_WINDOW);
        t.btnHover = t.btnPress = Sys(COLOR_HIGHLIGHT); t.btnGlyph = Sys(COLOR_WINDOWTEXT); t.onAccent = Sys(COLOR_HIGHLIGHTTEXT); t.strong = Sys(COLOR_WINDOWTEXT);
        return t;
    }
    t.dark = g_forceLight ? false : RegDword(kPers, L"SystemUsesLightTheme", 0) == 0;
    t.alpha = g_forceAlpha || RegDword(kPers, L"EnableTransparency", 1) != 0;
    if (t.dark) {
        // acrylic: a strong neutral tint keeps text >= 4.5:1 and the 1 px meter track visible over any wallpaper
        t.content = t.alpha ? G::Color(176, 40, 40, 40) : G::Color(255, 43, 43, 43);
        t.footer = t.alpha ? G::Color(204, 30, 30, 30) : G::Color(255, 32, 32, 32);
        t.border = G::Color(255, 64, 64, 64); t.divider = G::Color(255, 58, 58, 58);
        t.text = G::Color(255, 255, 255, 255); t.text2 = G::Color(255, 207, 207, 207); t.text3 = G::Color(255, 160, 160, 160);
        t.track = G::Color(255, 120, 120, 120); t.stale = G::Color(255, 160, 160, 160); t.crit = G::Color(255, 255, 153, 164);
        t.accent = G::Color(255, 96, 205, 255); t.focusOuter = G::Color(255, 255, 255, 255); t.focusInner = G::Color(255, 0, 0, 0);
        t.btnHover = G::Color(15, 255, 255, 255); t.btnPress = G::Color(10, 255, 255, 255); t.btnGlyph = t.text;
        t.onAccent = G::Color(255, 0, 0, 0); t.strong = G::Color(255, 154, 154, 154);   // Fluent dark: TextOnAccentFillColorPrimary, ControlStrongStrokeColorDefault
    } else {
        t.content = t.alpha ? G::Color(184, 249, 249, 249) : G::Color(255, 249, 249, 249);
        t.footer = t.alpha ? G::Color(204, 236, 236, 236) : G::Color(255, 238, 238, 238);
        t.border = G::Color(255, 212, 212, 212); t.divider = G::Color(255, 224, 224, 224);
        t.text = G::Color(255, 27, 27, 27); t.text2 = G::Color(255, 80, 80, 80); t.text3 = G::Color(255, 107, 107, 107);
        t.track = G::Color(255, 138, 138, 138); t.stale = G::Color(255, 120, 120, 120); t.crit = G::Color(255, 196, 43, 28);
        t.accent = G::Color(255, 0, 95, 184); t.focusOuter = G::Color(255, 0, 0, 0); t.focusInner = G::Color(255, 255, 255, 255);
        t.btnHover = G::Color(10, 0, 0, 0); t.btnPress = G::Color(6, 0, 0, 0); t.btnGlyph = t.text;
        t.onAccent = G::Color(255, 255, 255, 255); t.strong = G::Color(255, 134, 134, 134);   // Fluent light
    }
    AccentFromPalette(t.dark, t.accent);
    return t;
}
static bool AnimationsOn() { BOOL a = TRUE; SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &a, 0); return a != FALSE; }

// ================================================================ layout (DIP) - shared by paint, hit testing and UIA
// Text follows Windows "Text size" (g_ts): fonts, line boxes and row heights grow with it; icons and spacing stay put, as in Windows.
// The panel widens a little with large text (x1.5 at 225 %) so the earbud columns keep room for their labels.
static float PanelW() { return std::round(kBaseW * (1.f + 0.4f * (g_ts - 1.f))); }
static float MeterW() { return std::round(64.f * PanelW() / kBaseW); }
static const float kListPadV = 8.f;
static float NameH() { return 22.f * g_ts; }
static float CapH() { return 16.f * g_ts; }
static float RowHeight(const Row& r) { return r.parts ? 29.f + 63.f * g_ts : 22.f + 38.f * g_ts; }   // 92 / 60 at 100 %
static float EmptyH() { return 34.f + 42.f * g_ts + (g_ts > 1.4f ? 18.f * g_ts : 0.f); }   // body wraps to two lines at large text
static float FooterH() { return std::max(48.f, std::round(24.f + 16.f * g_ts)); }
static float g_maxH = 100000.f;   // panel height cap (DIP), set per open: 75 % of the work area; the list scrolls beyond it
// Row rects are in list-content coordinates (before scrolling); everything at or below viewH is the fixed footer.
struct LayoutOut {
    std::vector<G::RectF> rows; G::RectF footer, btnRefresh, btnSettings, btnOptions; float W = 0, h = 0, viewH = 0, contentH = 0;
    G::RectF sBack, sTitle, sWatch, sLevel, sStart, sOpt[4];   // Settings page (content coordinates)
};
static int g_view = 0;   // 0 = devices, 1 = Settings page (gear); UI thread only
static LayoutOut LayoutSettings() {   // Quick Settings sub-page anatomy: back + title, then plain rows (no cards)
    LayoutOut o; o.W = PanelW(); float y = kListPadV, rh = 22.f + 38.f * g_ts;
    o.sBack = G::RectF(12, y + 4, 32, 32); o.sTitle = G::RectF(52, y, o.W - 52 - kPad, 40); y += 44;
    o.sWatch = G::RectF(6, y, o.W - 12, rh); y += rh;
    float lh = 58.f + 38.f * g_ts, oy = y + 10 + 38.f * g_ts + 4, cw = (o.W - 2 * kPad) / 4;
    o.sLevel = G::RectF(6, y, o.W - 12, lh); for (int i = 0; i < 4; i++) o.sOpt[i] = G::RectF(kPad + i * cw, oy, cw, 32); y += lh;
    o.sStart = G::RectF(6, y, o.W - 12, rh); y += rh;
    y += kListPadV; o.contentH = y;
    float fh = FooterH(); o.viewH = std::round(std::max(std::min(y, 120.f), std::min(y, g_maxH - fh)));
    o.footer = G::RectF(0, o.viewH, o.W, fh);   // footer shows the version; no buttons on this page
    o.h = o.viewH + fh; return o;
}
static LayoutOut Layout(const std::vector<Row>& rows) {
    if (g_view == 1) return LayoutSettings();
    LayoutOut o; o.W = PanelW(); float y = kListPadV;
    if (rows.empty()) y += EmptyH();
    for (auto& r : rows) { float h = RowHeight(r); o.rows.push_back(G::RectF(6, y, o.W - 12, h)); y += h; }
    y += kListPadV; o.contentH = y;
    float fh = FooterH(), minView = std::min(y, kListPadV + 22.f + 38.f * g_ts);   // never smaller than one row
    o.viewH = std::round(std::max(minView, std::min(y, g_maxH - fh)));
    o.footer = G::RectF(0, o.viewH, o.W, fh);
    o.btnOptions = G::RectF(o.W - 8 - 32 - 4, o.viewH + std::round((fh - 32) / 2), 32, 32);   // BeforeEmpty settings (gear), rightmost as in Quick Settings
    o.btnSettings = G::RectF(o.btnOptions.X - 4 - 32, o.btnOptions.Y, 32, 32);
    o.btnRefresh = G::RectF(o.btnSettings.X - 4 - 32, o.btnSettings.Y, 32, 32);
    if (o.contentH > o.viewH) for (auto& r : o.rows) r.Width -= 4;   // keep focus rings clear of the scroll indicator
    o.h = o.viewH + fh; return o;
}
static float ScrollMax(const LayoutOut& L) { return std::max(0.f, L.contentH - L.viewH); }

// ================================================================ paint
// Element ids (focus, hover, UIA): device rows use Row::id (> 0); the footer is -1 Refresh, -2 Bluetooth settings, -3 status text.
enum { ID_NONE = 0, ID_REFRESH = -1, ID_SETTINGS = -2, ID_STATUS = -3, ID_OPTIONS = -4,   // ID_SETTINGS = Bluetooth settings; ID_OPTIONS = the gear (BeforeEmpty settings)
       ID_BACK = -10, ID_TITLE = -11, ID_TWATCH = -12, ID_TSTART = -13, ID_LVL0 = -20 };    // Settings page; ID_LVL0 - i = level option i (10/15/20/30 %)
static bool IsLevelId(int id) { return id <= ID_LVL0 && id > ID_LVL0 - 4; }
static bool g_startupOn = false;   // cached "Start with Windows" state for the Settings page (refreshed when the page opens / after a change)
struct UiState { int focus = ID_NONE; bool focusVisible = false; int hot = ID_NONE, pressed = ID_NONE; };
static UiState g_ui; static float g_scroll = 0.f;   // list scroll offset (DIP)
static std::wstring EmptyTitle(const Snap& s) { return s.btOff ? L"Bluetooth is off" : L"No recent devices"; }
static std::wstring EmptyBody(const Snap& s) { return s.btOff ? L"Turn it on to see your Bluetooth devices." : s.enumDone ? L"Devices used in the last 7 days appear here." : L"Looking for devices…"; }
// Footer status: honest about how many devices were actually read during this open.
static std::wstring StatusText(const Snap& s, const std::vector<Row>& rows) {
    if (s.pending) return L"Updating…";
    if (!s.updated || rows.empty()) return L"";
    int fresh = 0; for (auto& r : rows) if (r.fresh) fresh++;
    bool justNow = NowEpoch() - s.updated < 60; std::wstring when = justNow ? L"just now" : L"at " + FmtTime(s.updated);
    if (fresh == (int)rows.size()) return L"Updated " + when;
    if (fresh == 0) return justNow ? L"No new readings" : L"No new readings · checked " + FmtTime(s.updated);
    return L"Updated " + std::to_wstring(fresh) + L" of " + std::to_wstring(rows.size()) + L" " + when;
}
// Direct2D + DirectWrite: the same text stack Windows itself uses (GDI+ text is soft and fringes icon glyphs).
// Software render targets only: a hardware target loads the GPU driver (~45 MB private) and could wake the dGPU.
static ID2D1Factory* g_d2d = nullptr; static IDWriteFactory* g_dw = nullptr;
static bool InitD2D() {
    if (!g_d2d && FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &g_d2d))) return false;
    if (!g_dw && FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(&g_dw)))) return false;
    return true;
}
enum { TF_BODY, TF_STRONG, TF_CAP, TF_ICON16, TF_N };
static IDWriteTextFormat* g_tf[TF_N] = {}; static float g_tfScale = 0.f;
static IDWriteTextFormat* MakeFormat(const wchar_t* fam, const wchar_t* fallback, DWRITE_FONT_WEIGHT w, float size, bool trim) {
    IDWriteTextFormat* f = nullptr;
    IDWriteFontCollection* sys = nullptr; g_dw->GetSystemFontCollection(&sys); UINT32 idx = 0; BOOL exists = FALSE;
    if (sys) { sys->FindFamilyName(fam, &idx, &exists); sys->Release(); }
    wchar_t loc[LOCALE_NAME_MAX_LENGTH] = L"en-us"; GetUserDefaultLocaleName(loc, LOCALE_NAME_MAX_LENGTH);   // locale-correct glyph shaping
    g_dw->CreateTextFormat(exists ? fam : fallback, nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, loc, &f);
    if (!f) return nullptr;
    f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP); f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    if (trim) { IDWriteInlineObject* sign = nullptr; g_dw->CreateEllipsisTrimmingSign(f, &sign); DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0}; f->SetTrimming(&tr, sign); if (sign) sign->Release(); }
    return f;
}
static void InitFormats() {   // text formats follow the text-size factor; the footer's icon font does not
    if (g_tf[TF_BODY] && g_tfScale == g_ts) return;
    for (auto& f : g_tf) if (f) { f->Release(); f = nullptr; }
    g_tfScale = g_ts;
    g_tf[TF_BODY] = MakeFormat(L"Segoe UI Variable Text", L"Segoe UI", DWRITE_FONT_WEIGHT_NORMAL, 14 * g_ts, true);
    g_tf[TF_STRONG] = MakeFormat(L"Segoe UI Variable Text", L"Segoe UI", DWRITE_FONT_WEIGHT_SEMI_BOLD, 14 * g_ts, true);
    g_tf[TF_CAP] = MakeFormat(L"Segoe UI Variable Small", L"Segoe UI", DWRITE_FONT_WEIGHT_NORMAL, 12 * g_ts, true);
    g_tf[TF_ICON16] = MakeFormat(L"Segoe Fluent Icons", L"Segoe MDL2 Assets", DWRITE_FONT_WEIGHT_NORMAL, 16, false);
}
// ================================================================ icons: Lucide (ISC licence, see THIRD-PARTY-NOTICES) path data, drawn as Direct2D geometry
// 24-unit grid, 2-unit strokes, round caps/joins. rect/circle primitives are written as equivalent paths.
enum IconId { IC_HEADPHONES, IC_MOUSE, IC_KEYBOARD, IC_GAMEPAD, IC_SPEAKER, IC_PHONE, IC_WATCH, IC_BLUETOOTH, IC_PLUG, IC_REFRESH, IC_SETTINGS, IC_ZAP, IC_BATTERY, IC_TRAY16, IC_EARBUDS, IC_N };
static const char* kIconPaths[IC_N] = {
    "M3 14h3a2 2 0 0 1 2 2v3a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2v-7a9 9 0 0 1 18 0v7a2 2 0 0 1-2 2h-1a2 2 0 0 1-2-2v-3a2 2 0 0 1 2-2h3",                       // headphones
    "M12 2a7 7 0 0 1 7 7v6a7 7 0 0 1-14 0V9a7 7 0 0 1 7-7zM12 6v4",                                                                                  // mouse
    "M4 4h16a2 2 0 0 1 2 2v12a2 2 0 0 1-2 2H4a2 2 0 0 1-2-2V6a2 2 0 0 1 2-2zM10 8h.01M12 12h.01M14 8h.01M16 12h.01M18 8h.01M6 8h.01M7 16h10m-9-4h.01", // keyboard
    "M6 11h4M8 9v4m7-1h.01M18 10h.01m-.69-5H6.68a4 4 0 0 0-3.978 3.59l-.017.152C2.604 9.416 2 14.456 2 16a3 3 0 0 0 3 3c1 0 1.5-.5 2-1l1.414-1.414A2 2 0 0 1 9.828 16h4.344a2 2 0 0 1 1.414.586L17 18c.5.5 1 1 2 1a3 3 0 0 0 3-3c0-1.545-.604-6.584-.685-7.258q-.01-.075-.017-.151A4 4 0 0 0 17.32 5", // gamepad-2
    "M6 2h12a2 2 0 0 1 2 2v16a2 2 0 0 1-2 2H6a2 2 0 0 1-2-2V4a2 2 0 0 1 2-2zM12 6h.01M8 14a4 4 0 1 0 8 0a4 4 0 1 0-8 0M12 14h.01",               // speaker
    "M7 2h10a2 2 0 0 1 2 2v16a2 2 0 0 1-2 2H7a2 2 0 0 1-2-2V4a2 2 0 0 1 2-2zM12 18h.01",                                                             // smartphone
    "M12 10v2.2l1.6 1m2.53-5.54l-.81-4.05a2 2 0 0 0-2-1.61h-2.68a2 2 0 0 0-2 1.61l-.78 4.05m.02 8.7l.8 4a2 2 0 0 0 2 1.61h2.72a2 2 0 0 0 2-1.61l.81-4.05M6 12a6 6 0 1 0 12 0a6 6 0 1 0-12 0", // watch
    "m7 7l10 10l-5 5V2l5 5L7 17",                                                                                                                  // bluetooth
    "M12 22v-5m3-9V2m2 6a1 1 0 0 1 1 1v4a4 4 0 0 1-4 4h-4a4 4 0 0 1-4-4V9a1 1 0 0 1 1-1zM9 8V2",                                                   // plug (USB receivers)
    "M3 12a9 9 0 0 1 9-9a9.75 9.75 0 0 1 6.74 2.74L21 8M21 3v5h-5m5 4a9 9 0 0 1-9 9a9.75 9.75 0 0 1-6.74-2.74L3 16M8 16H3v5",                     // refresh-cw
    "M9.671 4.136a2.34 2.34 0 0 1 4.659 0a2.34 2.34 0 0 0 3.319 1.915a2.34 2.34 0 0 1 2.33 4.033a2.34 2.34 0 0 0 0 3.831a2.34 2.34 0 0 1-2.33 4.033a2.34 2.34 0 0 0-3.319 1.915a2.34 2.34 0 0 1-4.659 0a2.34 2.34 0 0 0-3.32-1.915a2.34 2.34 0 0 1-2.33-4.033a2.34 2.34 0 0 0 0-3.831A2.34 2.34 0 0 1 6.35 6.051a2.34 2.34 0 0 0 3.319-1.915M9 12a3 3 0 1 0 6 0a3 3 0 1 0-6 0", // settings
    "M4 14a1 1 0 0 1-.78-1.63l9.9-10.2a.5.5 0 0 1 .86.46l-1.92 6.02A1 1 0 0 0 13 10h7a1 1 0 0 1 .78 1.63l-9.9 10.2a.5.5 0 0 1-.86-.46l1.92-6.02A1 1 0 0 0 11 14z", // zap
    "M9 5h6a2 2 0 0 1 2 2v13a2 2 0 0 1-2 2H9a2 2 0 0 1-2-2V7a2 2 0 0 1 2-2zM10 2h4M10 18h4",                                                       // BeforeEmpty mark: portrait battery, one bar left (24 grid)
    "M6 3.5h4a1.5 1.5 0 0 1 1.5 1.5v8a1.5 1.5 0 0 1-1.5 1.5H6A1.5 1.5 0 0 1 4.5 13V5A1.5 1.5 0 0 1 6 3.5zM6.5 1.5h3M6.5 11.5h3v1h-3z",              // same mark hand-fitted to a 16 px grid (1 px strokes on pixel centres)
    "M7 4a4 4 0 0 0-1 7.87V19a1.5 1.5 0 0 0 3 0v-7.54A4 4 0 0 0 7 4zM17 4a4 4 0 0 1 1 7.87V19a1.5 1.5 0 0 1-3 0v-7.54A4 4 0 0 1 17 4z",                   // earbuds pair (original, Lucide style)
};
static const float kIconGrid[IC_N] = {24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 24, 16, 24};
static ID2D1PathGeometry* g_iconGeo[IC_N] = {}; static ID2D1StrokeStyle* g_iconStroke = nullptr;
// Minimal SVG path-data parser (M L H V C S Q T A Z, absolute + relative) into a hollow Direct2D path geometry.
static ID2D1PathGeometry* ParseSvgPath(const char* d) {
    ID2D1PathGeometry* geo = nullptr; if (FAILED(g_d2d->CreatePathGeometry(&geo))) return nullptr;
    ID2D1GeometrySink* sk = nullptr; if (FAILED(geo->Open(&sk))) { geo->Release(); return nullptr; }
    const char* p = d; char cmd = 0; float cx = 0, cy = 0, sx = 0, sy = 0, qx = 0, qy = 0; char last = 0; bool open = false;
    auto skip = [&] { while (*p == ' ' || *p == ',' || *p == '\n' || *p == '\t') p++; };
    auto num = [&](float& o) { skip(); char* e = nullptr; o = strtof(p, &e); if (e == p) return false; p = e; return true; };
    auto flag = [&](int& o) { skip(); if (*p == '0' || *p == '1') { o = *p - '0'; p++; return true; } return false; };
    auto ensure = [&] { if (!open) { sk->BeginFigure({cx, cy}, D2D1_FIGURE_BEGIN_HOLLOW); open = true; sx = cx; sy = cy; } };
    for (;;) {
        skip(); if (!*p) break;
        if (isalpha((unsigned char)*p)) cmd = *p++; else if (!cmd) break;
        bool rel = islower((unsigned char)cmd) != 0; char C = (char)toupper((unsigned char)cmd); float ox = rel ? cx : 0, oy = rel ? cy : 0;
        float a, b, c, e, f, g; int fa, fs; bool ok = true;
        switch (C) {
        case 'M': ok = num(a) && num(b); if (!ok) break; if (open) sk->EndFigure(D2D1_FIGURE_END_OPEN); cx = a + ox; cy = b + oy; open = false; ensure(); cmd = rel ? 'l' : 'L'; last = 'M'; break;
        case 'L': ok = num(a) && num(b); if (!ok) break; ensure(); cx = a + ox; cy = b + oy; sk->AddLine({cx, cy}); last = 'L'; break;
        case 'H': ok = num(a); if (!ok) break; ensure(); cx = a + ox; sk->AddLine({cx, cy}); last = 'L'; break;
        case 'V': ok = num(b); if (!ok) break; ensure(); cy = b + oy; sk->AddLine({cx, cy}); last = 'L'; break;
        case 'C': ok = num(a) && num(b) && num(c) && num(e) && num(f) && num(g); if (!ok) break; ensure();
            sk->AddBezier(D2D1::BezierSegment({a + ox, b + oy}, {c + ox, e + oy}, {f + ox, g + oy})); qx = c + ox; qy = e + oy; cx = f + ox; cy = g + oy; last = 'C'; break;
        case 'S': { ok = num(c) && num(e) && num(f) && num(g); if (!ok) break; ensure(); float x1 = last == 'C' ? 2 * cx - qx : cx, y1 = last == 'C' ? 2 * cy - qy : cy;
            sk->AddBezier(D2D1::BezierSegment({x1, y1}, {c + ox, e + oy}, {f + ox, g + oy})); qx = c + ox; qy = e + oy; cx = f + ox; cy = g + oy; last = 'C'; break; }
        case 'Q': ok = num(a) && num(b) && num(f) && num(g); if (!ok) break; ensure();
            sk->AddQuadraticBezier(D2D1::QuadraticBezierSegment({a + ox, b + oy}, {f + ox, g + oy})); qx = a + ox; qy = b + oy; cx = f + ox; cy = g + oy; last = 'Q'; break;
        case 'T': { ok = num(f) && num(g); if (!ok) break; ensure(); float x1 = last == 'Q' ? 2 * cx - qx : cx, y1 = last == 'Q' ? 2 * cy - qy : cy;
            sk->AddQuadraticBezier(D2D1::QuadraticBezierSegment({x1, y1}, {f + ox, g + oy})); qx = x1; qy = y1; cx = f + ox; cy = g + oy; last = 'Q'; break; }
        case 'A': ok = num(a) && num(b) && num(c) && flag(fa) && flag(fs) && num(f) && num(g); if (!ok) break; ensure(); cx = f + ox; cy = g + oy;
            sk->AddArc(D2D1::ArcSegment({cx, cy}, {a, b}, c, fs ? D2D1_SWEEP_DIRECTION_CLOCKWISE : D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, fa ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL)); last = 'A'; break;
        case 'Z': if (open) { sk->EndFigure(D2D1_FIGURE_END_CLOSED); open = false; } cx = sx; cy = sy; cmd = 0; last = 'Z'; break;
        default: ok = false;
        }
        if (!ok) break;
    }
    if (open) sk->EndFigure(D2D1_FIGURE_END_OPEN);
    sk->Close(); sk->Release(); return geo;
}
static void InitIcons() {
    if (g_iconStroke || !g_d2d) return;
    g_d2d->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND), nullptr, 0, &g_iconStroke);
    for (int i = 0; i < IC_N; i++) g_iconGeo[i] = ParseSvgPath(kIconPaths[i]);
}
// Draws icon `id` with its top-left at (x, y) and edge `size` (DIP); `stroke` is the absolute stroke width in DIP.
static void DrawIcon(ID2D1RenderTarget* rt, int id, float x, float y, float size, ID2D1Brush* br, float stroke) {
    if (id < 0 || id >= IC_N || !g_iconGeo[id]) return;
    D2D1_MATRIX_3X2_F old; rt->GetTransform(&old); float k = size / kIconGrid[id];
    rt->SetTransform(D2D1::Matrix3x2F::Scale(k, k) * D2D1::Matrix3x2F::Translation(x, y) * old);
    rt->DrawGeometry(g_iconGeo[id], br, stroke / k, g_iconStroke);
    rt->SetTransform(old);
}
static int IconFor(Kind k, int src) {
    switch (k) {
    case K_EARBUDS: return IC_EARBUDS; case K_HEADPHONES: return IC_HEADPHONES; case K_MOUSE: return IC_MOUSE; case K_KEYBOARD: return IC_KEYBOARD;
    case K_GAMEPAD: return IC_GAMEPAD; case K_SPEAKER: return IC_SPEAKER; case K_PHONE: return IC_PHONE; case K_WATCH: return IC_WATCH;
    default: return src == S_BT ? IC_BLUETOOTH : IC_PLUG;
    }
}

static D2D1_COLOR_F CF(const G::Color& c) { return D2D1::ColorF(c.GetR() / 255.f, c.GetG() / 255.f, c.GetB() / 255.f, c.GetA() / 255.f); }
// Coordinates are DIP: the render target's DPI is 96 * scale. px() snaps a DIP value to a device pixel.
static void Render(ID2D1RenderTarget* rt, float s, float H, const Snap& sn, const std::vector<Row>& rows, const LayoutOut& L, const Theme& t) {
    auto px = [&](float v) { return std::round(v * s) / s; }; const float one = 1.f / s; const float W = L.W, ts = g_ts;
    ID2D1SolidColorBrush* br = nullptr; if (FAILED(rt->CreateSolidColorBrush(CF(t.text), &br))) return;
    auto B = [&](const G::Color& c) { br->SetColor(CF(c)); return br; };
    const D2D1_TEXT_ANTIALIAS_MODE textAA = t.alpha ? D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE : D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE;
    rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt->Clear(t.alpha ? D2D1::ColorF(0, 0.f) : CF(t.content));
    if (t.alpha) rt->FillRectangle(D2D1::RectF(0, 0, W, L.footer.Y), B(t.content));
    rt->FillRectangle(D2D1::RectF(0, px(L.footer.Y), W, H), B(t.footer));
    rt->FillRectangle(D2D1::RectF(0, px(L.footer.Y), W, px(L.footer.Y) + one), B(t.divider));

    auto T = [&](const std::wstring& str, int fi, const G::Color& c, float x, float y, float w, float h, DWRITE_TEXT_ALIGNMENT al = DWRITE_TEXT_ALIGNMENT_LEADING) {
        IDWriteTextFormat* f = g_tf[fi]; if (!f || str.empty() || w <= 0) return; f->SetTextAlignment(al);
        rt->SetTextAntialiasMode(textAA);
        rt->DrawText(str.c_str(), (UINT32)str.size(), f, D2D1::RectF(px(x), y, px(x + w), y + h), B(c), D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };
    auto Meas = [&](const std::wstring& str, int fi) {
        IDWriteTextLayout* lay = nullptr; float w = 0;
        if (SUCCEEDED(g_dw->CreateTextLayout(str.c_str(), (UINT32)str.size(), g_tf[fi], 4000, 400, &lay))) { DWRITE_TEXT_METRICS m{}; lay->GetMetrics(&m); w = m.widthIncludingTrailingWhitespace; lay->Release(); }
        return w;
    };
    // Icon glyphs: grayscale AA + GDI-classic (hinted) glyph rendering, origin on whole pixels: crisp line icons.
    auto Icon = [&](const wchar_t* gl, int fi, float size, const G::Color& c, float cx, float cy) {
        IDWriteTextFormat* f = g_tf[fi]; if (!f) return; f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        float x = px(cx - size / 2), y = cy - size;
        rt->DrawText(gl, (UINT32)wcslen(gl), f, D2D1::RectF(x, y, x + size * 2, y + size * 2), B(c), D2D1_DRAW_TEXT_OPTIONS_NONE, DWRITE_MEASURING_MODE_GDI_CLASSIC);
    };
    // Fluent ProgressBar: 1 px track, 3 px rounded indicator. Accent = read this open; neutral = remembered; red = low (text cue beside the value).
    auto DrawMeter = [&](float x, float cy, float w, const Val& v) {
        float ty = std::floor(cy * s) / s;
        rt->FillRectangle(D2D1::RectF(px(x), ty, px(x + w), ty + one), B(t.track));
        if (v.pct <= 0) return;   // unknown or 0 %: track only (the value text says which)
        G::Color c = !Fresh(v) ? t.stale : Low(v) ? t.crit : t.accent;
        float ih = Fresh(v) ? 3.f : 2.f;   // remembered values: thinner bar as well as neutral colour
        float fw = std::max(ih, w * v.pct / 100.f), top = ty + one / 2 - ih / 2;
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(px(x), top, px(x) + fw, top + ih), ih / 2, ih / 2), B(c));
    };
    auto DrawValue = [&](const Val& v, float right, float y, float h, bool showLow) -> float {   // "76%" right-aligned; bolt and "Low" lead it
        std::wstring pt = Pct(v); G::Color c = v.pct < 0 || !Fresh(v) ? t.text3 : t.text;
        float vw = Meas(pt, TF_STRONG);
        T(pt, TF_STRONG, c, right - vw - 4, y, vw + 4, h, DWRITE_TEXT_ALIGNMENT_TRAILING);
        float lead = right - vw;
        if (Charging(v)) { float bs = std::round(12 * ts), bx = px(lead - std::round(4 * ts) - bs); DrawIcon(rt, IC_ZAP, bx, px(y + h / 2 - bs / 2), bs, B(c), std::max(1.f, std::round(1.25f * ts * s)) / s); lead = bx - std::round(2 * ts); }
        if (Low(v) && showLow) { float lw = Meas(L"Low", TF_CAP); float g = std::round(4 * ts); T(L"Low", TF_CAP, Fresh(v) ? t.crit : t.text2, lead - g - lw - 1, y + ts, lw + 1, h); lead -= g + lw; }
        return lead;   // left edge of the value cluster
    };

    // ---- list (scrolls; clipped above the footer)
    const float scroll = px(std::clamp(g_scroll, 0.f, ScrollMax(L)));
    rt->PushAxisAlignedClip(D2D1::RectF(0, 0, W, L.viewH), D2D1_ANTIALIAS_MODE_ALIASED);
    D2D1_MATRIX_3X2_F base; rt->GetTransform(&base); rt->SetTransform(D2D1::Matrix3x2F::Translation(0, -scroll) * base);
    const float textX = kPad + 24 + 12;
    auto Ring = [&](const G::RectF& rc, float r) {   // the shared two-tone focus ring
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(rc.X + 1, rc.Y + 1, rc.X + rc.Width - 1, rc.Y + rc.Height - 1), r, r), B(t.focusOuter), 2);
        rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(rc.X + 2 + one / 2, rc.Y + 2 + one / 2, rc.X + rc.Width - 2 - one / 2, rc.Y + rc.Height - 2 - one / 2), r - 1, r - 1), B(t.focusInner), one);
    };
    if (g_view == 1) {   // ---- Settings page
        auto Hover = [&](int id, const G::RectF& rc) { if (g_ui.hot == id || (g_ui.pressed == id && g_ui.hot == id)) rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(rc.X, rc.Y, rc.X + rc.Width, rc.Y + rc.Height), 4, 4), B(g_ui.pressed == id ? t.btnPress : t.btnHover)); };
        // back + title
        Hover(ID_BACK, L.sBack);
        Icon(GL_BACK, TF_ICON16, 16, t.hc && g_ui.hot == ID_BACK ? Sys(COLOR_HIGHLIGHTTEXT) : t.btnGlyph, L.sBack.X + 16, L.sBack.Y + 16);
        if (g_ui.focusVisible && g_ui.focus == ID_BACK) Ring(G::RectF(L.sBack.X - 2, L.sBack.Y - 2, 36, 36), 5);
        T(L"Settings", TF_STRONG, t.text, L.sTitle.X, L.sTitle.Y, L.sTitle.Width, L.sTitle.Height);
        // Fluent ToggleSwitch: 40x20 pill; off = strong stroke + knob, on = accent fill + knob on accent; knob grows on hover
        auto Switch = [&](float x, float cy, bool on, bool hot) {
            D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(D2D1::RectF(x, cy - 10, x + 40, cy + 10), 10, 10);
            float kr = hot ? 7.f : 6.f;
            if (on) { rt->FillRoundedRectangle(rr, B(t.accent)); rt->FillEllipse(D2D1::Ellipse({x + 30, cy}, kr, kr), B(t.onAccent)); }
            else { D2D1_ROUNDED_RECT ri = D2D1::RoundedRect(D2D1::RectF(x + one / 2, cy - 10 + one / 2, x + 40 - one / 2, cy + 10 - one / 2), 10, 10); rt->DrawRoundedRectangle(ri, B(t.strong), one); rt->FillEllipse(D2D1::Ellipse({x + 10, cy}, kr, kr), B(t.strong)); }
        };
        auto ToggleRow = [&](int id, const G::RectF& rc, const wchar_t* name, const wchar_t* cap, bool on) {
            Hover(id, rc); float sw = std::ceil(std::max(Meas(L"On", TF_BODY), Meas(L"Off", TF_BODY))) + 1, tw = W - kPad - 40 - 8 - sw - 12 - kPad;   // the state word is measured, never clipped
            T(name, TF_BODY, t.text, kPad, rc.Y + 10, tw, NameH());
            T(cap, TF_CAP, t.text2, kPad, rc.Y + 10 + NameH(), tw, CapH());
            T(on ? L"On" : L"Off", TF_BODY, t.text, W - kPad - 40 - 8 - sw, rc.Y, sw, rc.Height, DWRITE_TEXT_ALIGNMENT_TRAILING);   // state word, as Windows does
            Switch(px(W - kPad - 40), px(rc.Y + rc.Height / 2), on, g_ui.hot == id);
            if (g_ui.focusVisible && g_ui.focus == id) Ring(rc, 4);
        };
        ToggleRow(ID_TWATCH, L.sWatch, L"Low battery notifications", L"One alert per device when it runs low", g_set.watch);
        {   // Low battery level: Fluent RadioButtons, one row of four
            const G::RectF& rc = L.sLevel;
            T(L"Low battery level", TF_BODY, t.text, kPad, rc.Y + 10, W - 2 * kPad, NameH());
            T(L"Devices at or below this show as low", TF_CAP, t.text2, kPad, rc.Y + 10 + NameH(), W - 2 * kPad, CapH());
            for (int i = 0; i < 4; i++) {
                const G::RectF& o = L.sOpt[i]; int id = ID_LVL0 - i; bool sel = g_set.low == kLowChoices[i], hot = g_ui.hot == id;
                float cx = px(o.X + 10), cy = px(o.Y + o.Height / 2);
                if (sel) { rt->FillEllipse(D2D1::Ellipse({cx, cy}, 10, 10), B(t.accent)); float r = hot ? 5.f : 4.f; rt->FillEllipse(D2D1::Ellipse({cx, cy}, r, r), B(t.onAccent)); }
                else { if (hot) rt->FillEllipse(D2D1::Ellipse({cx, cy}, 10, 10), B(t.btnHover)); rt->DrawEllipse(D2D1::Ellipse({cx, cy}, 10 - one / 2, 10 - one / 2), B(t.strong), one); }
                wchar_t lb[8]; swprintf(lb, 8, L"%d%%", kLowChoices[i]);
                T(lb, TF_BODY, t.text, o.X + 28, o.Y, o.Width - 30, o.Height);
                if (g_ui.focusVisible && g_ui.focus == id) Ring(G::RectF(o.X - 4, o.Y, std::min(o.Width, 28 + Meas(lb, TF_BODY) + 10), o.Height), 4);
            }
        }
        ToggleRow(ID_TSTART, L.sStart, L"Start with Windows", L"Open BeforeEmpty when you sign in", g_startupOn);
    }
    if (g_view == 0 && rows.empty()) {
        float y = kListPadV, tw = W - 2 * kPad;
        T(EmptyTitle(sn), TF_STRONG, t.text, kPad, y + 14, tw, NameH());
        std::wstring body = EmptyBody(sn);
        if (g_tf[TF_CAP]) { g_tf[TF_CAP]->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP); g_tf[TF_CAP]->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR); }
        T(body, TF_CAP, t.text2, kPad, y + 14 + 24 * ts, tw, 40 * ts);
        if (g_tf[TF_CAP]) { g_tf[TF_CAP]->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP); g_tf[TF_CAP]->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER); }
    }
    for (size_t i = 0; i < rows.size() && g_view == 0; i++) {
        const Row& r = rows[i]; const G::RectF& rc = L.rows[i]; float y = rc.Y;
        if (y - scroll > L.viewH || y + rc.Height - scroll < 0) continue;   // off screen
        const int ic = IconFor(r.kind, r.src); const float stroke24 = std::max(1.f, std::round(1.75f * s)) / s;
        DrawIcon(rt, ic, px(kPad), px(y + 10 + 19 * ts - 11), 24, B(t.text), stroke24);   // centred on the name + caption block
        if (r.parts) {
            float tw = W - textX - kPad;
            T(r.name, TF_BODY, t.text, textX, y + 10, tw, NameH());
            if (r.lowLeadFresh && t.crit.GetValue() != t.text2.GetValue()) {   // "Case low · " in the critical colour, the rest as usual
                float lw = std::min(Meas(r.lowLead, TF_CAP), tw);
                T(r.lowLead, TF_CAP, t.crit, textX, y + 10 + NameH(), lw + 1, CapH());
                T(r.line1.substr(r.lowLead.size()), TF_CAP, t.text2, textX + lw, y + 10 + NameH(), tw - lw, CapH());
            } else T(r.line1, TF_CAP, t.text2, textX, y + 10 + NameH(), tw, CapH());
            float gap = 16, cw = (tw - 2 * gap) / 3, my = y + 16 + 38 * ts, lh = 20 * ts;
            for (int k = 0; k < 3; k++) {
                const Meter& m = r.meters[k]; float cx = textX + k * (cw + gap);
                float vl = DrawValue(m.v, cx + cw, my - 1, lh, false);
                T(m.label, TF_CAP, t.text2, cx, my - 1 + ts, std::max(0.f, vl - cx - std::round(4 * ts)), lh);   // label never runs under the value
                DrawMeter(cx, my + 25 * ts, cw, m.v);
            }
        } else {
            float rightX = W - kPad, mw = MeterW(), textW = W - textX - kPad - mw - 12;
            float vl = DrawValue(r.meters[0].v, rightX, y + 10, NameH(), true);
            T(r.name, TF_BODY, t.text, textX, y + 10, vl - 8 - textX, NameH());
            T(r.line1, TF_CAP, t.text2, textX, y + 10 + NameH(), textW, CapH());
            DrawMeter(rightX - mw, y + 10 + NameH() + 9 * ts, mw, r.meters[0].v);
        }
        if (g_ui.focusVisible && g_ui.focus == r.id) Ring(rc, 4);
    }
    rt->SetTransform(base); rt->PopAxisAlignedClip();
    if (ScrollMax(L) > 0) {   // Fluent's collapsed scroll indicator: a thin pill at the right edge, always shown while the list overflows
        float track = L.viewH - 8, th = std::max(24.f, track * L.viewH / L.contentH), ty = 4 + (track - th) * scroll / ScrollMax(L);
        rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(W - 6, ty, W - 4, ty + th), 1, 1), B(t.text3));
    }
    // ---- footer: status text + subtle icon buttons
    if (g_view == 1) T(std::wstring(L"BeforeEmpty ") + kVersion, TF_CAP, t.text2, kPad, L.footer.Y, W - 2 * kPad, L.footer.Height);
    else T(StatusText(sn, rows), TF_CAP, t.text2, kPad, L.footer.Y, L.btnRefresh.X - 8 - kPad, L.footer.Height);
    for (int id : {ID_REFRESH, ID_SETTINGS, ID_OPTIONS}) {
        if (g_view == 1) break;
        const G::RectF& b = id == ID_REFRESH ? L.btnRefresh : id == ID_SETTINGS ? L.btnSettings : L.btnOptions;
        bool hot = g_ui.hot == id, pressed = g_ui.pressed == id && hot;
        if (hot || pressed) rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(b.X, b.Y, b.X + b.Width, b.Y + b.Height), 4, 4), B(pressed ? t.btnPress : t.btnHover));
        G::Color gc = t.hc && (hot || pressed) ? Sys(COLOR_HIGHLIGHTTEXT) : (pressed ? t.text2 : t.btnGlyph);
        Icon(id == ID_REFRESH ? GL_REFRESH : id == ID_SETTINGS ? GL_BLUETOOTH : GL_SETTINGS, TF_ICON16, 16, gc, b.X + b.Width / 2, b.Y + b.Height / 2);
        if (g_ui.focusVisible && g_ui.focus == id) {
            rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(b.X - 1, b.Y - 1, b.X + b.Width + 1, b.Y + b.Height + 1), 5, 5), B(t.focusOuter), 2);
            rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(b.X + one / 2, b.Y + one / 2, b.X + b.Width - one / 2, b.Y + b.Height - one / 2), 4, 4), B(t.focusInner), one);
        }
    }
    rt->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(one / 2, one / 2, W - one / 2, H - one / 2), 8, 8), B(t.border), one);   // own 1 px border, over everything
    br->Release();
}

// ================================================================ flyout window
static Theme g_theme; static float g_scale = 1.f; static int g_edge = 3;  // taskbar edge: 0 left 1 top 2 right 3 bottom
static RECT g_anchor{}, g_work{}; static bool g_anim = false; static ULONGLONG g_animT0 = 0;
static std::mutex g_rmx; static std::vector<Row> g_rows; static LayoutOut g_layout;   // last painted rows (UIA + hit testing)
typedef HRESULT(WINAPI* GetDpiForMonitor_t)(HMONITOR, int, UINT*, UINT*);
static const double kAnimMs = 167.0;

static void SetDwm(HWND h, const Theme& t) {
    DWORD cp = 2; DwmSetWindowAttribute(h, DWMWA_WINDOW_CORNER_PREFERENCE, &cp, sizeof cp);
    BOOL dk = t.dark; DwmSetWindowAttribute(h, DWMWA_USE_IMMERSIVE_DARK_MODE_, &dk, sizeof dk);
    DWORD bc = 0xFFFFFFFE; DwmSetWindowAttribute(h, DWMWA_BORDER_COLOR_, &bc, sizeof bc);               // we draw our own 1 px border
    DWORD bt = t.alpha ? 3 : 1; DwmSetWindowAttribute(h, DWMWA_SYSTEMBACKDROP_TYPE_, &bt, sizeof bt);  // 3 = acrylic, 1 = none
    MARGINS m = t.alpha ? MARGINS{-1, -1, -1, -1} : MARGINS{0, 0, 0, 0}; DwmExtendFrameIntoClientArea(h, &m);
}
static RECT Target(int hpx, int wpx) {
    RECT r{}; int gap = (int)(12 * g_scale + 0.5f), cx = (g_anchor.left + g_anchor.right) / 2, cy = (g_anchor.top + g_anchor.bottom) / 2;
    auto clampx = [&](int x) { return std::max<int>(g_work.left + gap, std::min<int>(x, g_work.right - wpx - gap)); };
    auto clampy = [&](int y) { return std::max<int>(g_work.top + gap, std::min<int>(y, g_work.bottom - hpx - gap)); };
    switch (g_edge) {
    case 0: r.left = g_work.left + gap; r.top = clampy(cy - hpx / 2); break;
    case 1: r.left = clampx(cx - wpx / 2); r.top = g_work.top + gap; break;
    case 2: r.left = g_work.right - wpx - gap; r.top = clampy(cy - hpx / 2); break;
    default: r.left = clampx(cx - wpx / 2); r.top = g_work.bottom - hpx - gap; break;
    }
    r.right = r.left + wpx; r.bottom = r.top + hpx; return r;
}
static void UpdateTooltipRects();
static Snap SnapCopy() { std::lock_guard<std::mutex> lk(g_mx); Snap s = g_m; s.pending = s.pending && AnyBusy(); return s; }
static RECT g_target{}; static LARGE_INTEGER g_animQ0;
static double AnimT() { LARGE_INTEGER q; QueryPerformanceCounter(&q); return std::min(1.0, (q.QuadPart - g_animQ0.QuadPart) * 1000.0 / g_qpf.QuadPart / kAnimMs); }
static void ApplySize(bool relayout = true) {
    if (relayout || !g_target.right) {   // the animation only moves the window; layout is computed when data changes
        Snap sn = SnapCopy(); auto rows = BuildRows(sn, true); LayoutOut L = Layout(rows);
        g_target = Target((int)(L.h * g_scale + 0.5f), (int)(L.W * g_scale + 0.5f));
    }
    RECT r = g_target; int wpx = r.right - r.left, hpx = r.bottom - r.top;
    int off = 0; if (g_anim) off = (int)(std::pow(1 - AnimT(), 3) * 16 * g_scale);
    int dx = g_edge == 0 ? -off : g_edge == 2 ? off : 0, dy = g_edge == 1 ? -off : g_edge == 3 ? off : 0;
    SetWindowPos(g_fly, HWND_TOPMOST, r.left + dx, r.top + dy, wpx, hpx, SWP_NOACTIVATE);
}
static std::wstring g_status;   // footer status as painted (guarded by g_rmx; UIA reads it)
static void SyncRows(Snap& sn, std::vector<Row>& rows, LayoutOut& L) {   // the rows UIA, hit-testing and paint all see
    sn = SnapCopy(); rows = BuildRows(sn, true); L = Layout(rows);
    g_scroll = std::clamp(g_scroll, 0.f, ScrollMax(L));
    if (g_ui.focus > 0 && std::none_of(rows.begin(), rows.end(), [](const Row& r) { return r.id == g_ui.focus; }))   // focused device went away
        g_ui.focus = rows.empty() ? ID_REFRESH : rows.front().id;
    std::wstring st = g_view == 1 ? std::wstring(L"BeforeEmpty ") + kVersion : rows.empty() ? EmptyTitle(sn) + L". " + EmptyBody(sn) : StatusText(sn, rows);   // Narrator reads the empty state too
    { std::lock_guard<std::mutex> lk(g_rmx); g_rows = rows; g_layout = L; g_status = st; }
    UpdateTooltipRects();
}
static void FlyPaint(HWND h) {
    PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
    RECT rc; GetClientRect(h, &rc); int W = rc.right, H = rc.bottom;
    Snap sn; std::vector<Row> rows; LayoutOut L; SyncRows(sn, rows, L);
    if (W > 0 && H > 0 && InitD2D()) {
        InitFormats(); InitIcons();
        BITMAPINFO bi{}; bi.bmiHeader = {sizeof(BITMAPINFOHEADER), W, -H, 1, 32, BI_RGB}; void* bits = nullptr;
        HDC mdc = CreateCompatibleDC(dc); HBITMAP dib = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0); HGDIOBJ old = SelectObject(mdc, dib);
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, g_theme.alpha ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE), 96.f * g_scale, 96.f * g_scale);
        ID2D1DCRenderTarget* rt = nullptr;
        if (SUCCEEDED(g_d2d->CreateDCRenderTarget(&props, &rt))) {
            RECT rr{0, 0, W, H}; rt->BindDC(mdc, &rr); rt->BeginDraw();
            Render(rt, g_scale, H / g_scale, sn, rows, L, g_theme);
            rt->EndDraw(); rt->Release();
        }
        BitBlt(dc, 0, 0, W, H, mdc, 0, 0, SRCCOPY);
        SelectObject(mdc, old); DeleteObject(dib); DeleteDC(mdc);
    }
    EndPaint(h, &ps);
    if (!g_firstPaintLogged) { g_firstPaintLogged = true; LARGE_INTEGER q; QueryPerformanceCounter(&q); Log(L"first paint %.1f ms after open request", (q.QuadPart - g_qpOpen.QuadPart) * 1000.0 / g_qpf.QuadPart); }
}
static void StopAnim() {
    if (!g_anim) return; g_anim = false; KillTimer(g_fly, TIMER_ANIM);
    LONG ex = GetWindowLongW(g_fly, GWL_EXSTYLE); if (ex & WS_EX_LAYERED) SetWindowLongW(g_fly, GWL_EXSTYLE, ex & ~WS_EX_LAYERED);
}
static void CloseFlyout() {
    if (!g_open.exchange(false)) return; g_sticky = false; g_view = 0;
    StopWatcher(); StopAnim(); ShowWindow(g_fly, SW_HIDE); g_lastClose = GetTickCount64();
    g_ui = UiState{};
    { std::lock_guard<std::mutex> lk(g_mx); SaveStateLocked(); }
    { static auto ews = (BOOL(WINAPI*)(HANDLE))GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "K32EmptyWorkingSet"); if (ews) ews(GetCurrentProcess()); }
}

// ---------------------------------------------------------------- element geometry + focus (ids, never positions: rows can appear or reorder while reading)
static std::vector<int> FocusOrder() {
    if (g_view == 1) return {ID_BACK, ID_TWATCH, ID_LVL0, ID_LVL0 - 1, ID_LVL0 - 2, ID_LVL0 - 3, ID_TSTART};
    std::lock_guard<std::mutex> lk(g_rmx); std::vector<int> v; for (auto& r : g_rows) v.push_back(r.id); v.push_back(ID_REFRESH); v.push_back(ID_SETTINGS); v.push_back(ID_OPTIONS); return v;
}
static std::vector<int> UiaOrder() {
    if (g_view == 1) return {ID_BACK, ID_TITLE, ID_TWATCH, ID_LVL0, ID_LVL0 - 1, ID_LVL0 - 2, ID_LVL0 - 3, ID_TSTART, ID_STATUS};
    std::lock_guard<std::mutex> lk(g_rmx); std::vector<int> v; for (auto& r : g_rows) v.push_back(r.id); v.push_back(ID_STATUS); v.push_back(ID_REFRESH); v.push_back(ID_SETTINGS); v.push_back(ID_OPTIONS); return v;
}
static int RowIndexLocked(int id) { for (size_t i = 0; i < g_rows.size(); i++) if (g_rows[i].id == id) return (int)i; return -1; }
static bool ElemRectLocked(int id, G::RectF& out) {   // client DIP, scroll applied
    if (g_view == 1) {
        const LayoutOut& L = g_layout; G::RectF r;
        if (id == ID_BACK) r = L.sBack; else if (id == ID_TITLE) r = L.sTitle; else if (id == ID_TWATCH) r = L.sWatch; else if (id == ID_TSTART) r = L.sStart;
        else if (IsLevelId(id)) r = L.sOpt[ID_LVL0 - id];
        else if (id == ID_STATUS) { out = G::RectF(kPad, L.footer.Y, L.W - 2 * kPad, L.footer.Height); return true; }
        else return false;
        r.Y -= g_scroll; out = r; return true;
    }
    if (id == ID_REFRESH) { out = g_layout.btnRefresh; return true; }
    if (id == ID_SETTINGS) { out = g_layout.btnSettings; return true; }
    if (id == ID_OPTIONS) { out = g_layout.btnOptions; return true; }
    if (id == ID_STATUS && g_rows.empty()) { out = G::RectF(kPad, kListPadV, g_layout.W - 2 * kPad, EmptyH()); return true; }   // the empty-state message
    if (id == ID_STATUS) { out = G::RectF(kPad, g_layout.footer.Y, std::max(0.f, g_layout.btnRefresh.X - 8 - kPad), g_layout.footer.Height); return true; }
    int i = RowIndexLocked(id); if (i < 0) return false;
    out = g_layout.rows[i]; out.Y -= g_scroll; return true;
}
static void EnsureVisible(int id) {   // keyboard / Narrator focus scrolls its row fully into view
    std::lock_guard<std::mutex> lk(g_rmx); G::RectF r;
    if (g_view == 1) { if (!ElemRectLocked(id, r)) return; r.Y += g_scroll; }
    else { int i = RowIndexLocked(id); if (i < 0) return; r = g_layout.rows[i]; } float top = r.Y - kListPadV, bottom = r.Y + r.Height + kListPadV;
    if (top < g_scroll) g_scroll = top; else if (bottom > g_scroll + g_layout.viewH) g_scroll = bottom - g_layout.viewH;
    g_scroll = std::clamp(g_scroll, 0.f, ScrollMax(g_layout));
}
static int HitTest(float cx, float cy) {   // client px -> element id
    std::lock_guard<std::mutex> lk(g_rmx); float x = cx / g_scale, y = cy / g_scale;
    if (g_layout.btnRefresh.Contains(x, y)) return ID_REFRESH; if (g_layout.btnSettings.Contains(x, y)) return ID_SETTINGS; if (g_layout.btnOptions.Contains(x, y)) return ID_OPTIONS;
    if (y >= g_layout.viewH) return ID_NONE;
    if (g_view == 1) {
        const LayoutOut& L = g_layout; float cy = y + g_scroll;
        if (L.sBack.Contains(x, cy)) return ID_BACK; if (L.sWatch.Contains(x, cy)) return ID_TWATCH; if (L.sStart.Contains(x, cy)) return ID_TSTART;
        for (int i = 0; i < 4; i++) if (L.sOpt[i].Contains(x, cy)) return ID_LVL0 - i;
        return ID_NONE;
    }
    for (size_t i = 0; i < g_rows.size(); i++) if (g_layout.rows[i].Contains(x, y + g_scroll)) return g_rows[i].id;
    return ID_NONE;
}

// ---------------------------------------------------------------- UI Automation: rows = list items, then the status text and two buttons
static void Invoke(int id);
class Elem;
class RootProv : public IRawElementProviderSimple, public IRawElementProviderFragment, public IRawElementProviderFragmentRoot {
    LONG ref_ = 1;
public:
    HWND hwnd = nullptr;
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override { LONG r = InterlockedDecrement(&ref_); if (!r) delete this; return r; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** pp) override {
        if (id == __uuidof(IUnknown) || id == __uuidof(IRawElementProviderSimple)) *pp = static_cast<IRawElementProviderSimple*>(this);
        else if (id == __uuidof(IRawElementProviderFragment)) *pp = static_cast<IRawElementProviderFragment*>(this);
        else if (id == __uuidof(IRawElementProviderFragmentRoot)) *pp = static_cast<IRawElementProviderFragmentRoot*>(this);
        else { *pp = nullptr; return E_NOINTERFACE; }
        AddRef(); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_ProviderOptions(ProviderOptions* o) override { *o = (ProviderOptions)(ProviderOptions_ServerSideProvider | ProviderOptions_UseComThreading); return S_OK; }
    HRESULT STDMETHODCALLTYPE GetPatternProvider(PATTERNID, IUnknown** r) override { *r = nullptr; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetPropertyValue(PROPERTYID id, VARIANT* v) override {
        v->vt = VT_EMPTY;
        if (id == UIA_NamePropertyId) { v->vt = VT_BSTR; v->bstrVal = SysAllocString(L"BeforeEmpty"); }
        else if (id == UIA_ControlTypePropertyId) { v->vt = VT_I4; v->lVal = UIA_PaneControlTypeId; }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_HostRawElementProvider(IRawElementProviderSimple** r) override { return UiaHostProviderFromHwnd(hwnd, r); }
    HRESULT STDMETHODCALLTYPE Navigate(NavigateDirection d, IRawElementProviderFragment** r) override;
    HRESULT STDMETHODCALLTYPE GetRuntimeId(SAFEARRAY** r) override { *r = nullptr; return S_OK; }
    HRESULT STDMETHODCALLTYPE get_BoundingRectangle(UiaRect* r) override { *r = UiaRect{0, 0, 0, 0}; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetEmbeddedFragmentRoots(SAFEARRAY** r) override { *r = nullptr; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetFocus() override { ::SetFocus(hwnd); return S_OK; }
    HRESULT STDMETHODCALLTYPE get_FragmentRoot(IRawElementProviderFragmentRoot** r) override { *r = this; AddRef(); return S_OK; }
    HRESULT STDMETHODCALLTYPE ElementProviderFromPoint(double x, double y, IRawElementProviderFragment** r) override;
    HRESULT STDMETHODCALLTYPE GetFocus(IRawElementProviderFragment** r) override;
};
static RootProv* g_root = nullptr;
static const HRESULT kNotAvailable = (HRESULT)0x80040201;   // UIA_E_ELEMENTNOTAVAILABLE
class Elem : public IRawElementProviderSimple, public IRawElementProviderFragment, public IInvokeProvider, public IToggleProvider, public ISelectionItemProvider {
    LONG ref_ = 1;
public:
    int id;   // Row::id, or ID_REFRESH / ID_SETTINGS / ID_OPTIONS / ID_STATUS
    explicit Elem(int i) : id(i) {}
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref_); }
    ULONG STDMETHODCALLTYPE Release() override { LONG r = InterlockedDecrement(&ref_); if (!r) delete this; return r; }
    bool IsButton() const { return id == ID_REFRESH || id == ID_SETTINGS || id == ID_OPTIONS || id == ID_BACK; }
    bool IsToggle() const { return id == ID_TWATCH || id == ID_TSTART; }
    bool IsRadio() const { return IsLevelId(id); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** pp) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IRawElementProviderSimple)) *pp = static_cast<IRawElementProviderSimple*>(this);
        else if (iid == __uuidof(IRawElementProviderFragment)) *pp = static_cast<IRawElementProviderFragment*>(this);
        else if (iid == __uuidof(IInvokeProvider) && IsButton()) *pp = static_cast<IInvokeProvider*>(this);
        else if (iid == __uuidof(IToggleProvider) && IsToggle()) *pp = static_cast<IToggleProvider*>(this);
        else if (iid == __uuidof(ISelectionItemProvider) && IsRadio()) *pp = static_cast<ISelectionItemProvider*>(this);
        else { *pp = nullptr; return E_NOINTERFACE; }
        AddRef(); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_ProviderOptions(ProviderOptions* o) override { *o = (ProviderOptions)(ProviderOptions_ServerSideProvider | ProviderOptions_UseComThreading); return S_OK; }
    HRESULT STDMETHODCALLTYPE GetPatternProvider(PATTERNID p, IUnknown** r) override {
        *r = nullptr;
        if (p == UIA_InvokePatternId && IsButton()) *r = static_cast<IInvokeProvider*>(this);
        else if (p == UIA_TogglePatternId && IsToggle()) *r = static_cast<IToggleProvider*>(this);
        else if (p == UIA_SelectionItemPatternId && IsRadio()) *r = static_cast<ISelectionItemProvider*>(this);
        if (*r) AddRef(); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPropertyValue(PROPERTYID pid, VARIANT* v) override {
        v->vt = VT_EMPTY; std::lock_guard<std::mutex> lk(g_rmx);
        int ri = id > 0 ? RowIndexLocked(id) : -1; if (id > 0 && ri < 0) return kNotAvailable;
        bool row = id > 0, status = id == ID_STATUS, refresh = id == ID_REFRESH, options = id == ID_OPTIONS;
        auto str = [&](const std::wstring& s) { v->vt = VT_BSTR; v->bstrVal = SysAllocString(s.c_str()); };
        auto boolean = [&](bool b) { v->vt = VT_BOOL; v->boolVal = b ? VARIANT_TRUE : VARIANT_FALSE; };
        auto i4 = [&](int n) { v->vt = VT_I4; v->lVal = n; };
        if (g_view == 1 && id < 0) {   // Settings page elements
            int li = IsRadio() ? ID_LVL0 - id : -1; wchar_t lb[16] = L""; if (li >= 0) swprintf(lb, 16, L"%d%%", kLowChoices[li]);
            const wchar_t* name = id == ID_BACK ? L"Back" : id == ID_TITLE ? L"Settings" : id == ID_TWATCH ? L"Low battery notifications" : id == ID_TSTART ? L"Start with Windows" : id == ID_STATUS ? g_status.c_str() : lb;
            switch (pid) {
            case UIA_NamePropertyId: str(name); break;
            case UIA_ControlTypePropertyId: i4(IsRadio() ? UIA_RadioButtonControlTypeId : (id == ID_TITLE || id == ID_STATUS) ? UIA_TextControlTypeId : UIA_ButtonControlTypeId); break;
            case UIA_AutomationIdPropertyId: str(id == ID_BACK ? L"Back" : id == ID_TITLE ? L"Title" : id == ID_TWATCH ? L"LowBatteryNotifications" : id == ID_TSTART ? L"StartWithWindows" : id == ID_STATUS ? L"Version" : std::wstring(L"LowBatteryLevel") + std::to_wstring(kLowChoices[li])); break;
            case UIA_IsKeyboardFocusablePropertyId: boolean(id != ID_TITLE && id != ID_STATUS); break;
            case UIA_HasKeyboardFocusPropertyId: boolean(g_ui.focus == id && GetFocus() == g_fly); break;
            case UIA_HeadingLevelPropertyId: if (id == ID_TITLE) i4(80051 /*HeadingLevel1*/); break;
            case UIA_HelpTextPropertyId: str(id == ID_TWATCH ? L"One alert per device when it runs low" : id == ID_TSTART ? L"Open BeforeEmpty when you sign in" : IsRadio() ? L"Low battery level. Devices at or below this show as low" : L""); break;
            case UIA_PositionInSetPropertyId: if (IsRadio()) i4(li + 1); break;
            case UIA_SizeOfSetPropertyId: if (IsRadio()) i4(4); break;
            case UIA_IsOffscreenPropertyId: boolean(false); break;
            }
            return S_OK;
        }
        switch (pid) {
        case UIA_NamePropertyId: str(row ? g_rows[ri].spoken : status ? g_status : refresh ? L"Refresh" : options ? L"BeforeEmpty settings" : L"Bluetooth & devices settings"); break;
        case UIA_ControlTypePropertyId: i4(row ? UIA_ListItemControlTypeId : status ? UIA_TextControlTypeId : UIA_ButtonControlTypeId); break;
        case UIA_AutomationIdPropertyId: str(row ? L"Device" + std::to_wstring(id) : status ? L"Status" : refresh ? L"Refresh" : options ? L"AppSettings" : L"BluetoothSettings"); break;
        case UIA_IsKeyboardFocusablePropertyId: boolean(!status); break;
        case UIA_HasKeyboardFocusPropertyId: boolean(!status && g_ui.focus == id && GetFocus() == g_fly); break;
        case UIA_IsOffscreenPropertyId: if (row) { const G::RectF& r = g_layout.rows[ri]; boolean(r.Y + r.Height - g_scroll <= 0 || r.Y - g_scroll >= g_layout.viewH); } else boolean(false); break;
        case UIA_PositionInSetPropertyId: if (row) i4(ri + 1); break;
        case UIA_SizeOfSetPropertyId: if (row) i4((int)g_rows.size()); break;
        case UIA_HelpTextPropertyId: if (IsButton()) str(refresh ? L"Read all devices again" : options ? L"Low battery notifications, low battery level, start with Windows" : L"Open Bluetooth & devices in Settings"); break;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_HostRawElementProvider(IRawElementProviderSimple** r) override { *r = nullptr; return S_OK; }
    HRESULT STDMETHODCALLTYPE Navigate(NavigateDirection d, IRawElementProviderFragment** r) override {
        *r = nullptr;
        if (d == NavigateDirection_Parent) { *r = g_root; g_root->AddRef(); return S_OK; }
        auto o = UiaOrder(); auto it = std::find(o.begin(), o.end(), id); if (it == o.end()) return S_OK;
        if (d == NavigateDirection_NextSibling && it + 1 != o.end()) *r = new Elem(*(it + 1));
        else if (d == NavigateDirection_PreviousSibling && it != o.begin()) *r = new Elem(*(it - 1));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetRuntimeId(SAFEARRAY** r) override {
        *r = SafeArrayCreateVector(VT_I4, 0, 2); if (!*r) return E_OUTOFMEMORY;
        LONG i0 = 0, i1 = 1, a = UiaAppendRuntimeId, b = id < 0 ? 1000 - id : id; SafeArrayPutElement(*r, &i0, &a); SafeArrayPutElement(*r, &i1, &b); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_BoundingRectangle(UiaRect* r) override {
        G::RectF rc; { std::lock_guard<std::mutex> lk(g_rmx); if (!ElemRectLocked(id, rc)) return kNotAvailable;
            if (id > 0 || (g_view == 1 && id != ID_STATUS)) { float t = std::max(rc.Y, 0.f), b = std::min(rc.Y + rc.Height, g_layout.viewH); rc.Y = t; rc.Height = std::max(0.f, b - t); } }   // visible part only
        POINT p{0, 0}; ClientToScreen(g_fly, &p);
        *r = UiaRect{p.x + rc.X * g_scale, p.y + rc.Y * g_scale, rc.Width * g_scale, rc.Height * g_scale}; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetEmbeddedFragmentRoots(SAFEARRAY** r) override { *r = nullptr; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetFocus() override;
    HRESULT STDMETHODCALLTYPE get_FragmentRoot(IRawElementProviderFragmentRoot** r) override { *r = g_root; g_root->AddRef(); return S_OK; }
    HRESULT STDMETHODCALLTYPE Invoke() override { if (!IsButton() || !g_open) return kNotAvailable; ::Invoke(id); return S_OK; }
    // IToggleProvider
    HRESULT STDMETHODCALLTYPE Toggle() override { if (!IsToggle() || !g_open || g_view != 1) return kNotAvailable; ::Invoke(id); return S_OK; }
    HRESULT STDMETHODCALLTYPE get_ToggleState(ToggleState* st) override { *st = (id == ID_TWATCH ? g_set.watch : g_startupOn) ? ToggleState_On : ToggleState_Off; return S_OK; }
    // ISelectionItemProvider (one choice of four)
    HRESULT STDMETHODCALLTYPE Select() override { if (!IsRadio() || !g_open || g_view != 1) return kNotAvailable; ::Invoke(id); return S_OK; }
    HRESULT STDMETHODCALLTYPE AddToSelection() override { return Select(); }
    HRESULT STDMETHODCALLTYPE RemoveFromSelection() override { return (HRESULT)0x80131509; }   // UIA_E_INVALIDOPERATION: one level is always selected
    HRESULT STDMETHODCALLTYPE get_IsSelected(BOOL* sel) override { *sel = IsRadio() && g_set.low == kLowChoices[ID_LVL0 - id]; return S_OK; }
    HRESULT STDMETHODCALLTYPE get_SelectionContainer(IRawElementProviderSimple** r) override { *r = nullptr; return S_OK; }
};
HRESULT RootProv::Navigate(NavigateDirection d, IRawElementProviderFragment** r) {
    *r = nullptr; auto o = UiaOrder();
    if (d == NavigateDirection_FirstChild) *r = new Elem(o.front()); else if (d == NavigateDirection_LastChild) *r = new Elem(o.back());
    return S_OK;
}
HRESULT RootProv::ElementProviderFromPoint(double x, double y, IRawElementProviderFragment** r) {
    POINT p{(LONG)x, (LONG)y}; ScreenToClient(g_fly, &p); int id = HitTest((float)p.x, (float)p.y);
    if (id == ID_NONE) { std::lock_guard<std::mutex> lk(g_rmx); G::RectF s; ElemRectLocked(ID_STATUS, s); if (s.Contains(p.x / g_scale, p.y / g_scale)) id = ID_STATUS; }
    if (id != ID_NONE) *r = new Elem(id); else { *r = this; AddRef(); }
    return S_OK;
}
HRESULT RootProv::GetFocus(IRawElementProviderFragment** r) { *r = g_ui.focus != ID_NONE ? new Elem(g_ui.focus) : nullptr; return S_OK; }
static void RaiseFocus() { if (g_ui.focus == ID_NONE || !UiaClientsAreListening()) return; Elem* e = new Elem(g_ui.focus); UiaRaiseAutomationEvent(e, UIA_AutomationFocusChangedEventId); e->Release(); }
static void SetUiFocus(int id) { g_ui.focus = id; g_ui.focusVisible = true; EnsureVisible(id); InvalidateRect(g_fly, nullptr, FALSE); RaiseFocus(); }
HRESULT Elem::SetFocus() {
    if (!g_open) return kNotAvailable;
    if (id == ID_STATUS) return S_OK;
    { std::lock_guard<std::mutex> lk(g_rmx); G::RectF rc; if (!ElemRectLocked(id, rc)) return kNotAvailable; }
    ::SetFocus(g_fly); SetUiFocus(id); return S_OK;
}
static void RaiseChildrenChanged() {
    static std::vector<int> last; std::vector<int> now = UiaOrder(); if (now == last) return; last = now;
    if (g_root && UiaClientsAreListening()) UiaRaiseStructureChangedEvent(g_root, StructureChangeType_ChildrenInvalidated, nullptr, 0);
}
// Narrator: one short announcement when a read finishes (UiaRaiseNotificationEvent, Windows 10 1709+; resolved at runtime).
static void Announce(const std::wstring& text) {
    if (text.empty() || !g_root || !UiaClientsAreListening()) return;
    typedef HRESULT(WINAPI* Fn)(IRawElementProviderSimple*, int, int, BSTR, BSTR);
    static Fn fn = (Fn)GetProcAddress(LoadLibraryW(L"UIAutomationCore.dll"), "UiaRaiseNotificationEvent");
    if (!fn) return;
    BSTR a = SysAllocString(text.c_str()), b = SysAllocString(L"BeforeEmpty.ReadFinished");
    fn(g_root, 2 /*NotificationKind_ActionCompleted*/, 3 /*NotificationProcessing_MostRecent*/, a, b);
    SysFreeString(a); SysFreeString(b);
}

static HWND g_tt = nullptr;
static void EnsureTooltips(const Theme& t) {
    if (!g_tt) {
        ACTCTXW ac{sizeof ac}; wchar_t sys[MAX_PATH]; GetSystemDirectoryW(sys, MAX_PATH);
        ac.dwFlags = ACTCTX_FLAG_RESOURCE_NAME_VALID | ACTCTX_FLAG_ASSEMBLY_DIRECTORY_VALID; ac.lpSource = L"shell32.dll"; ac.lpAssemblyDirectory = sys; ac.lpResourceName = MAKEINTRESOURCEW(124);
        HMODULE k32 = GetModuleHandleW(L"kernel32.dll");   // resolved at runtime (the MinGW import lib lacks these)
        auto pCreate = (HANDLE(WINAPI*)(PCACTCTXW))GetProcAddress(k32, "CreateActCtxW");
        auto pActivate = (BOOL(WINAPI*)(HANDLE, ULONG_PTR*))GetProcAddress(k32, "ActivateActCtx");
        auto pDeactivate = (BOOL(WINAPI*)(DWORD, ULONG_PTR))GetProcAddress(k32, "DeactivateActCtx");
        HANDLE ctx = pCreate ? pCreate(&ac) : INVALID_HANDLE_VALUE; ULONG_PTR cookie = 0; bool act = ctx != INVALID_HANDLE_VALUE && pActivate && pActivate(ctx, &cookie);
        INITCOMMONCONTROLSEX ic{sizeof ic, ICC_WIN95_CLASSES}; InitCommonControlsEx(&ic);
        g_tt = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP, 0, 0, 0, 0, g_fly, nullptr, g_hi, nullptr);
        const wchar_t* tips[3] = {L"Refresh", L"Bluetooth & devices settings", L"BeforeEmpty settings"};
        for (UINT id = 1; id <= 3; id++) { TTTOOLINFOW ti{}; ti.cbSize = sizeof ti; ti.uFlags = TTF_SUBCLASS; ti.hwnd = g_fly; ti.uId = id; ti.lpszText = (LPWSTR)tips[id - 1]; SendMessageW(g_tt, TTM_ADDTOOLW, 0, (LPARAM)&ti); }
        if (act && pDeactivate) pDeactivate(0, cookie);
        auto pRelease = (void(WINAPI*)(HANDLE))GetProcAddress(k32, "ReleaseActCtx"); if (ctx != INVALID_HANDLE_VALUE && pRelease) pRelease(ctx);
    }
    if (!g_tt) return;
    SetWindowTheme(g_tt, t.dark && !t.hc ? L"DarkMode_Explorer" : nullptr, nullptr);
}
static void UpdateTooltipRects() {
    if (!g_tt) return; std::lock_guard<std::mutex> lk(g_rmx);
    const G::RectF* b[3] = {&g_layout.btnRefresh, &g_layout.btnSettings, &g_layout.btnOptions};
    for (UINT id = 1; id <= 3; id++) { const G::RectF& r = *b[id - 1]; TTTOOLINFOW ti{}; ti.cbSize = sizeof ti; ti.hwnd = g_fly; ti.uId = id;
        ti.rect = RECT{(LONG)(r.X * g_scale), (LONG)(r.Y * g_scale), (LONG)((r.X + r.Width) * g_scale), (LONG)((r.Y + r.Height) * g_scale)}; SendMessageW(g_tt, TTM_NEWTOOLRECTW, 0, (LPARAM)&ti); }
}
static void OpenSettings() { CloseFlyout(); ShellExecuteW(nullptr, L"open", L"ms-settings:bluetooth", nullptr, nullptr, SW_SHOWNORMAL); }
static bool StartsWithWindows();
static void SetView(int v, bool byKeyboard) {   // the gear swaps the panel content to Settings; Back (or Esc) returns
    if (v == g_view) return;
    g_view = v; g_scroll = 0; g_ui.hot = g_ui.pressed = ID_NONE;
    if (v == 1) g_startupOn = StartsWithWindows();
    ApplySize(); Snap sn; std::vector<Row> rows; LayoutOut L; SyncRows(sn, rows, L);
    g_ui.focus = v == 1 ? (byKeyboard ? ID_TWATCH : ID_NONE) : (byKeyboard ? ID_OPTIONS : ID_NONE); g_ui.focusVisible = byKeyboard;
    InvalidateRect(g_fly, nullptr, FALSE); RaiseChildrenChanged(); RaiseFocus();
}
static void RaiseToggleChanged(int id, bool was) {   // Narrator hears "on" / "off" after Space or a click
    if (!UiaClientsAreListening()) return; Elem* e = new Elem(id); VARIANT a{}, b{}; a.vt = b.vt = VT_I4; a.lVal = was ? ToggleState_On : ToggleState_Off; b.lVal = was ? ToggleState_Off : ToggleState_On;
    UiaRaiseAutomationPropertyChangedEvent(e, UIA_ToggleToggleStatePropertyId, a, b); e->Release();
}
static void Invoke(int id) {
    if (id == ID_REFRESH) { KickAll(true); InvalidateRect(g_fly, nullptr, FALSE); }
    else if (id == ID_SETTINGS) OpenSettings();
    else if (id == ID_OPTIONS) SetView(1, g_ui.focusVisible);
    else if (id == ID_BACK) SetView(0, g_ui.focusVisible);
    else if (id == ID_TWATCH) { bool was = g_set.watch; SendMessageW(g_msg, WM_COMMAND, IDM_WATCH, 0); RaiseToggleChanged(id, was); }
    else if (id == ID_TSTART) { bool was = g_startupOn; SendMessageW(g_msg, WM_COMMAND, IDM_STARTUP, 0); g_startupOn = StartsWithWindows(); RaiseToggleChanged(id, was); }
    else if (IsLevelId(id)) {
        SendMessageW(g_msg, WM_COMMAND, IDM_LOW0 + (ID_LVL0 - id), 0);
        if (UiaClientsAreListening()) { Elem* e = new Elem(id); UiaRaiseAutomationEvent(e, UIA_SelectionItem_ElementSelectedEventId); e->Release(); }
    }
    if (g_view == 1) InvalidateRect(g_fly, nullptr, FALSE);
}
static void MoveFocus(int delta) {   // delta: +-1 step, +-2 first / last
    auto o = FocusOrder(); int n = (int)o.size(); auto it = std::find(o.begin(), o.end(), g_ui.focus);
    int i = delta == 2 ? 0 : delta == -2 ? n - 1 : it == o.end() ? (delta > 0 ? 0 : n - 1) : ((int)(it - o.begin()) + delta + n) % n;
    SetUiFocus(o[i]);
}

static LRESULT CALLBACK FlyProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_PAINT: FlyPaint(h); return 0;
    case WM_ERASEBKGND: return 1;
    case WM_MOUSEACTIVATE: return MA_ACTIVATE;
    case WM_GETOBJECT: if ((LONG)l == UiaRootObjectId && g_root) return UiaReturnRawElementProvider(h, w, l, g_root); break;
    case WM_KEYDOWN:
        switch (w) {
        case VK_ESCAPE: if (g_view == 1) SetView(0, true); else CloseFlyout(); return 0;   // Esc steps back out of Settings first
        case VK_BACK: if (g_view == 1) { SetView(0, true); return 0; } break;
        case VK_TAB: MoveFocus(GetKeyState(VK_SHIFT) < 0 ? -1 : 1); return 0;
        case VK_DOWN: case VK_RIGHT: MoveFocus(1); return 0;
        case VK_UP: case VK_LEFT: MoveFocus(-1); return 0;
        case VK_HOME: MoveFocus(2); return 0;
        case VK_END: MoveFocus(-2); return 0;
        case VK_RETURN: case VK_SPACE: Invoke(g_ui.focus); return 0;
        case VK_F5: KickAll(true); InvalidateRect(h, nullptr, FALSE); return 0;
        }
        break;
    case WM_MOUSEWHEEL: {
        LayoutOut L; { std::lock_guard<std::mutex> lk(g_rmx); L = g_layout; } if (ScrollMax(L) <= 0) return 0;
        UINT lines = 3; SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
        float step = lines == WHEEL_PAGESCROLL ? L.viewH - 32 : lines * 16.f * g_ts;
        float s = std::clamp(g_scroll - GET_WHEEL_DELTA_WPARAM(w) / (float)WHEEL_DELTA * step, 0.f, ScrollMax(L));
        if (s != g_scroll) { g_scroll = s; InvalidateRect(h, nullptr, FALSE); }   // rects/IsOffscreen are queried live; no event needed
        return 0; }
    case WM_MOUSEMOVE: {
        int hi = HitTest((float)(short)LOWORD(l), (float)(short)HIWORD(l)); if (hi > 0) hi = ID_NONE;   // rows have no hover state
        if (hi != g_ui.hot) { g_ui.hot = hi; InvalidateRect(h, nullptr, FALSE); }
        TRACKMOUSEEVENT te{sizeof te, TME_LEAVE, h, 0}; TrackMouseEvent(&te); return 0; }
    case WM_CAPTURECHANGED: if (g_ui.pressed != ID_NONE && (HWND)l != h) { g_ui.pressed = ID_NONE; InvalidateRect(h, nullptr, FALSE); } return 0;
    case WM_MOUSELEAVE: if (g_ui.hot != ID_NONE || g_ui.pressed != ID_NONE) { g_ui.hot = g_ui.pressed = ID_NONE; InvalidateRect(h, nullptr, FALSE); } return 0;
    case WM_LBUTTONDOWN: { int hi = HitTest((float)(short)LOWORD(l), (float)(short)HIWORD(l)); g_ui.focusVisible = false; if (hi < 0) { g_ui.pressed = hi; SetCapture(h); } InvalidateRect(h, nullptr, FALSE); return 0; }
    case WM_LBUTTONUP: { int p = g_ui.pressed; g_ui.pressed = ID_NONE; ReleaseCapture(); int hi = HitTest((float)(short)LOWORD(l), (float)(short)HIWORD(l)); InvalidateRect(h, nullptr, FALSE); if (p != ID_NONE && p == hi) Invoke(p); return 0; }
    case WM_ACTIVATE: if (LOWORD(w) == WA_INACTIVE && g_open && !g_sticky && GetTickCount64() - g_openTick > 200) CloseFlyout(); return 0;
    case WM_TIMER:
        if (w == TIMER_ANIM) {
            double t = AnimT(), e = 1 - std::pow(1 - t, 3);
            if (GetWindowLongW(h, GWL_EXSTYLE) & WS_EX_LAYERED) SetLayeredWindowAttributes(h, 0, (BYTE)(255 * e), LWA_ALPHA);
            ApplySize(false);
            if (t >= 1.0) { StopAnim(); ApplySize(); InvalidateRect(h, nullptr, FALSE); }
        }
        return 0;
    case WM_DPICHANGED: return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static float TextScale() {   // Settings > Accessibility > Text size (100-225 %)
    if (g_tsForced > 0) return g_tsForced;
    return std::clamp((int)RegDword(L"Software\\Microsoft\\Accessibility", L"TextScaleFactor", 100), 100, 225) / 100.f;
}
static void OpenFlyout(bool byKeyboard) {
    if (g_open) return;
    QueryPerformanceCounter(&g_qpOpen); g_firstPaintLogged = false;
    g_theme = LoadTheme(); g_ts = TextScale();
    NOTIFYICONIDENTIFIER nid{}; nid.cbSize = sizeof nid; nid.hWnd = g_msg; nid.uID = TRAY_UID;
    if (FAILED(Shell_NotifyIconGetRect(&nid, &g_anchor))) { POINT p; GetCursorPos(&p); g_anchor = {p.x, p.y, p.x, p.y}; }
    HMONITOR mon = MonitorFromRect(&g_anchor, MONITOR_DEFAULTTONEAREST); MONITORINFO mi{sizeof mi}; GetMonitorInfoW(mon, &mi); g_work = mi.rcWork;
    UINT dx = 96, dy = 96; static GetDpiForMonitor_t gdm = (GetDpiForMonitor_t)GetProcAddress(LoadLibraryW(L"shcore.dll"), "GetDpiForMonitor");
    if (gdm) gdm(mon, 0, &dx, &dy); g_scale = dx / 96.f;
    g_maxH = std::floor((g_work.bottom - g_work.top) / g_scale * 0.75f);   // tall lists scroll instead of leaving the screen
    int cx = (g_anchor.left + g_anchor.right) / 2, cy = (g_anchor.top + g_anchor.bottom) / 2;
    int d[4] = {cx - mi.rcMonitor.left, cy - mi.rcMonitor.top, mi.rcMonitor.right - cx, mi.rcMonitor.bottom - cy}; g_edge = 3; int best = d[3];
    for (int i : {0, 1, 2}) if (d[i] < best) { best = d[i]; g_edge = i; }
    APPBARDATA abd{sizeof abd};   // prefer the taskbar's real edge when it is on this monitor
    if (SHAppBarMessage(ABM_GETTASKBARPOS, &abd) && MonitorFromRect(&abd.rc, MONITOR_DEFAULTTONEAREST) == mon && abd.uEdge <= 3) g_edge = (int)abd.uEdge;
    if (!g_fly) { g_fly = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST, kFlyClass, L"BeforeEmpty", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, g_hi, nullptr); g_root = new RootProv(); g_root->hwnd = g_fly; }
    SetDwm(g_fly, g_theme); EnsureTooltips(g_theme);
    bool reread = GetTickCount64() - g_lastKick >= 3000 || g_lastKick == 0;   // re-opened within 3 s: keep the readings just taken
    if (reread) {   // a fresh open: everything is "remembered" until read again during this open; charging is only ever shown from this open's reads
        std::lock_guard<std::mutex> lk(g_mx); g_m.gattBusy = true;
        for (auto& dv : g_m.devs) { for (auto& v : dv.v) { v.src = 0; v.chg = false; } dv.state = dv.src == S_BT ? RX_IDLE : RX_READING; }
    }
    g_ui = UiState{}; g_scroll = 0; g_view = 0;
    g_open = true; g_openTick = GetTickCount64(); g_target = RECT{};
    if (reread) KickAll();
    { Snap sn; std::vector<Row> rows; LayoutOut L; SyncRows(sn, rows, L); if (byKeyboard) { g_ui.focus = rows.empty() ? ID_REFRESH : rows.front().id; g_ui.focusVisible = true; } }
    bool anim = AnimationsOn() && !byKeyboard;   // never animate keyboard-initiated actions
    if (anim) { SetWindowLongW(g_fly, GWL_EXSTYLE, GetWindowLongW(g_fly, GWL_EXSTYLE) | WS_EX_LAYERED); SetLayeredWindowAttributes(g_fly, 0, 0, LWA_ALPHA); g_anim = true; g_animT0 = GetTickCount64(); QueryPerformanceCounter(&g_animQ0); }
    ApplySize();
    SetWindowPos(g_fly, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    SetForegroundWindow(g_fly); SetFocus(g_fly);
    if (anim) SetTimer(g_fly, TIMER_ANIM, 15, nullptr);
    InvalidateRect(g_fly, nullptr, FALSE); UpdateWindow(g_fly);
    if (byKeyboard) RaiseFocus();
}

// ================================================================ tray icon + tooltip
static UINT TrayDpi() { HWND tb = FindWindowW(L"Shell_TrayWnd", nullptr); UINT dx = 96, dy = 96; static GetDpiForMonitor_t gdm = (GetDpiForMonitor_t)GetProcAddress(LoadLibraryW(L"shcore.dll"), "GetDpiForMonitor");
    if (gdm) gdm(MonitorFromWindow(tb, MONITOR_DEFAULTTOPRIMARY), 0, &dx, &dy); return dx; }
// Renders a Fluent glyph into premultiplied BGRA pixels with DirectWrite (grayscale AA, GDI-classic hinting).
static bool RenderGlyph(int sz, bool light, const wchar_t* glyph, std::vector<uint32_t>& out, bool classic = true) {
    out.assign((size_t)sz * sz, 0); if (!InitD2D()) return false;
    BITMAPINFO bi{}; bi.bmiHeader = {sizeof(BITMAPINFOHEADER), sz, -sz, 1, 32, BI_RGB}; void* bits = nullptr;
    HDC sdc = GetDC(nullptr), mdc = CreateCompatibleDC(sdc); HBITMAP dib = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0); HGDIOBJ old = SelectObject(mdc, dib);
    IDWriteTextFormat* f = MakeFormat(L"Segoe Fluent Icons", L"Segoe MDL2 Assets", DWRITE_FONT_WEIGHT_NORMAL, (float)sz, false);
    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f, 96.f);
    ID2D1DCRenderTarget* rt = nullptr; bool ok = false;
    if (f && SUCCEEDED(g_d2d->CreateDCRenderTarget(&props, &rt))) {
        RECT rr{0, 0, sz, sz}; rt->BindDC(mdc, &rr); rt->BeginDraw(); rt->Clear(D2D1::ColorF(0, 0.f));
        rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        ID2D1SolidColorBrush* br = nullptr; rt->CreateSolidColorBrush(light ? D2D1::ColorF(0, 0, 0, 1) : D2D1::ColorF(1, 1, 1, 1), &br);
        f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        rt->DrawText(glyph, (UINT32)wcslen(glyph), f, D2D1::RectF(0, -(float)sz / 2, (float)sz * 2, (float)sz * 1.5f), br, D2D1_DRAW_TEXT_OPTIONS_NONE, classic ? DWRITE_MEASURING_MODE_GDI_CLASSIC : DWRITE_MEASURING_MODE_NATURAL);
        if (br) br->Release();
        ok = SUCCEEDED(rt->EndDraw()); rt->Release();
        memcpy(out.data(), bits, out.size() * 4);
    }
    if (f) f->Release();
    SelectObject(mdc, old); DeleteObject(dib); DeleteDC(mdc); ReleaseDC(nullptr, sdc);
    return ok;
}
static bool RenderIconBits(int sz, bool light, int id, float stroke, std::vector<uint32_t>& out) {   // premultiplied BGRA
    out.assign((size_t)sz * sz, 0); if (!InitD2D()) return false; InitIcons();
    BITMAPINFO bi{}; bi.bmiHeader = {sizeof(BITMAPINFOHEADER), sz, -sz, 1, 32, BI_RGB}; void* bits = nullptr;
    HDC sdc = GetDC(nullptr), mdc = CreateCompatibleDC(sdc); HBITMAP dib = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0); HGDIOBJ old = SelectObject(mdc, dib);
    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.f, 96.f);
    ID2D1DCRenderTarget* rt = nullptr; bool ok = false;
    if (SUCCEEDED(g_d2d->CreateDCRenderTarget(&props, &rt))) {
        RECT rr{0, 0, sz, sz}; rt->BindDC(mdc, &rr); rt->BeginDraw(); rt->Clear(D2D1::ColorF(0, 0.f));
        ID2D1SolidColorBrush* br = nullptr; rt->CreateSolidColorBrush(light ? D2D1::ColorF(0, 0, 0, 1) : D2D1::ColorF(1, 1, 1, 1), &br);
        if (br) { DrawIcon(rt, id, 0, 0, (float)sz, br, stroke); br->Release(); }
        ok = SUCCEEDED(rt->EndDraw()); rt->Release(); memcpy(out.data(), bits, out.size() * 4);
    }
    SelectObject(mdc, old); DeleteObject(dib); DeleteDC(mdc); ReleaseDC(nullptr, sdc); return ok;
}
static bool g_trayLow = false;
static HICON MakeTrayIcon(int sz, bool light, bool low = false) {
    std::vector<uint32_t> px;   // 16 px: hand-fitted mark on whole pixels; larger: the vector mark with the same relative weight
    if (sz == 16) RenderIconBits(sz, light, IC_TRAY16, 1.f, px); else RenderIconBits(sz, light, IC_BATTERY, sz / 16.f, px);
    if (low) {   // something is low: a small red dot at the top-right, visible without hovering
        float r = sz * 0.19f, cx = sz - r - 0.5f, cy = r + 0.5f; uint32_t col = light ? 0xFFC42B1Cu : 0xFFFF6B7Au;
        for (int y = 0; y < sz; y++) for (int x = 0; x < sz; x++) {
            float dd = std::sqrt((x + 0.5f - cx) * (x + 0.5f - cx) + (y + 0.5f - cy) * (y + 0.5f - cy));
            float cov = std::clamp(r + 0.5f - dd, 0.f, 1.f), ring = std::clamp(r + 1.5f - dd, 0.f, 1.f) - cov;   // 1 px clear ring separates it from the mark
            uint32_t& p = px[(size_t)y * sz + x];
            if (ring > 0) { float k = 1 - ring; uint32_t a = (uint32_t)((p >> 24) * k), rr = (uint32_t)(((p >> 16) & 255) * k), gg = (uint32_t)(((p >> 8) & 255) * k), bb = (uint32_t)((p & 255) * k); p = (a << 24) | (rr << 16) | (gg << 8) | bb; }
            if (cov > 0) { uint32_t a = (uint32_t)(255 * cov); uint32_t R = ((col >> 16) & 255) * a / 255, Gc = ((col >> 8) & 255) * a / 255, Bc = (col & 255) * a / 255;
                float k = 1 - cov; uint32_t pa = (uint32_t)((p >> 24) * k) + a, pr = (uint32_t)(((p >> 16) & 255) * k) + R, pg = (uint32_t)(((p >> 8) & 255) * k) + Gc, pb = (uint32_t)((p & 255) * k) + Bc;
                p = (std::min(pa, 255u) << 24) | (std::min(pr, 255u) << 16) | (std::min(pg, 255u) << 8) | std::min(pb, 255u); }
        }
    }
    for (auto& p : px) { uint32_t a = p >> 24; if (!a) { p = 0; continue; }   // icons take straight (non-premultiplied) alpha
        uint32_t r = std::min(255u, ((p >> 16) & 255) * 255 / a), g = std::min(255u, ((p >> 8) & 255) * 255 / a), b = std::min(255u, (p & 255) * 255 / a); p = (a << 24) | (r << 16) | (g << 8) | b; }
    BITMAPINFO bi{}; bi.bmiHeader = {sizeof(BITMAPINFOHEADER), sz, -sz, 1, 32, BI_RGB}; void* bits = nullptr;
    HDC sdc = GetDC(nullptr); HBITMAP color = CreateDIBSection(sdc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0); ReleaseDC(nullptr, sdc);
    if (!color) return nullptr; memcpy(bits, px.data(), px.size() * 4);
    std::vector<BYTE> zeros(((sz + 15) / 16) * 2 * sz, 0); HBITMAP mask = CreateBitmap(sz, sz, 1, 1, zeros.data());
    ICONINFO ii{TRUE, 0, 0, mask, color}; HICON h = CreateIconIndirect(&ii); DeleteObject(mask); DeleteObject(color); return h;
}
static std::wstring g_tip = L"BeforeEmpty";
static HICON g_balloonIcon = nullptr; static bool g_balloonLight = false;   // kept alive: Explorer reads it after Shell_NotifyIcon returns; rebuilt on a theme change
static bool TaskbarLight() { return RegDword(kPers, L"SystemUsesLightTheme", 0) != 0; }
static void TrayAdd(bool force = false) {
    static int lastKey = -1; int sz = GetSystemMetricsForDpi(SM_CXSMICON, TrayDpi()); int key = sz * 4 + (TaskbarLight() ? 2 : 0) + (g_trayLow ? 1 : 0);
    if (!force && key == lastKey && g_trayIcon) return;   // WM_SETTINGCHANGE is broadcast for many unrelated settings
    lastKey = key;
    NOTIFYICONDATAW n{}; n.cbSize = sizeof n; n.hWnd = g_msg; n.uID = TRAY_UID; n.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP;
    n.uCallbackMessage = WM_TRAY; HICON old = g_trayIcon; g_trayIcon = MakeTrayIcon(GetSystemMetricsForDpi(SM_CXSMICON, TrayDpi()), TaskbarLight(), g_trayLow); n.hIcon = g_trayIcon;
    wcsncpy(n.szTip, g_tip.c_str(), 127);
    if (!Shell_NotifyIconW(NIM_MODIFY, &n)) { Shell_NotifyIconW(NIM_ADD, &n); n.uVersion = NOTIFYICON_VERSION_4; Shell_NotifyIconW(NIM_SETVERSION, &n); }
    if (old) DestroyIcon(old);
    if (g_balloonIcon && g_balloonLight != TaskbarLight()) { DestroyIcon(g_balloonIcon); g_balloonIcon = nullptr; }
}
static void UpdateTip() {   // the panel is the source of truth; the tooltip only names the app and flags low batteries (with their read time)
    Snap s = SnapCopy(); auto rows = BuildRows(s, false); std::wstring tip = L"BeforeEmpty";
    bool low = false; for (auto& r : rows) if (r.low) { low = true; std::wstring add = L"\nLow battery: " + r.lowTip; if (tip.size() + add.size() <= 127) tip += add; }
    if (low != g_trayLow) { g_trayLow = low; if (g_msg) TrayAdd(); }
    if (tip == g_tip) return; g_tip = tip;
    if (g_debug) { std::wstring one = tip; for (auto& c : one) if (c == L'\n') c = L'|'; Log(L"tooltip: %ls", one.c_str()); }
    NOTIFYICONDATAW n{}; n.cbSize = sizeof n; n.hWnd = g_msg; n.uID = TRAY_UID; n.uFlags = NIF_TIP | NIF_SHOWTIP; wcsncpy(n.szTip, g_tip.c_str(), 127);
    Shell_NotifyIconW(NIM_MODIFY, &n);
}
static void TrayRemove() { NOTIFYICONDATAW n{}; n.cbSize = sizeof n; n.hWnd = g_msg; n.uID = TRAY_UID; Shell_NotifyIconW(NIM_DELETE, &n); if (g_trayIcon) DestroyIcon(g_trayIcon); g_trayIcon = nullptr; }
// Windows shows a notification-area balloon as a toast; NIIF_RESPECT_QUIET_TIME keeps it out of quiet hours. Selecting it opens the panel.
static DWORD g_balloonFlags = NIIF_USER | NIIF_LARGE_ICON | NIIF_RESPECT_QUIET_TIME;
static void Balloon(const std::wstring& title, const std::wstring& text) {
    NOTIFYICONDATAW n{}; n.cbSize = sizeof n; n.hWnd = g_msg; n.uID = TRAY_UID; n.uFlags = NIF_INFO;
    wcsncpy(n.szInfoTitle, title.c_str(), 63); wcsncpy(n.szInfo, text.c_str(), 255);
    if (!g_balloonIcon) { g_balloonLight = TaskbarLight(); g_balloonIcon = MakeTrayIcon((int)(48 * TrayDpi() / 96), g_balloonLight); }
    n.dwInfoFlags = g_balloonFlags; n.hBalloonIcon = g_balloonIcon;
    BOOL ok = Shell_NotifyIconW(NIM_MODIFY, &n);
    Log(L"notification (%ls, flags %x): %ls / %ls", ok ? L"accepted" : L"REJECTED", (unsigned)g_balloonFlags, title.c_str(), text.c_str());
}

// ================================================================ Start with Windows (HKCU Run value; an existing Startup-folder shortcut to this exe counts too)
static const wchar_t* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t* kApprovedRun = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
static const wchar_t* kApprovedFolder = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\StartupFolder";
static std::wstring ExePath() { wchar_t p[1024]; DWORD n = GetModuleFileNameW(nullptr, p, 1024); return std::wstring(p, n); }
static bool DisabledInTaskManager(const wchar_t* sub, const std::wstring& name) {   // StartupApproved: first byte odd = disabled
    BYTE b[16]; DWORD sz = sizeof b;
    return RegGetValueW(HKEY_CURRENT_USER, sub, name.c_str(), RRF_RT_REG_BINARY, nullptr, b, &sz) == ERROR_SUCCESS && sz >= 1 && (b[0] & 1);
}
static std::vector<std::wstring> StartupLinks() {   // shortcuts in the user's Startup folder that launch this exe
    std::vector<std::wstring> out; PWSTR dir = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Startup, 0, nullptr, &dir))) return out;
    std::wstring d = dir; CoTaskMemFree(dir); std::wstring me = Lower(ExePath());
    WIN32_FIND_DATAW fd; HANDLE f = FindFirstFileW((d + L"\\*.lnk").c_str(), &fd); if (f == INVALID_HANDLE_VALUE) return out;
    do {
        std::wstring lnk = d + L"\\" + fd.cFileName; IShellLinkW* sl = nullptr;
        if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, (void**)&sl))) continue;
        IPersistFile* pf = nullptr; wchar_t target[MAX_PATH] = L"";
        if (SUCCEEDED(sl->QueryInterface(IID_IPersistFile, (void**)&pf))) { if (SUCCEEDED(pf->Load(lnk.c_str(), STGM_READ))) sl->GetPath(target, MAX_PATH, nullptr, SLGP_RAWPATH); pf->Release(); }
        sl->Release();
        wchar_t exp[MAX_PATH] = L""; ExpandEnvironmentStringsW(target, exp, MAX_PATH);
        if (*exp && Lower(exp) == me) out.push_back(lnk);
    } while (FindNextFileW(f, &fd));
    FindClose(f); return out;
}
static std::wstring RunValue() { wchar_t v[1200] = L""; DWORD sz = sizeof v; if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, L"BeforeEmpty", RRF_RT_REG_SZ, nullptr, v, &sz) != ERROR_SUCCESS) return L""; return v; }
static bool RunValueIsMine() {   // the quoted program path must be exactly this exe
    std::wstring v = RunValue(); if (v.size() < 2 || v[0] != L'"') return Lower(v) == Lower(ExePath());
    size_t e = v.find(L'"', 1); return e != std::wstring::npos && Lower(v.substr(1, e - 1)) == Lower(ExePath());
}
static bool StartsWithWindows() {
    if (RunValueIsMine() && !DisabledInTaskManager(kApprovedRun, L"BeforeEmpty")) return true;
    for (auto& l : StartupLinks()) if (!DisabledInTaskManager(kApprovedFolder, l.substr(l.find_last_of(L'\\') + 1))) return true;
    return false;
}
static void SetStartWithWindows(bool on) {
    if (on) {   // --startup: a second copy launched at sign-in exits quietly instead of opening the panel
        std::wstring cmd = L"\"" + ExePath() + L"\" --startup";
        RegSetKeyValueW(HKEY_CURRENT_USER, kRunKey, L"BeforeEmpty", REG_SZ, cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
        RegDeleteKeyValueW(HKEY_CURRENT_USER, kApprovedRun, L"BeforeEmpty");   // re-enable if it was disabled in Task Manager
        for (auto& l : StartupLinks()) DeleteFileW(l.c_str());   // replaces an older Startup-folder shortcut: never two launches
    } else {
        if (RunValueIsMine()) RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, L"BeforeEmpty");
        for (auto& l : StartupLinks()) DeleteFileW(l.c_str());
    }
    Log(L"start with Windows: %ls -> now %ls", on ? L"on" : L"off", StartsWithWindows() ? L"on" : L"off");
}

// ================================================================ Monitoring (opt-in "Low battery notifications")
// 1. Bluetooth: a DeviceWatcher on the battery property Windows itself keeps for paired devices. Event-driven (PnP property
//    change notifications): no polling, no radio traffic of ours, no GATT, no scanning.
// 2. Receivers: every 20 minutes (coalescable timer), and only if the PC was used during that time, the same single read as
//    an open (verified ATK frames / standard HID Get Report). An asleep device simply does not answer.
// One notification per device per discharge; it re-arms once the device is above the level again or charging.
static wde::DeviceWatcher g_btw{nullptr}; static winrt::event_token g_btwAdd{}, g_btwUpd{}; static std::wstring g_btwAqs; static bool g_watchTimer = false;
static std::map<std::wstring, std::wstring> g_btwNodes;   // devnode id -> device key (guarded by g_mx)
static int IntFromInspectable(wf::IInspectable const& o) {
    try { auto pv = o.try_as<wf::IPropertyValue>(); if (!pv) return -1;
        switch (pv.Type()) { case wf::PropertyType::UInt8: return pv.GetUInt8(); case wf::PropertyType::UInt16: return pv.GetUInt16(); case wf::PropertyType::Int32: return pv.GetInt32(); case wf::PropertyType::UInt32: return (int)pv.GetUInt32(); default: return -1; }
    } catch (...) {} return -1;
}
static void StopBtWatcher() {
    if (g_btw) { try { g_btw.Added(g_btwAdd); g_btw.Updated(g_btwUpd); g_btw.Stop(); } catch (...) {} g_btw = nullptr; Log(L"monitor: Bluetooth watcher stopped"); }
    g_btwAqs.clear(); std::lock_guard<std::mutex> lk(g_mx); g_btwNodes.clear();
}
static void SyncMonitor() {   // UI thread; does nothing at all in the default mode
    if (!g_set.watch || g_offline) { if (g_watchTimer) { KillTimer(g_msg, TIMER_WATCH); g_watchTimer = false; } StopBtWatcher(); return; }
    if (!g_watchTimer) { SetCoalescableTimer(g_msg, TIMER_WATCH, std::min<UINT>(60 * 1000, g_watchMs), nullptr, 30 * 1000); g_watchTimer = true; }   // first read a minute after start
    std::vector<std::pair<winrt::guid, std::wstring>> cs; bool enumDone;
    { std::lock_guard<std::mutex> lk(g_mx); cs = g_m.btContainers; enumDone = g_m.enumDone; }
    if (!enumDone) { if (!AnyBusy()) { g_enumRunning = true; Kick(g_enumJob); } return; }   // the paired list, once (Windows properties only)
    std::wstring aqs; for (auto& c : cs) { if (!aqs.empty()) aqs += L" OR "; aqs += L"System.Devices.ContainerId:=\"" + GuidStr(c.first) + L"\""; }
    if (aqs == g_btwAqs) return;
    StopBtWatcher(); if (aqs.empty()) return;
    try {
        auto w = wde::DeviceInformation::CreateWatcher(aqs, winrt::single_threaded_vector<winrt::hstring>({L"System.Devices.ContainerId", kBatKey2}), wde::DeviceInformationKind::Device);
        g_btwAdd = w.Added([](wde::DeviceWatcher const&, wde::DeviceInformation const& di) {
            winrt::guid c; if (!PropGuid(di, L"System.Devices.ContainerId", c)) return;
            std::lock_guard<std::mutex> lk(g_mx); for (auto& p : g_m.btContainers) if (p.first == c) g_btwNodes[di.Id().c_str()] = p.second;
        });
        g_btwUpd = w.Updated([](wde::DeviceWatcher const&, wde::DeviceInformationUpdate const& u) {
            int pct = -1; try { if (auto v = u.Properties().TryLookup(kBatKey2)) pct = IntFromInspectable(v); } catch (...) {}
            if (pct < 0 || pct > 100) return;
            std::wstring key;
            { std::lock_guard<std::mutex> lk(g_mx); if (!g_set.watch) return; auto it = g_btwNodes.find(u.Id().c_str()); if (it == g_btwNodes.end()) return; Dev* d = FindDevLocked(it->second); if (!d) return;
              key = d->key; int64_t now = NowEpoch(); Val& v = d->v[SLOT_BAT]; v.pct = pct; v.ts = now; v.src = 2; d->lastConn = now; d->connected = true; SaveStateLocked(); }
            Log(L"monitor: Windows reports %ls at %d%%", key.c_str(), pct); PostResult();
        });
        w.Start(); g_btw = w; g_btwAqs = aqs; Log(L"monitor: watching %d Bluetooth containers", (int)cs.size());
    } catch (...) { Log(L"monitor: Bluetooth watcher could not start"); }
}
static void CheckNotifications() {   // UI thread, after reads settle
    if (!g_set.watch) return;
    struct Due { std::wstring name, part, pct; }; std::vector<Due> due;
    {
        std::lock_guard<std::mutex> lk(g_mx); int64_t now = NowEpoch(); bool dirty = false;
        for (auto& d : g_m.devs) {
            bool anyLow = false, allOk = true, seen = false; std::wstring part, pct;
            for (int s : {SLOT_BAT, SLOT_L, SLOT_R, SLOT_C}) {
                const Val& v = d.v[s]; if (v.pct < 0 || !Fresh(v) || now - v.ts > 30 * 60) continue;   // only readings from the last half hour
                if (d.parts && s == SLOT_BAT) {   // earbuds: prefer per-bud values when they are recent and at least as new
                    int64_t lr = std::max(Fresh(d.v[SLOT_L]) ? d.v[SLOT_L].ts : 0, Fresh(d.v[SLOT_R]) ? d.v[SLOT_R].ts : 0);
                    if (lr && now - lr <= 30 * 60 && lr >= v.ts) continue;
                }
                seen = true;
                if (Low(v)) { if (!anyLow) { part = s == SLOT_L ? L"Left earbud" : s == SLOT_R ? L"Right earbud" : s == SLOT_C ? L"Case" : L""; pct = Pct(v); } anyLow = true; }
            }
            if (!seen) continue;
            for (int s : {SLOT_BAT, SLOT_L, SLOT_R, SLOT_C}) { const Val& v = d.v[s]; if (v.pct >= 0 && !Charging(v) && v.pct <= g_set.low + 2 && !(d.parts && s == SLOT_BAT)) allOk = false; }
            auto it = std::find(g_m.notified.begin(), g_m.notified.end(), d.key);
            if (anyLow && it == g_m.notified.end()) { g_m.notified.push_back(d.key); dirty = true; if (!g_open) due.push_back({d.name, part, pct}); }   // open panel: already seen
            else if (!anyLow && allOk && it != g_m.notified.end()) { g_m.notified.erase(it); dirty = true; }
        }
        if (dirty) SaveStateLocked();
    }
    if (due.size() == 1) Balloon(due[0].name, (due[0].part.empty() ? L"Battery" : due[0].part) + L" low: " + due[0].pct);
    else if (due.size() > 1) { std::wstring t; for (auto& d : due) t += (t.empty() ? L"" : L"\n") + d.name + (d.part.empty() ? L"" : L" " + Lower(d.part)) + L": " + d.pct; Balloon(L"Low batteries", t); }
}

static void ShowMenu(int x, int y) {   // tray right-click: just the essentials; settings live in the panel (gear)
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, IDM_REFRESH, L"&Refresh");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_EXIT, L"E&xit");
    SetForegroundWindow(g_msg);
    TrackPopupMenuEx(m, TPM_RIGHTBUTTON | (GetSystemMetrics(SM_MENUDROPALIGNMENT) ? TPM_LEFTALIGN : TPM_RIGHTALIGN) | TPM_BOTTOMALIGN, x, y, g_msg, nullptr);
    PostMessageW(g_msg, WM_NULL, 0, 0); DestroyMenu(m);
}

// ================================================================ dev helpers: screenshot / icon sheet
static bool PngClsid(CLSID* c) {
    UINT n = 0, sz = 0; G::GetImageEncodersSize(&n, &sz); if (!sz) return false; std::vector<char> buf(sz); auto* e = (G::ImageCodecInfo*)buf.data(); G::GetImageEncoders(n, sz, e);
    for (UINT i = 0; i < n; i++) if (wcscmp(e[i].MimeType, L"image/png") == 0) { *c = e[i].Clsid; return true; } return false;
}
static void ShotFlyout(const std::wstring& path) {   // renders the panel window itself (no cursor, no other windows)
    if (!g_open || !g_fly) return;
    if (!g_gdipToken) { G::GdiplusStartupInput gi; G::GdiplusStartup(&g_gdipToken, &gi, nullptr); }   // dev only: GDI+ is not loaded otherwise
    RECT r; GetWindowRect(g_fly, &r); int W = r.right - r.left, H = r.bottom - r.top;
    HDC sdc = GetDC(nullptr), mdc = CreateCompatibleDC(sdc); HBITMAP hb = CreateCompatibleBitmap(sdc, W, H); HGDIOBJ old = SelectObject(mdc, hb);
    PrintWindow(g_fly, mdc, 2 /*PW_RENDERFULLCONTENT*/); SelectObject(mdc, old);
    CLSID c; if (PngClsid(&c)) { G::Bitmap b(hb, nullptr); b.Save(path.c_str(), &c, nullptr); }
    DeleteObject(hb); DeleteDC(mdc); ReleaseDC(nullptr, sdc);
}
static void IconSheet(const std::wstring& path) {   // tray candidates at 16/20/24/32 px (dark | light); row 0 = shipped
    struct C { int id; float strokePer12; const wchar_t* glyph; };
    C cands[] = {{-2, 0, nullptr}, {IC_BATTERY, 1.f, nullptr}, {IC_BATTERY, 0.75f, nullptr}, {IC_HEADPHONES, 1.f, nullptr}, {IC_MOUSE, 1.f, nullptr}};   // -2 = the shipped tray icon
    int sizes[] = {16, 20, 24, 32}; const int Cw = 40, N = 5;
    G::Bitmap sheet(8 * Cw, N * Cw, PixelFormat32bppARGB); G::Graphics g(&sheet);
    G::SolidBrush dk(G::Color(255, 28, 28, 28)), lt(G::Color(255, 238, 238, 238)); g.FillRectangle(&dk, 0, 0, 4 * Cw, N * Cw); g.FillRectangle(&lt, 4 * Cw, 0, 4 * Cw, N * Cw);
    for (int r = 0; r < N; r++) for (int i = 0; i < 4; i++) for (int light = 0; light < 2; light++) {
        std::vector<uint32_t> px; int sz = sizes[i];
        if (cands[r].id == -2) { if (sz == 16) RenderIconBits(sz, light != 0, IC_TRAY16, 1.f, px); else RenderIconBits(sz, light != 0, IC_BATTERY, std::max(1.f, std::round(sz / 12.f)), px); }
        else if (cands[r].glyph) RenderGlyph(sz, light != 0, cands[r].glyph, px); else RenderIconBits(sz, light != 0, cands[r].id, std::max(1.f, std::round(sz / 12.f * cands[r].strokePer12)), px);
        G::Bitmap icon(sz, sz, sz * 4, PixelFormat32bppPARGB, (BYTE*)px.data());
        g.DrawImage(&icon, G::Rect((light * 4 + i) * Cw + (Cw - sz) / 2, r * Cw + (Cw - sz) / 2, sz, sz), 0, 0, sz, sz, G::UnitPixel);
    }
    CLSID c; if (PngClsid(&c)) sheet.Save(path.c_str(), &c, nullptr);
}

// ================================================================ message window + entry point
static LRESULT CALLBACK MsgProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == g_wmTaskbar) { TrayAdd(true); return 0; }
    switch (m) {
    case WM_TRAY:
        switch (LOWORD(l)) {
        case NIN_SELECT: case NIN_KEYSELECT:
            if (g_open) { if (GetTickCount64() - g_openTick > 400) CloseFlyout(); }
            else if (GetTickCount64() - g_lastClose > 300) OpenFlyout(LOWORD(l) == NIN_KEYSELECT);
            break;
        case NIN_BALLOONUSERCLICK: if (!g_open) OpenFlyout(false); break;
        case WM_CONTEXTMENU: ShowMenu((short)LOWORD(w), (short)HIWORD(w)); break;   // version 4: wParam = anchor point (mouse or keyboard)
        }
        return 0;
    case WM_COMMAND: {
        int id = LOWORD(w);
        if (id == IDM_EXIT) DestroyWindow(h);
        else if (id == IDM_REFRESH) { if (g_open) { KickAll(true); InvalidateRect(g_fly, nullptr, FALSE); } else { g_lastKick = 0; OpenFlyout(false); } }   // the menu closed the panel: read again
        else if (id == IDM_WATCH) { g_set.watch = !g_set.watch; SaveSettings(); SyncMonitor(); Log(L"monitoring %ls", g_set.watch ? L"on" : L"off"); }
        else if (id == IDM_STARTUP) SetStartWithWindows(!StartsWithWindows());
        else if (id >= IDM_LOW0 && id < IDM_LOW0 + 4) { g_set.low = kLowChoices[id - IDM_LOW0]; SaveSettings(); UpdateTip(); if (g_open) InvalidateRect(g_fly, nullptr, FALSE); }
        return 0; }
    case WM_TIMER:
        if (w == TIMER_WATCH) {
            SetCoalescableTimer(h, TIMER_WATCH, g_watchMs, nullptr, 60 * 1000);   // every 20 minutes after the first; Windows may batch it with other wakeups
            LASTINPUTINFO li{sizeof li}; GetLastInputInfo(&li); DWORD idle = GetTickCount() - li.dwTime;
            if (idle > g_watchMs) Log(L"monitor: no input for %u s, read skipped", idle / 1000); else BackgroundRead();
        }
        return 0;
    case WM_RESULT: {
        bool busy = AnyBusy(), finished = false;
        { std::lock_guard<std::mutex> lk(g_mx); if (g_m.pending && !busy) { g_m.pending = false; g_m.updated = NowEpoch(); finished = true; } }
        if (!busy) g_bg = false;
        if (g_open && g_fly) {
            if (!g_anim) ApplySize(); Snap sn; std::vector<Row> rows; LayoutOut L; SyncRows(sn, rows, L); InvalidateRect(g_fly, nullptr, FALSE); RaiseChildrenChanged();
            if (finished) Announce(StatusText(sn, rows));
        }
        if (!busy) {
            UpdateTip(); CheckNotifications(); SyncMonitor();
            if (!g_open) { static auto ews = (BOOL(WINAPI*)(HANDLE))GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "K32EmptyWorkingSet"); if (ews) ews(GetCurrentProcess()); }   // monitoring results while closed: back to idle footprint
        }
        return 0; }
    case WM_SETTINGCHANGE: case WM_DISPLAYCHANGE: case WM_THEMECHANGED: TrayAdd(); return 0;
    case WM_COPYDATA: {
        auto* cd = (COPYDATASTRUCT*)l; if (!cd || !cd->lpData || cd->cbData > 4096 || cd->cbData % sizeof(wchar_t)) return FALSE;
        std::wstring cmd((const wchar_t*)cd->lpData, cd->cbData / sizeof(wchar_t));
        const bool dev = g_debug || g_offline;   // test hooks below only for a copy started with --debug / --offline / --fixture
        if (cmd == L"show") OpenFlyout(false); else if (cmd == L"open") { OpenFlyout(false); g_sticky = true; } else if (cmd == L"close") CloseFlyout(); else if (cmd == L"exit") { EndMenu(); DestroyWindow(h); }
        else if (cmd == L"refresh") { if (g_open) KickAll(true); }
        else if (dev && cmd == L"bgread") BackgroundRead();   // dev: run one monitoring read now
        else if (dev && cmd.rfind(L"cmd:", 0) == 0) PostMessageW(h, WM_COMMAND, (WPARAM)_wtoi(cmd.c_str() + 4), 0);   // dev: a tray-menu command
        else if (dev && cmd.rfind(L"balloon:", 0) == 0) { g_balloonFlags = (DWORD)wcstoul(cmd.c_str() + 8, nullptr, 16); Balloon(L"BeforeEmpty test", L"Notification test"); }   // dev
        else if (dev && cmd == L"settings") { if (g_open) SetView(1, false); }   // dev: Settings page for screenshots
        else if (dev && cmd == L"menu") { POINT p; GetCursorPos(&p); PostMessageW(h, WM_TRAY, MAKEWPARAM(p.x, p.y), WM_CONTEXTMENU); }   // dev: the tray menu at the cursor
        else if (dev && cmd.rfind(L"shot:", 0) == 0) ShotFlyout(cmd.substr(5));
        else if (dev && cmd.rfind(L"key:", 0) == 0 && g_fly) SendMessageW(g_fly, WM_KEYDOWN, (WPARAM)_wtoi(cmd.c_str() + 4), 0);   // dev: drive keyboard focus for UIA checks
        else if (dev && cmd.rfind(L"wheel:", 0) == 0 && g_fly) SendMessageW(g_fly, WM_MOUSEWHEEL, MAKEWPARAM(0, (short)_wtoi(cmd.c_str() + 6)), 0);   // dev: scroll checks
        return TRUE; }
    case WM_DESTROY: g_open = false; StopWatcher(); StopBtWatcher(); TrayRemove(); { std::lock_guard<std::mutex> lk(g_mx); SaveStateLocked(); } PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
static void SetupDarkMenus() { // uxtheme ordinals 135 SetPreferredAppMode / 136 FlushMenuThemes (undocumented; harmless if missing)
    HMODULE u = LoadLibraryW(L"uxtheme.dll"); if (!u) return;
    auto setMode = (int(WINAPI*)(int))GetProcAddress(u, MAKEINTRESOURCEA(135)); auto flush = (void(WINAPI*)())GetProcAddress(u, MAKEINTRESOURCEA(136));
    if (setMode) setMode(1); if (flush) flush();
}

int WINAPI wWinMain(HINSTANCE hi, HINSTANCE, PWSTR, int) {
    g_hi = hi; SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    QueryPerformanceFrequency(&g_qpf);
    int argc = 0; LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::wstring cmd, iconSheet; bool openAfter = false, atStartup = false, forceWatch = false;
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        if (a == L"--debug") g_debug = true; else if (a == L"--force-alpha") g_forceAlpha = true; else if (a == L"--force-light") g_forceLight = true; else if (a == L"--offline") g_offline = true;
        else if (a == L"--fixture") g_offline = g_fixture = true; else if (a == L"--fixture-many") g_offline = g_fixture = g_fixtureMany = true;
        else if (a == L"--fixture-bt-off") g_offline = g_fixture = g_fixtureBtOff = true; else if (a == L"--fixture-empty") g_offline = g_fixture = g_fixtureEmpty = true;
        else if (a == L"--startup") atStartup = true; else if (a == L"--watch") forceWatch = true;
        else if (a == L"--open") { cmd = L"open"; openAfter = true; } else if (a == L"--close") cmd = L"close"; else if (a == L"--exit") cmd = L"exit"; else if (a == L"--refresh") cmd = L"refresh"; else if (a == L"--bg-read") cmd = L"bgread";
        else if (a == L"--shot" && i + 1 < argc) cmd = std::wstring(L"shot:") + argv[++i];
        else if (a == L"--key" && i + 1 < argc) cmd = std::wstring(L"key:") + argv[++i];
        else if (a == L"--wheel" && i + 1 < argc) cmd = std::wstring(L"wheel:") + argv[++i];
        else if (a == L"--command" && i + 1 < argc) cmd = std::wstring(L"cmd:") + argv[++i];
        else if (a == L"--menu") cmd = L"menu"; else if (a == L"--settings") cmd = L"settings";
        else if (a == L"--balloon" && i + 1 < argc) cmd = std::wstring(L"balloon:") + argv[++i];
        else if (a == L"--text-scale" && i + 1 < argc) g_tsForced = std::clamp((float)_wtof(argv[++i]), 1.f, 2.25f);
        else if (a == L"--watch-interval" && i + 1 < argc) g_watchMs = (UINT)std::clamp(_wtoi(argv[++i]), 10, 3600) * 1000;   // dev: measure monitoring with a short interval
        else if (a == L"--icon-sheet" && i + 1 < argc) iconSheet = argv[++i];
    }
    if (!iconSheet.empty()) { G::GdiplusStartupInput gi; G::GdiplusStartup(&g_gdipToken, &gi, nullptr); IconSheet(iconSheet); G::GdiplusShutdown(g_gdipToken); return 0; }
    HANDLE mtx = CreateMutexW(nullptr, TRUE, L"Local\\BeforeEmpty.Singleton");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {   // forward the command to the running instance and quit
        if (atStartup) return 0;                     // a second sign-in launch (e.g. Run value + old shortcut): stay quiet
        HWND t = FindWindowW(kMsgClass, nullptr); if (!t) return 0; if (cmd.empty()) cmd = L"show";
        COPYDATASTRUCT cd{0, (DWORD)(cmd.size() * sizeof(wchar_t)), (PVOID)cmd.data()}; SendMessageW(t, WM_COPYDATA, 0, (LPARAM)&cd); return 0;
    }
    if (!cmd.empty() && !openAfter) return 0;
    winrt::init_apartment(winrt::apartment_type::single_threaded);
    SetupDarkMenus();
    bool hadSettings = LoadSettings(); if (forceWatch) g_set.watch = true;   // dev: monitoring for this run only (not saved)
    bool hadState = !g_fixture && GetFileAttributesW(StatePath(false).c_str()) != INVALID_FILE_ATTRIBUTES;
    if (!g_fixture) LoadState();   // the fixture is fully synthetic
    g_wmTaskbar = RegisterWindowMessageW(L"TaskbarCreated");
    WNDCLASSEXW wc{sizeof wc}; wc.hInstance = hi; wc.lpszClassName = kMsgClass; wc.lpfnWndProc = MsgProc; RegisterClassExW(&wc);
    WNDCLASSEXW fc{sizeof fc}; fc.hInstance = hi; fc.lpszClassName = kFlyClass; fc.lpfnWndProc = FlyProc; fc.hCursor = LoadCursorW(nullptr, IDC_ARROW); RegisterClassExW(&fc);
    g_msg = CreateWindowExW(WS_EX_TOOLWINDOW, kMsgClass, L"BeforeEmptyTrayMsg", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, hi, nullptr);
    ChangeWindowMessageFilterEx(g_msg, g_wmTaskbar, MSGFLT_ALLOW, nullptr);
    UpdateTip(); TrayAdd(); SyncMonitor();
    if (!hadState && !g_set.tipShown && !g_offline) {   // first run: Windows 11 often puts new icons in the overflow
        Balloon(L"BeforeEmpty is running", L"Select its battery icon in the notification area to see your devices. If it isn't there, select ^ to show hidden icons.");
        g_set.tipShown = true; SaveSettings();
    } else if (!hadSettings && !g_offline) { g_set.tipShown = true; SaveSettings(); }
    {   // startup cost, from process creation (debug log only)
        FILETIME c, x, k, u, now; GetProcessTimes(GetCurrentProcess(), &c, &x, &k, &u); GetSystemTimePreciseAsFileTime(&now);
        ULARGE_INTEGER a{{c.dwLowDateTime, c.dwHighDateTime}}, b{{now.dwLowDateTime, now.dwHighDateTime}};
        Log(L"BeforeEmpty %ls ready %.1f ms after process start (monitoring %ls, low %d%%)", kVersion, (b.QuadPart - a.QuadPart) / 10000.0, g_set.watch ? L"on" : L"off", g_set.low);
        if (g_debug) Log(L"start with Windows: %ls", StartsWithWindows() ? L"on" : L"off");
    }
    if (openAfter) PostMessageW(g_msg, WM_COMMAND, IDM_REFRESH, 0);
    else { static auto ews = (BOOL(WINAPI*)(HANDLE))GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "K32EmptyWorkingSet"); if (ews) ews(GetCurrentProcess()); }   // idle from the start
    MSG msg; while (GetMessageW(&msg, nullptr, 0, 0) > 0) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    ReleaseMutex(mtx); LocalFree(argv);
    ExitProcess(0);   // worker threads may still be inside a device read; never tear down globals under them
}
