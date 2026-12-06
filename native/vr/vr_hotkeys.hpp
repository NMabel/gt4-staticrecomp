#pragma once
// Keyboard reads for the VR code (F2 menu, Home recentre, camera calibration keys).
// They use GetAsyncKeyState so they work while the player wears the headset and the game window has no focus, but then they
// also fired while the player typed in another app (F2 = rename in Explorer opened the VR menu invisibly). So a key counts only
// when the game, SteamVR / the VR runtime, or no window has the keyboard focus. GT4_VR_HOTKEYS_ANYWHERE=1 lifts the check.
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>

namespace gt4::vr::hotkeys {

namespace detail {

// Process image name (base name, lower case) of the window's process; empty when it cannot be read.
inline bool focus_is_vr_runtime(HWND hwnd, wchar_t *name_out, int name_cap) {
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  if (pid == 0) return false;
  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!process) return false;
  wchar_t path[MAX_PATH * 2] = {};
  DWORD size = static_cast<DWORD>(sizeof(path) / sizeof(path[0]));
  const BOOL ok = QueryFullProcessImageNameW(process, 0, path, &size);
  CloseHandle(process);
  if (!ok) return false;
  const wchar_t *base = path;
  for (const wchar_t *c = path; *c; ++c) {
    if (*c == L'\\' || *c == L'/') base = c + 1;
  }
  int i = 0;
  for (; base[i] && i < name_cap - 1; ++i) name_out[i] = base[i];
  name_out[i] = 0;
  static const wchar_t *const kRuntimeApps[] = {
      L"vrmonitor.exe",   L"vrcompositor.exe", L"vrserver.exe",   L"vrdashboard.exe",
      L"vrwebhelper.exe", L"vrstartup.exe",    L"steamtours.exe", L"OculusDash.exe",
      L"OVRServer_x64.exe", L"VirtualDesktop.Streamer.exe"};
  for (const wchar_t *app : kRuntimeApps) {
    if (_wcsicmp(name_out, app) == 0) return true;
  }
  return false;
}

inline bool anywhere() {
  static const bool value = [] {
    const char *env = std::getenv("GT4_VR_HOTKEYS_ANYWHERE");
    return env && env[0] == '1';
  }();
  return value;
}

// Last foreground window's name, for the one-time log.
inline void log_ignored(HWND hwnd) {
  static std::atomic<bool> logged{false};
  if (logged.exchange(true)) return;
  wchar_t name[MAX_PATH] = {};
  DWORD pid = 0;
  GetWindowThreadProcessId(hwnd, &pid);
  HANDLE process = pid ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid) : nullptr;
  if (process) {
    wchar_t path[MAX_PATH * 2] = {};
    DWORD size = static_cast<DWORD>(sizeof(path) / sizeof(path[0]));
    if (QueryFullProcessImageNameW(process, 0, path, &size)) {
      const wchar_t *base = path;
      for (const wchar_t *c = path; *c; ++c) {
        if (*c == L'\\' || *c == L'/') base = c + 1;
      }
      int i = 0;
      for (; base[i] && i < MAX_PATH - 1; ++i) name[i] = base[i];
      name[i] = 0;
    }
    CloseHandle(process);
  }
  std::fprintf(stderr,
               "[vr] a VR key was pressed while %ls had the keyboard focus: ignored (GT4_VR_HOTKEYS_ANYWHERE=1 allows it)\n",
               name[0] ? name : L"another app");
}

// Cache: the verdict for one foreground window, valid for 250 ms. Two threads call this; a race only recomputes.
inline std::atomic<std::uintptr_t> g_cache_hwnd{0};
inline std::atomic<std::int64_t> g_cache_time_ms{-1000000};
inline std::atomic<bool> g_cache_allowed{true};

}  // namespace detail

// Foreground window of this process, a VR runtime app, or none (or GT4_VR_HOTKEYS_ANYWHERE=1).
inline bool allowed() {
  if (detail::anywhere()) return true;
  HWND fg = GetForegroundWindow();
  if (!fg) return true;
  const std::int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();
  const std::uintptr_t key = reinterpret_cast<std::uintptr_t>(fg);
  if (detail::g_cache_hwnd.load() == key && now - detail::g_cache_time_ms.load() < 250) {
    return detail::g_cache_allowed.load();
  }
  DWORD pid = 0;
  GetWindowThreadProcessId(fg, &pid);
  bool result = false;
  if (pid == GetCurrentProcessId()) {
    result = true;
  } else {
    wchar_t name[MAX_PATH] = {};
    result = detail::focus_is_vr_runtime(fg, name, MAX_PATH);
  }
  detail::g_cache_allowed.store(result);
  detail::g_cache_time_ms.store(now);
  detail::g_cache_hwnd.store(key);
  return result;
}

// True when the key is held and the game, SteamVR, or no window has the keyboard focus.
inline bool down(int virtual_key) {
  if ((GetAsyncKeyState(virtual_key) & 0x8000) == 0) return false;
  if (allowed()) return true;
  detail::log_ignored(GetForegroundWindow());
  return false;
}

}  // namespace gt4::vr::hotkeys
