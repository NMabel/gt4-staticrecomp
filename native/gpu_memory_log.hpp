// A line in the game log about the video memory, once a minute (called from the window's VBlank step).
//
// Why: a PC VR session that slows down the longer it runs (2026-11-26) could be the card running out of memory (the game's
// images spill into system memory) or a leak. DXGI's video memory budget (what Windows lets this process use) and usage
// (what it uses now) tell the two apart, per memory segment: `local` is the card's own memory, `shared` the system
// memory the card borrows. Loaded dynamically, so nothing new is linked; the line is only printed when DXGI answers.
#pragma once

#include <windows.h>

#include <cstdint>
#include <cstdio>

namespace gt4::gpu_memory_log {

namespace detail {

struct Guid {
  std::uint32_t a;
  std::uint16_t b, c;
  std::uint8_t d[8];
};

// Vtable slots: IDXGIFactory1::EnumAdapters1 is 12 (IUnknown 0-2, IDXGIObject 3-6, IDXGIFactory 7-11); IDXGIAdapter1::GetDesc1
// is 10 (IDXGIAdapter 7-9); IDXGIAdapter3::QueryVideoMemoryInfo is 14 (IDXGIAdapter2 11, then
// RegisterHardwareContentProtectionTeardownStatusEvent 12, UnregisterHardwareContentProtectionTeardownStatus 13).
struct VideoMemoryInfo {
  std::uint64_t budget, current_usage, available_for_reservation, current_reservation;
};

inline bool query(int segment_group, VideoMemoryInfo &out) {
  using CreateFactory1 = HRESULT(WINAPI *)(const Guid &, void **);
  static HMODULE dxgi = LoadLibraryA("dxgi.dll");
  if (!dxgi) return false;
  static auto create = reinterpret_cast<CreateFactory1>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
  if (!create) return false;
  static void *adapter3 = [] () -> void * {
    const Guid factory1_id = {0x770aae78, 0xf26f, 0x4dba, {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}};
    const Guid adapter3_id = {0x645967a4, 0x1392, 0x4310, {0xa7, 0x98, 0x80, 0x53, 0xce, 0x3e, 0x93, 0xfd}};
    void *factory = nullptr;
    if (FAILED(create(factory1_id, &factory)) || !factory) return nullptr;
    using EnumAdapters1 = HRESULT(STDMETHODCALLTYPE *)(void *, UINT, void **);
    using GetDesc1 = HRESULT(STDMETHODCALLTYPE *)(void *, void *);
    using QueryInterface = HRESULT(STDMETHODCALLTYPE *)(void *, const Guid &, void **);
    void *best = nullptr;
    std::uint64_t best_memory = 0;
    for (UINT i = 0;; ++i) {
      void *adapter = nullptr;
      if (FAILED((*reinterpret_cast<EnumAdapters1 **>(factory))[12](factory, i, &adapter)) || !adapter) break;
      struct Desc1 {  // DXGI_ADAPTER_DESC1
        wchar_t description[128];
        UINT vendor, device, subsystem, revision;
        SIZE_T dedicated_video, dedicated_system, shared_system;
        LUID luid;
        UINT flags;
      } desc{};
      (*reinterpret_cast<GetDesc1 **>(adapter))[10](adapter, &desc);  // IDXGIAdapter1::GetDesc1
      void *adapter3_candidate = nullptr;
      if (desc.dedicated_video > best_memory &&
          SUCCEEDED((*reinterpret_cast<QueryInterface **>(adapter))[0](adapter, adapter3_id, &adapter3_candidate)) && adapter3_candidate) {
        best = adapter3_candidate;
        best_memory = desc.dedicated_video;
      }
    }
    return best;  // kept for the whole run
  }();
  if (!adapter3) return false;
  using QueryVideoMemoryInfo = HRESULT(STDMETHODCALLTYPE *)(void *, UINT, int, VideoMemoryInfo *);
  return SUCCEEDED((*reinterpret_cast<QueryVideoMemoryInfo **>(adapter3))[14](adapter3, 0, segment_group, &out));
}

// NVIDIA's management library (nvml.dll, part of the driver), loaded dynamically: temperature, graphics clock and the reasons
// the clock is held down (bit 0x1 idle, 0x4 power cap, 0x8 slowdown from heat, 0x20 hardware thermal, 0x40 power brake,
// 0x80 sync boost, 0x100 board limit, 0x200 low utilisation). False on any other card.
inline bool gpu_clock(unsigned &temperature_c, unsigned &graphics_mhz, unsigned &max_mhz, unsigned long long &reasons, unsigned &utilisation) {
  static HMODULE nvml = LoadLibraryA("nvml.dll");
  if (!nvml) return false;
  using Init = int(WINAPI *)();
  using ByIndex = int(WINAPI *)(unsigned, void **);
  using Temp = int(WINAPI *)(void *, int, unsigned *);
  using Clock = int(WINAPI *)(void *, int, unsigned *);
  using Reasons = int(WINAPI *)(void *, unsigned long long *);
  struct Util { unsigned gpu, memory; };
  using Utilisation = int(WINAPI *)(void *, Util *);
  static void *device = [] () -> void * {
    auto init = reinterpret_cast<Init>(GetProcAddress(nvml, "nvmlInit_v2"));
    auto by_index = reinterpret_cast<ByIndex>(GetProcAddress(nvml, "nvmlDeviceGetHandleByIndex_v2"));
    void *handle = nullptr;
    if (!init || !by_index || init() != 0 || by_index(0, &handle) != 0) return nullptr;
    return handle;
  }();
  if (!device) return false;
  auto temp = reinterpret_cast<Temp>(GetProcAddress(nvml, "nvmlDeviceGetTemperature"));
  auto clock = reinterpret_cast<Clock>(GetProcAddress(nvml, "nvmlDeviceGetClockInfo"));
  auto max_clock = reinterpret_cast<Clock>(GetProcAddress(nvml, "nvmlDeviceGetMaxClockInfo"));
  auto why = reinterpret_cast<Reasons>(GetProcAddress(nvml, "nvmlDeviceGetCurrentClocksThrottleReasons"));
  auto util = reinterpret_cast<Utilisation>(GetProcAddress(nvml, "nvmlDeviceGetUtilizationRates"));
  if (!temp || !clock || !max_clock || !why || !util) return false;
  Util u{};
  if (temp(device, 0, &temperature_c) != 0 || clock(device, 0, &graphics_mhz) != 0 || max_clock(device, 0, &max_mhz) != 0 ||
      why(device, &reasons) != 0 || util(device, &u) != 0) {
    return false;
  }
  utilisation = u.gpu;
  return true;
}

}  // namespace detail

// The card's own memory now: what this process uses and the budget Windows gives it, in MB (the PC VR resolution change checks
// it before the game resumes). False when DXGI does not answer.
inline bool card_memory_mb(double &used, double &budget) {
  detail::VideoMemoryInfo local{};
  if (!detail::query(0, local)) return false;
  constexpr double mb = 1.0 / (1024.0 * 1024.0);
  used = static_cast<double>(local.current_usage) * mb;
  budget = static_cast<double>(local.budget) * mb;
  return true;
}

// Call once per VBlank; prints a line every 3600 calls (a minute at 60 Hz), and the first after 600.
inline void tick() {
  static std::uint64_t calls = 0;
  ++calls;
  if (calls != 600 && calls % 3600 != 0) return;
  detail::VideoMemoryInfo local{}, shared{};
  if (!detail::query(0, local) || !detail::query(1, shared)) return;
  typedef struct {
    DWORD cb, PageFaultCount;
    SIZE_T PeakWorkingSetSize, WorkingSetSize, QuotaPeakPagedPoolUsage, QuotaPagedPoolUsage, QuotaPeakNonPagedPoolUsage,
        QuotaNonPagedPoolUsage, PagefileUsage, PeakPagefileUsage;
  } Counters;
  using GetProcessMemoryInfo = BOOL(WINAPI *)(HANDLE, Counters *, DWORD);
  static auto get = reinterpret_cast<GetProcessMemoryInfo>(GetProcAddress(GetModuleHandleA("kernel32.dll"), "K32GetProcessMemoryInfo"));
  Counters process{};
  process.cb = sizeof process;
  if (get) get(GetCurrentProcess(), &process, sizeof process);
  {
    unsigned temperature = 0, mhz = 0, max_mhz = 0, util = 0;
    unsigned long long reasons = 0;
    if (detail::gpu_clock(temperature, mhz, max_mhz, reasons, util)) {
      std::fprintf(stderr, "[gpuclock] minute %llu: %u C, graphics clock %u of %u MHz, load %u %%, clock held down by 0x%llX\n",
                   static_cast<unsigned long long>(calls / 3600), temperature, mhz, max_mhz, util, reasons);
    }
  }
  constexpr double mb = 1.0 / (1024.0 * 1024.0);
  std::fprintf(stderr,
               "[gpumem] minute %llu: card memory %.0f of %.0f MB budget (%s), system memory used by the card %.0f of %.0f MB; "
               "process working set %.0f MB, private %.0f MB\n",
               static_cast<unsigned long long>(calls / 3600), static_cast<double>(local.current_usage) * mb,
               static_cast<double>(local.budget) * mb, local.current_usage > local.budget ? "OVER" : "within",
               static_cast<double>(shared.current_usage) * mb, static_cast<double>(shared.budget) * mb,
               static_cast<double>(process.WorkingSetSize) * mb, static_cast<double>(process.PagefileUsage) * mb);
}

}  // namespace gt4::gpu_memory_log
