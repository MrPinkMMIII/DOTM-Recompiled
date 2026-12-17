// foobar - TF3 game patches applied as codegen mid-asm hooks.
//
// The hooks are declared by the code generator from [[entrypoint.midasm_hook]] entries in
// foobar_manifest.toml; the signatures here must match those entries exactly.
//
// Frame rate (based on the Xenia game-patches "Unlock FPS" patch for 415608A4 by Sowa_95, but
// keeping the engine's frame limiter alive so the game can never run faster than the target -
// UE3 physics misbehave at very high frame rates). The target is the `tf3_fps` cvar
// (F4 overlay -> TF3, or foobar.toml): 30 = the original game, 45, 60 (default).

#include <algorithm>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string>
#include <thread>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/types.h>

#if defined(_WIN32)
#include <windows.h>
#include <dxgi.h>
#include <intrin.h>
#include <timeapi.h>
#include <tlhelp32.h>
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "dxgi.lib")
#endif

#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

#if defined(TF3_PGO_GEN)
extern "C" int __llvm_profile_write_file(void);
#endif

REXCVAR_DEFINE_INT32(tf3_fps, 60, "TF3",
                     "Frame rate target: 0 = screen refresh rate at startup, 30 (original), 45 "
                     "or 60. 45 needs a 45 Hz screen (Steam Deck: refresh rate 45 Hz) and "
                     "applies after a restart; 30 and 60 apply at once")
    .range(0, 120);
REXCVAR_DEFINE_BOOL(tf3_fps_adaptive, false, "TF3",
                    "Free pacing only: when the target (45 or 60) cannot be held, run at an even 30 "
                    "FPS instead of an uneven 35-50, and go back up once frames are fast again");
REXCVAR_DEFINE_BOOL(tf3_16_10, false, "TF3",
                    "Native 16:10 picture: the game renders 1280x800 (Steam Deck screen) instead "
                    "of 1280x720. Applies after a restart")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(tf3_wait_backoff, true, "TF3",
                    "Sleep instead of spinning while the game waits for the GPU (saves CPU power)");
REXCVAR_DEFINE_BOOL(tf3_wine_cpu_fixes, true, "TF3",
                    "Proton / Steam Deck only: short precise sleeps instead of yield loops in GPU "
                    "waits (each yield is a syscall under Wine). The runtime's timer thread fix is "
                    "always on")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(tf3_perf_log, false, "TF3",
                    "Diagnostics: every 10 s log the busiest threads (CPU %) and where the "
                    "busiest one spends its time");
REXCVAR_DEFINE_INT32(tf3_perf_hot_threshold, 25, "TF3",
                     "tf3_perf_log: sample threads busier than this CPU %")
    .range(1, 100);
REXCVAR_DEFINE_BOOL(tf3_vblank_lock, false, "TF3",
                    "true: every frame waits for a guest vblank at the target rate - perfectly even "
                    "while the target is held, but a late frame waits a whole extra vblank (60 -> 30, "
                    "45 -> 22.5). false: guest vblanks at 240 Hz and the engine limiter keeps the "
                    "target - late frames are shown as soon as they are ready. Applies after a restart")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_INT32(tf3_vblank_wait, 0, "TF3",
                     "Replace IDXGIOutput::WaitForVBlank (the presenter's UI tick) with a timed "
                     "sleep at the screen refresh rate that also skips repaints of already shown frames: 0/1 = on, "
                     "-1 = never")
    .range(-1, 1);
REXCVAR_DEFINE_INT32(tf3_3d_scale, 0, "TF3",
                     "Resolution of the 3D scene in percent of the screen, upscaled afterwards "
                     "(menus and HUD stay sharp): 0 = as the game sets it (1040x592 = 81 % at "
                     "1280x720), 40-81 = override. Above 1040 pixels the scene no longer fits the "
                     "Xbox 360 EDRAM layout the game uses (the ground turned black at 100 %). "
                     "Applies after a restart")
    .range(0, 81)
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(tf3_pace_early, true, "TF3",
                    "Free pacing: wait at the start of a game frame (the engine's own limiter, before "
                    "it reads the controller) instead of holding the finished frame before it is shown - "
                    "the same frame rate with less input lag. Movies keep the old pacing");
REXCVAR_DEFINE_DOUBLE(tf3_tick_margin, 1.1, "TF3",
                      "Engine frame limiter = target x margin when vblank paces the frames "
                      "(1.0 = limiter and vblank both pace, which drops frames)")
    .range(1.0, 2.0);

namespace {

#if defined(_WIN32)
// The runtime never raises the Windows timer resolution, so Sleep(1) in its vblank thread can take
// up to 15.6 ms on Windows 10 and guest vblanks arrive in bursts. 1 ms timer for the whole run.
struct TimerResolution {
  TimerResolution() { timeBeginPeriod(1); }
  ~TimerResolution() { timeEndPeriod(1); }
} g_timer_resolution;
#endif

using Clock = std::chrono::steady_clock;

// Guest vblank rate (video_mode_refresh_rate), read once in TF3_ConfigureFrameRate.
double g_guest_refresh_hz = 60.0;

#if defined(_WIN32)
// The presenter's DXGIUITickThread loops on IDXGIOutput::WaitForVBlank to pace UI-thread painting.
// Under Proton (DXVK/vkd3d-proton dxgi) that call barely waits: on the Steam Deck the thread burned
// 50% of a core and the presenter repainted far more often than the game produced frames (gamescope
// counted ~45 presents/s at 20-30 game FPS), costing CPU and GPU power. Replacement: sleep until
// the next refresh of the screen, computed from its refresh rate.
double g_vblank_period_s = 1.0 / 60.0;
// UI ticks let through (each one = at most one present); shown in the "TF3 FPS" line.
std::atomic<uint32_t> g_ui_ticks{0};

double NowSeconds() {
  static const double qpf = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return double(f.QuadPart);
  }();
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  return double(now.QuadPart) / qpf;
}

// The presenter paints (presents) on UI ticks only - a new guest frame just marks a repaint as
// needed and waits for the next tick. With ticks at the screen refresh rate every refresh without a
// new guest frame re-presented the old one (scaling + FXAA): on the Steam Deck gamescope counted
// 90 presents/s at 45 game FPS. The patched GPU plugin signals an event after each guest swap;
// a tick is let through as soon as it fires (one present per new frame, no added latency), or after
// 100 ms without one so the UI still updates when the game shows no new frames.
// Without the event (unpatched plugin) ticks fall back to the screen refresh rate.
HANDLE GuestOutputEvent() {
  static HANDLE event = nullptr;
  if (!event) {
    if (HMODULE plugin = GetModuleHandleW(L"rexgpu-xenos.dll")) {
      using EventFn = void* (*)();
      if (auto get = reinterpret_cast<EventFn>(GetProcAddress(plugin, "tf3_guest_output_event"))) {
        event = static_cast<HANDLE>(get());
      }
    }
  }
  return event;
}

// Tells the patched plugin when the game handed a frame to D3D, for its "TF3 latency" / "TF3 pacing"
// log lines (input lag after the swap; how the frames would sit on 60/90/120 Hz screens).
void NoteGuestSwap() {
  using NoteFn = void (*)(int64_t);
  static NoteFn note = [] {
    HMODULE plugin = GetModuleHandleW(L"rexgpu-xenos.dll");
    return plugin ? reinterpret_cast<NoteFn>(GetProcAddress(plugin, "tf3_note_guest_swap")) : nullptr;
  }();
  if (!note) return;
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  note(t.QuadPart);
}

HRESULT STDMETHODCALLTYPE TimedWaitForVBlank(IDXGIOutput*) {
  g_ui_ticks.fetch_add(1, std::memory_order_relaxed);
  if (HANDLE event = GuestOutputEvent()) {
    WaitForSingleObject(event, 100);
    return S_OK;
  }
  const double t = NowSeconds();
  const double next = (std::floor(t / g_vblank_period_s) + 1.0) * g_vblank_period_s;
  Sleep(DWORD(std::max(1.0, std::round((next - t) * 1000.0))));
  return S_OK;
}

// Patches slot 10 (WaitForVBlank: IUnknown 0-2, IDXGIObject 3-6, GetDesc 7, GetDisplayModeList 8,
// FindClosestMatchingMode 9) of the vtable shared by every IDXGIOutput of this dxgi.dll, so the
// outputs the presenter enumerates later use it too.
bool InstallTimedWaitForVBlank(int refresh_hz) {
  g_vblank_period_s = 1.0 / std::clamp(refresh_hz > 1 ? refresh_hz : 60, 24, 240);
  IDXGIFactory1* factory = nullptr;
  if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) {
    return false;
  }
  bool patched = false;
  IDXGIAdapter1* adapter = nullptr;
  for (UINT a = 0; !patched && factory->EnumAdapters1(a, &adapter) == S_OK; ++a) {
    IDXGIOutput* output = nullptr;
    if (adapter->EnumOutputs(0, &output) == S_OK) {
      void** vtable = *reinterpret_cast<void***>(output);
      DWORD old_protect;
      if (VirtualProtect(&vtable[10], sizeof(void*), PAGE_READWRITE, &old_protect)) {
        vtable[10] = reinterpret_cast<void*>(&TimedWaitForVBlank);
        VirtualProtect(&vtable[10], sizeof(void*), old_protect, &old_protect);
        patched = true;
      }
      output->Release();
    }
    adapter->Release();
  }
  factory->Release();
  return patched;
}
#endif
// tf3_fps = 0: the screen refresh rate seen at startup (60 if unknown).
int g_auto_fps = 60;
// Back buffer height: 720 (original) or 800 (tf3_16_10). Set once in TF3_ConfigureFrameRate.
int g_render_height = 720;

int TargetFps() {
  const int fps = REXCVAR_GET(tf3_fps);
  return fps == 0 ? g_auto_fps : std::clamp(fps, 20, 120);
}

// Adaptive frame rate (tf3_fps_adaptive, free pacing only). A target the machine cannot hold gives
// frames of mixed length (Steam Deck heavy scenes at 60: 26-48 ms); a steady 30 looks smoother.
// 30 = the console's own rate, and it divides 60, 90 and 120 Hz screens.
constexpr int kAdaptiveLowFps = 30;
bool g_adaptive_low = false;  // running at kAdaptiveLowFps instead of the target

int EffectiveFps() {
  const int fps = TargetFps();
  return g_adaptive_low && fps > kAdaptiveLowFps ? kAdaptiveLowFps : fps;
}

// Called once per frame with the frame's work time: from the release of the previous frame to the
// arrival of this one at the swap (game + render + waiting for the GPU, without the pacing sleep).
// Down when a quarter of the frames in 1 s missed the target's period by 10 %; up when 95 % of the
// frames in the up window fit into 85 % of it (the margin keeps it from flipping back and forth).
// Scenes the game itself caps at 30 (title screen) look fast at 30 and slow at 60, so an up switch
// that falls back within 10 s doubles the up window (3 s ... 60 s) instead of flipping every 4 s.
void AdaptFrameRate(double work_s, double now) {
  static double window_start = 0.0;
  static int frames = 0, slow = 0, fast = 0;
  static double up_window = 3.0;
  static double high_since = 0.0;  // time of the last switch up
  const int target = TargetFps();
  if (!REXCVAR_GET(tf3_fps_adaptive) || target <= kAdaptiveLowFps) {
    g_adaptive_low = false;
    frames = slow = fast = 0;
    window_start = now;
    return;
  }
  const double period = 1.0 / target;
  ++frames;
  if (work_s > period * 1.10) ++slow;
  if (work_s < period * 0.85) ++fast;
  if (window_start == 0.0) window_start = now;
  if (now - window_start < (g_adaptive_low ? up_window : 1.0)) return;
  const bool flip = g_adaptive_low ? fast >= frames * 0.95 : slow * 4 >= frames;
  if (flip) {
    g_adaptive_low = !g_adaptive_low;
    if (!g_adaptive_low) {
      high_since = now;
    } else {
      up_window = high_since > 0.0 && now - high_since < 10.0 ? std::min(up_window * 2.0, 60.0) : 3.0;
    }
    REXLOG_INFO("TF3: adaptive frame rate -> {} FPS ({} of {} frames {} than {:.1f} ms){}",
                EffectiveFps(), g_adaptive_low ? slow : fast, frames,
                g_adaptive_low ? "slower" : "faster",
                (g_adaptive_low ? 1.10 : 0.85) * period * 1000.0,
                g_adaptive_low ? ", next try up after " + std::to_string(int(up_window)) + " s" : "");
  }
  frames = slow = fast = 0;
  window_start = now;
}

// Refresh rate of the primary display in Hz, 0 if unknown. Under Proton on the Steam Deck this is
// the gamescope output, i.e. the "Refresh rate" setting of the Deck's performance overlay.
int DisplayRefreshHz() {
#if defined(_WIN32)
  DEVMODEW mode = {};
  mode.dmSize = sizeof(mode);
  if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1) {
    return int(mode.dmDisplayFrequency);
  }
#endif
  return 0;
}

// Present interval (in guest vblanks) that gives the target frame rate.
// Free pacing (tf3_vblank_lock = false): guest vblanks far faster than any target, so they do not
// pace (or delay) frames at all - the engine frame limiter does.
constexpr int kFreePacingRefreshHz = 240;
bool g_vblank_lock = false;  // tf3_vblank_lock, read once in TF3_ConfigureFrameRate

int PresentInterval(int fps) {
  if (!g_vblank_lock) return 1;
  return fps * 2 <= g_guest_refresh_hz + 0.5 ? 2 : 1;
}

// Frame statistics: TF3_FrameRateMode runs once per presented frame (it is in the swap path), so
// it doubles as an FPS / frame-time meter. Logged every 2 s:
//   TF3 FPS: <fps> | frame avg <ms> max <ms> | hitches <n>   (hitch = frame > 2x the average)
// Only the swap thread calls it, so no synchronisation is needed.
constexpr int kMaxFrames = 1024;
double g_frame_ms[kMaxFrames];
int g_frame_count = 0;
Clock::time_point g_last_frame{};
Clock::time_point g_window_start{};

// Time spent waiting per frame, for the TF3 FPS line: in the engine's limiter (before the game reads
// input) and in the swap pacer (a finished frame held back = input lag).
std::atomic<int64_t> g_limiter_wait_us{0};     // since the last swap (AdaptFrameRate)
std::atomic<int64_t> g_limiter_wait_log_us{0};  // since the last log line
std::atomic<int64_t> g_limiter_last_us{0};      // NowSeconds() of the last limiter exit, in us
double g_swap_wait_log_ms = 0.0;

void CountFrame() {
  const Clock::time_point now = Clock::now();
  if (g_last_frame == Clock::time_point{}) {
    g_last_frame = g_window_start = now;
    return;
  }
  const double dt = std::chrono::duration<double, std::milli>(now - g_last_frame).count();
  g_last_frame = now;
  if (g_frame_count < kMaxFrames) g_frame_ms[g_frame_count++] = dt;
  const double window_ms = std::chrono::duration<double, std::milli>(now - g_window_start).count();
  if (window_ms < 2000.0) return;
  double sum = 0.0, max_ms = 0.0;
  for (int i = 0; i < g_frame_count; ++i) {
    sum += g_frame_ms[i];
    max_ms = std::max(max_ms, g_frame_ms[i]);
  }
  const double avg = g_frame_count ? sum / g_frame_count : 0.0;
  int hitches = 0;
  for (int i = 0; i < g_frame_count; ++i) {
    if (g_frame_ms[i] > 2.0 * avg) ++hitches;
  }
#if defined(_WIN32)
  const uint32_t ticks = g_ui_ticks.exchange(0, std::memory_order_relaxed);
#else
  const uint32_t ticks = 0;
#endif
  const double frames = std::max(1, g_frame_count);
  REXLOG_INFO("TF3 FPS: {:.1f} | frame avg {:.1f} max {:.1f} ms | hitches {} | ui ticks {:.1f}/s | wait/frame: "
              "limiter {:.1f} swap {:.1f} ms{}",
              g_frame_count * 1000.0 / window_ms, avg, max_ms, hitches, ticks * 1000.0 / window_ms,
              g_limiter_wait_log_us.exchange(0) / 1000.0 / frames, g_swap_wait_log_ms / frames,
              REXCVAR_GET(tf3_fps_adaptive) ? " | target " + std::to_string(EffectiveFps()) : "");
  g_swap_wait_log_ms = 0.0;
  g_frame_count = 0;
  g_window_start = now;
}

// GPU wait loops of the game spin on the CPU (fine on the Xbox 360, but here it pins a host core
// at 100% while the GPU is busy; on the Steam Deck that steals power budget from the GPU).
// Called once per iteration of such a loop while the GPU is not ready: spin briefly, then yield,
// then sleep ~1 ms per iteration. A gap of more than 200 us since the previous iteration means a
// new wait has begun.
#if defined(_WIN32)
// Also true with the environment variable TF3_FORCE_WINE_FIXES=1 (to test the Proton paths on
// Windows).
bool RunningUnderWine() {
  static const bool wine =
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr ||
      GetEnvironmentVariableW(L"TF3_FORCE_WINE_FIXES", nullptr, 0) > 0;
  return wine;
}

void CountShortSleep();  // tf3_perf_log counter, defined with the import counters

// Relative sleep in microseconds. Under Wine it lasts about as long as asked (Linux timers); on
// Windows it is rounded up to the timer resolution (~1 ms).
void ShortSleep(int microseconds) {
  CountShortSleep();
  using NtDelayExecutionFn = LONG(NTAPI*)(BOOLEAN, PLARGE_INTEGER);
  static const auto delay = reinterpret_cast<NtDelayExecutionFn>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtDelayExecution"));
  LARGE_INTEGER interval;
  interval.QuadPart = -10LL * microseconds;
  if (delay) {
    delay(FALSE, &interval);
  } else {
    Sleep(0);
  }
}

// TSC ticks per microsecond, measured at startup (0 = not measured). Reading the TSC is a single
// instruction; QueryPerformanceCounter may be a syscall under Wine.
double g_tsc_per_us = 0.0;

void CalibrateTsc() {
  LARGE_INTEGER freq, a, b;
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&a);
  const uint64_t t0 = __rdtsc();
  Sleep(20);
  QueryPerformanceCounter(&b);
  const uint64_t t1 = __rdtsc();
  const double us = double(b.QuadPart - a.QuadPart) * 1e6 / double(freq.QuadPart);
  if (us > 0 && t1 > t0) g_tsc_per_us = double(t1 - t0) / us;
}
#endif

struct WaitBackoff {
  Clock::time_point start{};
  Clock::time_point last{};
  uint64_t start_tsc = 0;
  uint64_t last_tsc = 0;

  // Under Wine every yield is a syscall and the yield phase kept a core busy (the render thread
  // at 60-78 % on the Steam Deck): spin ~20 us without syscalls, then sleep in 100 us steps
  // (precise on Linux), after 2 ms in 500 us steps.
  void StepWine() {
#if defined(_WIN32)
    const uint64_t us = uint64_t(g_tsc_per_us);
    const uint64_t now = __rdtsc();
    if (now - last_tsc > 1000 * us) start_tsc = now;
    const uint64_t waited = now - start_tsc;
    if (waited < 20 * us) {
      for (int i = 0; i < 16; ++i) _mm_pause();
    } else {
      ShortSleep(waited < 2000 * us ? 100 : 500);
    }
    last_tsc = __rdtsc();
#endif
  }

  void Step() {
    if (!REXCVAR_GET(tf3_wait_backoff)) return;
#if defined(_WIN32)
    if (g_tsc_per_us > 0 && RunningUnderWine() && REXCVAR_GET(tf3_wine_cpu_fixes)) {
      StepWine();
      return;
    }
#endif
    const Clock::time_point now = Clock::now();
    if (now - last > std::chrono::microseconds(200)) start = now;
    const auto waited = now - start;
    if (waited >= std::chrono::microseconds(300)) {
#if defined(_WIN32)
      Sleep(1);
#else
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
#endif
    } else if (waited >= std::chrono::microseconds(50)) {
      std::this_thread::yield();
    }
    last = Clock::now();
  }
};

thread_local WaitBackoff t_query_wait;
thread_local WaitBackoff t_gpu_wait;

#if defined(_WIN32)
// tf3_perf_log: a background thread that every 10 s logs
//   TF3 cpu: total N% | 95% 'name' (tid) | ...                (per-thread CPU over the interval)
//   TF3 hot 'name': 41% foobar.exe+0x12340 | 20% ntdll.dll+0x... (instruction pointer samples)
// Plain Win32 (works under Proton), to find what keeps the CPU busy on the Steam Deck. Offsets in
// foobar.exe are resolved with the linker map of the same build (foobar.map).
std::wstring ModuleOffset(DWORD64 addr) {
  HMODULE module = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                              GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(addr), &module) ||
      !module) {
    wchar_t buf[32];
    swprintf(buf, 32, L"0x%llX", static_cast<unsigned long long>(addr));
    return buf;
  }
  wchar_t path[MAX_PATH] = {};
  GetModuleFileNameW(module, path, MAX_PATH);
  const wchar_t* name = wcsrchr(path, L'\\');
  name = name ? name + 1 : path;
  const DWORD64 rva = addr - reinterpret_cast<DWORD64>(module);
  wchar_t buf[MAX_PATH + 160];
  // System modules (Wine's ntdll, win32u, ...) have no map here: name the nearest export below.
  if (_wcsicmp(name, L"foobar.exe") && _wcsicmp(name, L"rexruntime.dll") &&
      _wcsicmp(name, L"rexgpu-xenos.dll")) {
    auto base = reinterpret_cast<const BYTE*>(module);
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
        base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (dir.VirtualAddress && dir.Size) {
      auto exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
      auto functions = reinterpret_cast<const DWORD*>(base + exports->AddressOfFunctions);
      auto names = reinterpret_cast<const DWORD*>(base + exports->AddressOfNames);
      auto ordinals = reinterpret_cast<const WORD*>(base + exports->AddressOfNameOrdinals);
      DWORD best_rva = 0;
      const char* best = nullptr;
      for (DWORD i = 0; i < exports->NumberOfNames; ++i) {
        const DWORD f = functions[ordinals[i]];
        if (f <= rva && f > best_rva) {
          best_rva = f;
          best = reinterpret_cast<const char*>(base + names[i]);
        }
      }
      if (best) {
        swprintf(buf, std::size(buf), L"%ls!%hs+0x%llX", name, best,
                 static_cast<unsigned long long>(rva - best_rva));
        return buf;
      }
    }
  }
  swprintf(buf, std::size(buf), L"%ls+0x%llX", name, static_cast<unsigned long long>(rva));
  return buf;
}

// Whole loaded image of a module (nullptr = foobar.exe).
struct ImageRange {
  DWORD64 begin = 0, end = 0;
  explicit ImageRange(const wchar_t* name) {
    auto base = reinterpret_cast<const BYTE*>(GetModuleHandleW(name));
    if (!base) return;
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
        base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    begin = DWORD64(base);
    end = begin + nt->OptionalHeader.SizeOfImage;
  }
  bool Contains(DWORD64 a) const { return a >= begin && a < end; }
};

std::wstring ThreadName(HANDLE thread);

// Call counters on the imports of the runtime and the GPU plugin (IAT patching), to see how often
// they sleep, yield, wait and signal - each of these is a Wine syscall on the Steam Deck.
struct ImportCounter {
  const char* name;
  void* original = nullptr;
  std::atomic<uint64_t> calls{0};
  uint64_t last = 0;
};
ImportCounter g_import_counters[] = {
    {"SwitchToThread"},          {"Sleep"},
    {"SleepEx"},                 {"WaitForSingleObject"},
    {"WaitForSingleObjectEx"},   {"WaitForMultipleObjects"},
    {"WaitForMultipleObjectsEx"}, {"SetEvent"},
    {"ReleaseSemaphore"},        {"QueryPerformanceCounter"},
    {"VirtualProtect"},          {"PeekMessageW"},
    {"MsgWaitForMultipleObjectsEx"}, {"SleepConditionVariableSRW"},
    {"WakeConditionVariable"},   {"WakeAllConditionVariable"},
    // Not imports: the runtime gets these with GetProcAddress (counted in the XInput wrappers).
    {"XInputGetState"},          {"XInputSetState"},
    {"XInputSetState skipped"},  {"XInputGetCapabilities"},
    {"XInputGetCapabilities cached"}, {"XInputGetKeystroke"},
    {"ShortSleep"},  // not an import: our own NtDelayExecution sleeps (counted in ShortSleep)
};
constexpr size_t kQpcCounter = 9;
constexpr size_t kXInputCounter = 16;  // first of the six XInput counters
constexpr size_t kShortSleepCounter = std::size(g_import_counters) - 1;

// Per-thread copies of the counters, to name the threads that make the calls.
struct ThreadCalls {
  DWORD tid = GetCurrentThreadId();
  std::atomic<uint64_t> calls[std::size(g_import_counters)] = {};
  uint64_t last[std::size(g_import_counters)] = {};
};
std::mutex g_thread_calls_mutex;
std::vector<ThreadCalls*> g_thread_calls;  // never freed (a few hundred bytes per thread)

ThreadCalls& CurrentThreadCalls() {
  thread_local ThreadCalls* calls = [] {
    auto* c = new ThreadCalls;
    std::lock_guard<std::mutex> lock(g_thread_calls_mutex);
    g_thread_calls.push_back(c);
    return c;
  }();
  return *calls;
}

void CountShortSleep() {
  ImportCounter& c = g_import_counters[kShortSleepCounter];
  if (!c.original) return;  // counting starts with the other import counters
  c.calls.fetch_add(1, std::memory_order_relaxed);
  CurrentThreadCalls().calls[kShortSleepCounter].fetch_add(1, std::memory_order_relaxed);
}

template <size_t I, typename R, typename... A>
R WINAPI CountedImport(A... args) {
  g_import_counters[I].calls.fetch_add(1, std::memory_order_relaxed);
  CurrentThreadCalls().calls[I].fetch_add(1, std::memory_order_relaxed);
  return reinterpret_cast<R(WINAPI*)(A...)>(g_import_counters[I].original)(args...);
}

void* CountedImportFor(size_t i) {
  switch (i) {
    case 0: return reinterpret_cast<void*>(&CountedImport<0, BOOL>);
    case 1: return reinterpret_cast<void*>(&CountedImport<1, void, DWORD>);
    case 2: return reinterpret_cast<void*>(&CountedImport<2, DWORD, DWORD, BOOL>);
    case 3: return reinterpret_cast<void*>(&CountedImport<3, DWORD, HANDLE, DWORD>);
    case 4: return reinterpret_cast<void*>(&CountedImport<4, DWORD, HANDLE, DWORD, BOOL>);
    case 5: return reinterpret_cast<void*>(
        &CountedImport<5, DWORD, DWORD, const HANDLE*, BOOL, DWORD>);
    case 6: return reinterpret_cast<void*>(
        &CountedImport<6, DWORD, DWORD, const HANDLE*, BOOL, DWORD, BOOL>);
    case 7: return reinterpret_cast<void*>(&CountedImport<7, BOOL, HANDLE>);
    case 8: return reinterpret_cast<void*>(&CountedImport<8, BOOL, HANDLE, LONG, LPLONG>);
    case 9: return reinterpret_cast<void*>(&CountedImport<9, BOOL, LARGE_INTEGER*>);
    case 10: return reinterpret_cast<void*>(&CountedImport<10, BOOL, LPVOID, SIZE_T, DWORD, PDWORD>);
    case 11: return reinterpret_cast<void*>(
        &CountedImport<11, BOOL, LPMSG, HWND, UINT, UINT, UINT>);
    case 12: return reinterpret_cast<void*>(
        &CountedImport<12, DWORD, DWORD, const HANDLE*, DWORD, DWORD, DWORD>);
    case 13: return reinterpret_cast<void*>(
        &CountedImport<13, BOOL, PCONDITION_VARIABLE, PSRWLOCK, DWORD, ULONG>);
    case 14: return reinterpret_cast<void*>(&CountedImport<14, void, PCONDITION_VARIABLE>);
    case 15: return reinterpret_cast<void*>(&CountedImport<15, void, PCONDITION_VARIABLE>);
  }
  return nullptr;
}

// Calls f(import name, IAT slot) for every by-name import of a loaded module.
template <typename F>
void ForEachImport(const wchar_t* module_name, F&& f) {
  auto base = reinterpret_cast<BYTE*>(GetModuleHandleW(module_name));
  if (!base) return;
  auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(
      base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
  const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
  if (!dir.VirtualAddress) return;
  for (auto imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); imp->Name;
       ++imp) {
    auto names = reinterpret_cast<IMAGE_THUNK_DATA*>(
        base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
    auto slots = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
    for (; names->u1.AddressOfData; ++names, ++slots) {
      if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
      auto by_name = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
      f(reinterpret_cast<const char*>(by_name->Name), reinterpret_cast<void**>(&slots->u1.Function));
    }
  }
}

void PatchImportSlot(void** slot, void* value) {
  DWORD old = 0;
  if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) {
    InterlockedExchangePointer(slot, value);
    VirtualProtect(slot, sizeof(void*), old, &old);
  }
}

// The runtime's timer thread runs one 1 ms timer (KeTimeStampBundle, the guest tick count) and
// waits for it in a disruptor spin_wait loop: ~4000 pause instructions at the start of every wait
// (~0.1 ms, i.e. 10-15 % of a core at 1000 waits/s, on Windows too), then std::this_thread::yield()
// (msvcp140: SwitchToThread, Wine: Sleep(0)) with a 1 ms sleep every 20th spin. Under Wine the
// yields alone kept 16-30 % of a Steam Deck core busy. For that thread only: the pause phase is
// skipped (spin_wait skips it when hardware_concurrency() is 1) and a yield becomes a 1 ms sleep,
// so it wakes about once per tick.
bool IsTimerThread() {
  thread_local int timer_thread = -1;
  if (timer_thread < 0) {
    timer_thread = ThreadName(GetCurrentThread()) == L"rex::thread::TimerQueue" ? 1 : 0;
  }
  return timer_thread != 0;
}

using HardwareConcurrencyFn = unsigned(__cdecl*)();
HardwareConcurrencyFn g_real_hardware_concurrency = nullptr;

unsigned __cdecl TimerAwareHardwareConcurrency() {
  return IsTimerThread() ? 1 : g_real_hardware_concurrency();
}

using SwitchToThreadFn = BOOL(WINAPI*)();
SwitchToThreadFn g_real_switch_to_thread = nullptr;

BOOL WINAPI TimerAwareSwitchToThread() {
  if (IsTimerThread()) {
    ShortSleep(1000);
    return TRUE;
  }
  if (g_import_counters[0].original) return CountedImport<0, BOOL>();
  return g_real_switch_to_thread();
}

// Wine's msvcp140 implements std::this_thread::yield() as Sleep(0) (16k calls/s from the timer
// thread on the Steam Deck), so Sleep(0) is redirected the same way.
using SleepFn = void(WINAPI*)(DWORD);
SleepFn g_real_sleep = nullptr;

void WINAPI TimerAwareSleep(DWORD milliseconds) {
  if (milliseconds == 0 && IsTimerThread()) {
    ShortSleep(1000);
    return;
  }
  if (g_import_counters[1].original) return CountedImport<1, void, DWORD>(milliseconds);
  g_real_sleep(milliseconds);
}

// Returns which imports were redirected, e.g. "_Thrd_hardware_concurrency SwitchToThread Sleep".
std::string InstallTimerThreadYieldFix() {
  std::string patched;
  ForEachImport(L"rexruntime.dll", [&](const char* name, void** slot) {
    if (strcmp(name, "_Thrd_hardware_concurrency") == 0) {
      g_real_hardware_concurrency = reinterpret_cast<HardwareConcurrencyFn>(*slot);
      PatchImportSlot(slot, reinterpret_cast<void*>(&TimerAwareHardwareConcurrency));
      patched += " _Thrd_hardware_concurrency";
    }
  });
  ForEachImport(L"msvcp140.dll", [&](const char* name, void** slot) {
    if (strcmp(name, "SwitchToThread") == 0) {
      g_real_switch_to_thread = reinterpret_cast<SwitchToThreadFn>(*slot);
      PatchImportSlot(slot, reinterpret_cast<void*>(&TimerAwareSwitchToThread));
      patched += " SwitchToThread";
    } else if (strcmp(name, "Sleep") == 0) {
      g_real_sleep = reinterpret_cast<SleepFn>(*slot);
      PatchImportSlot(slot, reinterpret_cast<void*>(&TimerAwareSleep));
      patched += " Sleep";
    }
  });
  return patched.empty() ? std::string(" none") : patched;
}

// Counts a call in counter i (and its thread) while the perf log counters are on.
void CountCall(size_t i) {
  ImportCounter& c = g_import_counters[i];
  if (!c.original) return;
  c.calls.fetch_add(1, std::memory_order_relaxed);
  CurrentThreadCalls().calls[i].fetch_add(1, std::memory_order_relaxed);
}

// Proton: QueryPerformanceCounter is a Wine syscall (~0.3-1 us), and the guest reads its time base
// (mftb -> Clock::QueryGuestTickCount -> QPC) 100-550k times per second on the main thread (Deck log
// of 11-05). The runtime's QPC import is answered from the TSC instead: the QPC value at install plus
// the TSC ticks since then, scaled to the QPC frequency (invariant TSC only; calibrated over 100 ms,
// so it drifts from the real QPC by a few ppm, far below anything the game or the pacing notices).
struct TscQpc {
  int64_t qpc0 = 0;
  uint64_t tsc0 = 0;
  double qpc_per_tsc = 0.0;
};
TscQpc g_tsc_qpc;

BOOL WINAPI TscQueryPerformanceCounter(LARGE_INTEGER* out) {
  CountCall(kQpcCounter);
  out->QuadPart =
      g_tsc_qpc.qpc0 + int64_t(double(__rdtsc() - g_tsc_qpc.tsc0) * g_tsc_qpc.qpc_per_tsc);
  return TRUE;
}

bool InstallTscQpc() {
  int regs[4] = {};
  __cpuid(regs, 0x80000000);
  if (unsigned(regs[0]) < 0x80000007u) return false;
  __cpuid(regs, 0x80000007);
  if (!(regs[3] & (1 << 8))) return false;  // no invariant TSC
  LARGE_INTEGER freq, a, b;
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&a);
  const uint64_t t0 = __rdtsc();
  Sleep(100);
  QueryPerformanceCounter(&b);
  const uint64_t t1 = __rdtsc();
  if (t1 <= t0 || b.QuadPart <= a.QuadPart) return false;
  g_tsc_qpc.qpc_per_tsc = double(b.QuadPart - a.QuadPart) / double(t1 - t0);
  g_tsc_qpc.qpc0 = b.QuadPart;
  g_tsc_qpc.tsc0 = t1;
  bool patched = false;
  ForEachImport(L"rexruntime.dll", [&](const char* name, void** slot) {
    if (strcmp(name, "QueryPerformanceCounter") == 0) {
      PatchImportSlot(slot, reinterpret_cast<void*>(&TscQueryPerformanceCounter));
      patched = true;
    }
  });
  return patched;
}

// XInput, reached through the runtime's GetProcAddress (its driver loads xinput1_4.dll itself).
// Under Wine XInputSetState is a synchronous HID output report (NtDeviceIoControlFile), and the game
// sets the vibration every frame (2-5 % of the Steam Deck main thread): a value equal to the last one
// sent is not sent again (but at least every 500 ms). XInputGetCapabilities results are kept for
// 500 ms (the keystroke path asks for them on every call); connecting a pad shows up that much later.
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, void*);
using XInputSetStateFn = DWORD(WINAPI*)(DWORD, void*);
using XInputGetCapabilitiesFn = DWORD(WINAPI*)(DWORD, DWORD, void*);
using XInputGetKeystrokeFn = DWORD(WINAPI*)(DWORD, DWORD, void*);
using GetProcAddressFn = FARPROC(WINAPI*)(HMODULE, LPCSTR);
XInputGetStateFn g_xi_get_state = nullptr;
XInputGetStateFn g_xi_get_state_ex = nullptr;
XInputSetStateFn g_xi_set_state = nullptr;
XInputGetCapabilitiesFn g_xi_get_caps = nullptr;
XInputGetKeystrokeFn g_xi_get_keystroke = nullptr;
GetProcAddressFn g_real_get_proc_address = nullptr;

constexpr int kXInputSlots = 4;
constexpr uint64_t kXInputHoldMs = 500;
std::mutex g_xi_mutex;
struct XInputSlotCache {
  uint32_t vibration = 0;  // left | right << 16 of the last report sent
  uint64_t vibration_ms = 0;
  bool vibration_valid = false;
  DWORD caps_flags = 0;
  DWORD caps_result = 0;
  uint8_t caps[20] = {};  // XINPUT_CAPABILITIES
  uint64_t caps_ms = 0;
  bool caps_valid = false;
} g_xi_cache[kXInputSlots];

DWORD WINAPI TF3XInputGetState(DWORD user, void* state) {
  CountCall(kXInputCounter + 0);
  return g_xi_get_state(user, state);
}

DWORD WINAPI TF3XInputGetStateEx(DWORD user, void* state) {
  CountCall(kXInputCounter + 0);
  return g_xi_get_state_ex(user, state);
}

DWORD WINAPI TF3XInputSetState(DWORD user, void* vibration) {
  if (user < kXInputSlots && vibration) {
    const auto* v = static_cast<const WORD*>(vibration);
    const uint32_t value = v[0] | (uint32_t(v[1]) << 16);
    const uint64_t now = GetTickCount64();
    std::lock_guard<std::mutex> lock(g_xi_mutex);
    XInputSlotCache& c = g_xi_cache[user];
    if (c.vibration_valid && c.vibration == value && now - c.vibration_ms < kXInputHoldMs) {
      CountCall(kXInputCounter + 2);
      return ERROR_SUCCESS;
    }
    CountCall(kXInputCounter + 1);
    const DWORD result = g_xi_set_state(user, vibration);
    c.vibration_valid = result == ERROR_SUCCESS;
    c.vibration = value;
    c.vibration_ms = now;
    return result;
  }
  CountCall(kXInputCounter + 1);
  return g_xi_set_state(user, vibration);
}

DWORD WINAPI TF3XInputGetCapabilities(DWORD user, DWORD flags, void* caps) {
  if (user < kXInputSlots && caps) {
    const uint64_t now = GetTickCount64();
    std::lock_guard<std::mutex> lock(g_xi_mutex);
    XInputSlotCache& c = g_xi_cache[user];
    if (c.caps_valid && c.caps_flags == flags && now - c.caps_ms < kXInputHoldMs) {
      CountCall(kXInputCounter + 4);
      if (c.caps_result == ERROR_SUCCESS) memcpy(caps, c.caps, sizeof(c.caps));
      return c.caps_result;
    }
    CountCall(kXInputCounter + 3);
    const DWORD result = g_xi_get_caps(user, flags, caps);
    c.caps_valid = true;
    c.caps_flags = flags;
    c.caps_result = result;
    c.caps_ms = now;
    if (result == ERROR_SUCCESS) memcpy(c.caps, caps, sizeof(c.caps));
    return result;
  }
  CountCall(kXInputCounter + 3);
  return g_xi_get_caps(user, flags, caps);
}

DWORD WINAPI TF3XInputGetKeystroke(DWORD user, DWORD reserved, void* keystroke) {
  CountCall(kXInputCounter + 5);
  return g_xi_get_keystroke(user, reserved, keystroke);
}

FARPROC WINAPI TF3GetProcAddress(HMODULE module, LPCSTR name) {
  const FARPROC p = g_real_get_proc_address(module, name);
  if (!p || module != GetModuleHandleW(L"xinput1_4.dll")) return p;
  if (IS_INTRESOURCE(name)) {
    if (LOWORD(reinterpret_cast<uintptr_t>(name)) == 100) {  // XInputGetStateEx
      g_xi_get_state_ex = reinterpret_cast<XInputGetStateFn>(p);
      return reinterpret_cast<FARPROC>(&TF3XInputGetStateEx);
    }
    return p;
  }
  if (strcmp(name, "XInputGetState") == 0) {
    g_xi_get_state = reinterpret_cast<XInputGetStateFn>(p);
    return reinterpret_cast<FARPROC>(&TF3XInputGetState);
  }
  if (strcmp(name, "XInputSetState") == 0) {
    g_xi_set_state = reinterpret_cast<XInputSetStateFn>(p);
    return reinterpret_cast<FARPROC>(&TF3XInputSetState);
  }
  if (strcmp(name, "XInputGetCapabilities") == 0) {
    g_xi_get_caps = reinterpret_cast<XInputGetCapabilitiesFn>(p);
    return reinterpret_cast<FARPROC>(&TF3XInputGetCapabilities);
  }
  if (strcmp(name, "XInputGetKeystroke") == 0) {
    g_xi_get_keystroke = reinterpret_cast<XInputGetKeystrokeFn>(p);
    return reinterpret_cast<FARPROC>(&TF3XInputGetKeystroke);
  }
  return p;
}

// Before the runtime sets up its input drivers (called from OnPreSetup).
bool InstallXInputHooks() {
  bool patched = false;
  ForEachImport(L"rexruntime.dll", [&](const char* name, void** slot) {
    if (strcmp(name, "GetProcAddress") == 0) {
      g_real_get_proc_address = reinterpret_cast<GetProcAddressFn>(*slot);
      PatchImportSlot(slot, reinterpret_cast<void*>(&TF3GetProcAddress));
      patched = true;
    }
  });
  return patched;
}

void InstallImportCounters(const wchar_t* module_name) {
  static const ImageRange exe(nullptr);
  ForEachImport(module_name, [&](const char* name, void** slot) {
    for (size_t i = 0; i < std::size(g_import_counters); ++i) {
      ImportCounter& c = g_import_counters[i];
      if (strcmp(name, c.name) != 0) continue;
      // Already ours (counted, or a fix like TimerAwareSwitchToThread): leave it.
      if (exe.Contains(reinterpret_cast<DWORD64>(*slot))) break;
      // The same export for every module (one may import it via an api-ms-win-* set).
      if (!c.original) {
        for (const wchar_t* dll : {L"kernel32.dll", L"user32.dll"}) {
          if (HMODULE m = GetModuleHandleW(dll)) {
            if (FARPROC p = GetProcAddress(m, c.name)) {
              c.original = reinterpret_cast<void*>(p);
              break;
            }
          }
        }
        if (!c.original) break;
      }
      PatchImportSlot(slot, CountedImportFor(i));
      break;
    }
  });
}

// "Name=rate/s" for every counter, then for the busiest counters the threads making the calls.
template <typename NameOf>
std::string ImportCounterRates(double seconds, NameOf&& name_of) {
  std::string out;
  std::vector<std::pair<uint64_t, size_t>> busiest;
  for (size_t i = 0; i < std::size(g_import_counters); ++i) {
    ImportCounter& c = g_import_counters[i];
    const uint64_t now = c.calls.load(std::memory_order_relaxed);
    const uint64_t n = now - c.last;
    c.last = now;
    if (!c.original || n == 0) continue;
    out += " " + std::string(c.name) + "=" + std::to_string(int(n / seconds));
    busiest.push_back({n, i});
  }
  std::sort(busiest.rbegin(), busiest.rend());
  std::lock_guard<std::mutex> lock(g_thread_calls_mutex);
  std::vector<std::vector<std::pair<uint64_t, DWORD>>> per_counter(std::size(g_import_counters));
  for (ThreadCalls* t : g_thread_calls) {
    for (size_t i = 0; i < std::size(g_import_counters); ++i) {
      const uint64_t now = t->calls[i].load(std::memory_order_relaxed);
      if (now != t->last[i]) per_counter[i].push_back({now - t->last[i], t->tid});
      t->last[i] = now;
    }
  }
  for (size_t k = 0; k < busiest.size() && k < 3; ++k) {
    auto& threads = per_counter[busiest[k].second];
    std::sort(threads.rbegin(), threads.rend());
    out += std::string(" || ") + g_import_counters[busiest[k].second].name + ":";
    for (size_t j = 0; j < threads.size() && j < 4; ++j) {
      out += " " + std::to_string(int(threads[j].first / seconds)) + " '" +
             name_of(threads[j].second) + "'";
    }
  }
  return out;
}

std::string Narrow(const std::wstring& w) {
  std::string s;
  for (wchar_t c : w) s += c < 128 ? char(c) : '?';
  return s;
}

std::wstring ThreadName(HANDLE thread) {
  using GetThreadDescriptionFn = HRESULT(WINAPI*)(HANDLE, PWSTR*);
  static auto get_description = reinterpret_cast<GetThreadDescriptionFn>(
      GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription"));
  std::wstring name;
  PWSTR desc = nullptr;
  if (get_description && SUCCEEDED(get_description(thread, &desc)) && desc) {
    name = desc;
    LocalFree(desc);
  }
  return name;
}

// Entry point of a thread (NtQueryInformationThread ThreadQuerySetWin32StartAddress), to tell
// unnamed threads apart.
DWORD64 ThreadStartAddress(HANDLE thread) {
  using NtQueryInformationThreadFn = LONG(WINAPI*)(HANDLE, int, PVOID, ULONG, PULONG);
  static auto query = reinterpret_cast<NtQueryInformationThreadFn>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));
  DWORD64 start = 0;
  if (query) query(thread, 9, &start, sizeof(start), nullptr);
  return start;
}

// Our code: the exe (recompiled game + our patches), the runtime and the GPU plugin. Time spent
// outside them (ntdll = Wine syscalls, vkd3d, ...) is attributed to the first return address on
// the stack that points back into them.
bool IsOurCode(DWORD64 a) {
  static const ImageRange ours[] = {ImageRange(nullptr), ImageRange(L"rexruntime.dll"),
                                    ImageRange(L"rexgpu-xenos.dll")};
  for (const ImageRange& r : ours) {
    if (r.Contains(a)) return true;
  }
  return false;
}

// Groups addresses: our code by 64-byte block (resolved later with the maps), system modules by
// exported function name.
std::string TopEntries(const std::vector<DWORD64>& addrs, DWORD64 mask, size_t count) {
  std::map<std::string, int> groups;
  for (DWORD64 a : addrs) {
    std::string key = "?";
    if (a) {
      if (IsOurCode(a)) {
        key = Narrow(ModuleOffset(a & mask));
      } else {
        key = Narrow(ModuleOffset(a));
        if (key.find('!') != std::string::npos) key = key.substr(0, key.rfind('+'));
      }
    }
    ++groups[key];
  }
  std::vector<std::pair<int, std::string>> sorted;
  for (const auto& [key, n] : groups) sorted.push_back({n, key});
  std::sort(sorted.rbegin(), sorted.rend());
  std::string out;
  for (size_t i = 0; i < sorted.size() && i < count; ++i) {
    out += " | " + std::to_string(sorted[i].first * 100 / std::max<size_t>(1, addrs.size())) +
           "% " + sorted[i].second;
  }
  return out;
}

// Samples the instruction pointer of one thread: the busiest 64-byte blocks, then (for samples
// outside our code) the callers in our code.
std::string SampleThread(DWORD tid, int samples) {
  HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                             FALSE, tid);
  if (!thread) return "(cannot open)";
  // Stack bounds from the TEB (read before suspending: nothing that may take a lock is called
  // while the thread is suspended).
  // THREAD_BASIC_INFORMATION (48 bytes; the size must match exactly).
  struct { LONG exit_status; NT_TIB* teb; ULONG_PTR client_id[2], affinity; LONG prio[2]; } basic = {};
  static_assert(sizeof(basic) == 48);
  using NtQueryInformationThreadFn = LONG(WINAPI*)(HANDLE, int, PVOID, ULONG, PULONG);
  static auto query = reinterpret_cast<NtQueryInformationThreadFn>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));
  DWORD64 stack_low = 0, stack_high = 0;
  if (query && query(thread, 0, &basic, sizeof(basic), nullptr) >= 0 && basic.teb) {
    stack_low = DWORD64(basic.teb->StackLimit);
    stack_high = DWORD64(basic.teb->StackBase);
  }
  static DWORD64 stack_copy[2048];  // only the perf log thread samples
  std::vector<DWORD64> rips, callers;
  rips.reserve(samples);
  for (int i = 0; i < samples; ++i) {
    alignas(16) CONTEXT ctx = {};
    ctx.ContextFlags = CONTEXT_CONTROL;
    size_t words = 0;
    bool got = false;
    if (SuspendThread(thread) != DWORD(-1)) {
      got = GetThreadContext(thread, &ctx) != FALSE;
      const DWORD64 sp = ctx.Rsp & ~DWORD64(7);
      if (got && !IsOurCode(ctx.Rip) && sp >= stack_low && sp < stack_high) {
        words = std::min<size_t>(std::size(stack_copy), (stack_high - sp) / 8);
        memcpy(stack_copy, reinterpret_cast<const void*>(sp), words * 8);
      }
      ResumeThread(thread);
    }
    if (got) {
      rips.push_back(ctx.Rip);
      if (!IsOurCode(ctx.Rip)) {
        DWORD64 caller = 0;
        for (size_t j = 0; j < words && !caller; ++j) {
          if (IsOurCode(stack_copy[j])) caller = stack_copy[j];
        }
        callers.push_back(caller);
      }
    }
    Sleep(3);
  }
  CloseHandle(thread);
  std::string out = TopEntries(rips, ~DWORD64(63), 6);
  if (!callers.empty()) {
    out += " || outside " + std::to_string(callers.size() * 100 / std::max<size_t>(1, rips.size())) +
           "%, from" + TopEntries(callers, ~DWORD64(0), 6);
  }
  return out;
}

// Hardware exceptions seen by the process (first in the vectored chain, only counts). The runtime
// tracks guest writes to GPU-visible memory and MMIO with page protection, so every such write is
// an access violation - cheap on Windows, a signal + exception dispatch under Wine.
std::atomic<uint64_t> g_access_violations{0};
std::atomic<uint64_t> g_other_exceptions{0};

LONG CALLBACK CountExceptions(EXCEPTION_POINTERS* info) {
  if (info->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
    g_access_violations.fetch_add(1, std::memory_order_relaxed);
  } else {
    g_other_exceptions.fetch_add(1, std::memory_order_relaxed);
  }
  return EXCEPTION_CONTINUE_SEARCH;
}

void PerfLogThread() {
  struct Info { ULONGLONG cpu = 0; std::wstring name; };
  std::unordered_map<DWORD, Info> last;
  ULONGLONG last_wall = GetTickCount64();
  AddVectoredExceptionHandler(1, CountExceptions);
  uint64_t last_av = 0, last_other = 0;
  const DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();
  for (;;) {
    Sleep(10000);
    if (last.empty()) {  // the GPU plugin is loaded by now
      for (const wchar_t* m : {L"rexruntime.dll", L"rexgpu-xenos.dll", L"msvcp140.dll"}) {
        InstallImportCounters(m);
      }
      g_import_counters[kShortSleepCounter].original = reinterpret_cast<void*>(&ShortSleep);
      for (size_t i = kXInputCounter; i < kXInputCounter + 6; ++i) {
        g_import_counters[i].original = reinterpret_cast<void*>(&TF3GetProcAddress);  // "on"
      }
      // The runtime's QPC import may already be the TSC version (not counted by the loop above).
      if (!g_import_counters[kQpcCounter].original) {
        g_import_counters[kQpcCounter].original = reinterpret_cast<void*>(&QueryPerformanceCounter);
      }
    }
    std::unordered_map<DWORD, Info> now;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) continue;
    THREADENTRY32 te = {sizeof(te)};
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
      if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
      HANDLE t = OpenThread(THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
      if (!t) continue;
      FILETIME c, e, k, u;
      if (GetThreadTimes(t, &c, &e, &k, &u)) {
        Info info;
        info.cpu = ((ULONGLONG(k.dwHighDateTime) << 32) | k.dwLowDateTime) +
                   ((ULONGLONG(u.dwHighDateTime) << 32) | u.dwLowDateTime);
        info.name = ThreadName(t);
        if (info.name.empty()) info.name = L"@" + ModuleOffset(ThreadStartAddress(t));
        now[te.th32ThreadID] = std::move(info);
      }
      CloseHandle(t);
    }
    CloseHandle(snap);
    const ULONGLONG wall = GetTickCount64();
    const double wall_100ns = double(wall - last_wall) * 10000.0;
    last_wall = wall;
    std::vector<std::pair<double, DWORD>> busy;
    double total = 0.0;
    for (const auto& [tid, info] : now) {
      auto it = last.find(tid);
      const ULONGLONG before = it != last.end() ? it->second.cpu : 0;
      const double pct = wall_100ns > 0 ? double(info.cpu - before) * 100.0 / wall_100ns : 0.0;
      total += pct;
      busy.push_back({pct, tid});
    }
    const bool first = last.empty();
    last = now;
    const uint64_t av = g_access_violations.load(std::memory_order_relaxed);
    const uint64_t other = g_other_exceptions.load(std::memory_order_relaxed);
    const double seconds = wall_100ns / 1e7;
    if (first) {
      last_av = av;
      last_other = other;
      ImportCounterRates(seconds, [](DWORD) { return std::string(); });
      continue;
    }
    std::sort(busy.rbegin(), busy.rend());
    std::string line = "TF3 cpu: total " + std::to_string(int(total)) + "% (" +
                       std::to_string(now.size()) + " threads) | exceptions/s: access " +
                       std::to_string(int((av - last_av) / seconds)) + ", other " +
                       std::to_string(int((other - last_other) / seconds));
    last_av = av;
    last_other = other;
    for (size_t i = 0; i < busy.size() && i < 10; ++i) {
      line += " | " + std::to_string(int(busy[i].first)) + "% '" + Narrow(now[busy[i].second].name) +
              "' " + std::to_string(busy[i].second);
    }
    REXLOG_INFO("{}", line);
    REXLOG_INFO("TF3 calls/s:{}", ImportCounterRates(seconds, [&](DWORD tid) {
                  auto it = now.find(tid);
                  return it != now.end() ? Narrow(it->second.name) : std::to_string(tid);
                }));
    // Where do the busiest threads spend their time (only if they really are busy)?
    for (size_t i = 0; i < busy.size() && i < 4; ++i) {
      if (busy[i].first < REXCVAR_GET(tf3_perf_hot_threshold)) break;
      REXLOG_INFO("TF3 hot '{}' {}{}", Narrow(now[busy[i].second].name), busy[i].second,
                  SampleThread(busy[i].second, 250));
    }
  }
}
#endif

}  // namespace

// Called from FoobarApp::OnPreSetup (after foobar.toml and the command line are applied, before
// the guest video mode is created). A target that is not 60/n Hz (e.g. 45) needs guest vblanks at
// that rate, otherwise frames alternate between 1 and 2 vblanks (judder).
void TF3_ConfigureFrameRate() {
  const int display_hz = DisplayRefreshHz();
  // The highest rate <= 60 that divides the refresh rate, so every frame stays on screen for the
  // same number of refreshes: 60 Hz -> 60, 90 Hz (Steam Deck OLED) -> 45, 120 -> 60, 144 -> 48,
  // 50 -> 50, 40 -> 40. (60 FPS on a 90 Hz screen alternates 11/22/33 ms frames = judder.)
  // 59.94 Hz screens report 59.
  if (display_hz >= 58 && display_hz <= 61) {
    g_auto_fps = 60;
  } else if (display_hz >= 20) {
    const int refreshes_per_frame = (display_hz + 59) / 60;
    g_auto_fps = (display_hz + refreshes_per_frame / 2) / refreshes_per_frame;
  } else {
    g_auto_fps = 60;
  }
  REXLOG_INFO("TF3: display refresh {} Hz, tf3_fps = {}", display_hz, REXCVAR_GET(tf3_fps));
  const int fps = TargetFps();
  g_vblank_lock = REXCVAR_GET(tf3_vblank_lock);
  if (!rex::cvar::HasNonDefaultValue("video_mode_refresh_rate")) {
    if (!g_vblank_lock) {
      rex::cvar::SetFlagByName("video_mode_refresh_rate", std::to_string(kFreePacingRefreshHz));
    } else if (60 % fps != 0) {
      rex::cvar::SetFlagByName("video_mode_refresh_rate", std::to_string(fps));
    }
  }
  // 16:10: the guest video mode must match the 1280x800 back buffer, so the presenter shows it 1:1.
  g_render_height = REXCVAR_GET(tf3_16_10) ? 800 : 720;
  if (g_render_height != 720 && !rex::cvar::HasNonDefaultValue("video_mode_width") &&
      !rex::cvar::HasNonDefaultValue("video_mode_height")) {
    rex::cvar::SetFlagByName("video_mode_width", "1280");
    rex::cvar::SetFlagByName("video_mode_height", std::to_string(g_render_height));
  }
  REXLOG_INFO("TF3: render size 1280x{}", g_render_height);
  g_guest_refresh_hz = rex::cvar::Query<double>("video_mode_refresh_rate");
  if (g_guest_refresh_hz <= 0.0) g_guest_refresh_hz = 60.0;
  REXLOG_INFO("TF3: frame rate target {} FPS, guest refresh {:.0f} Hz, present interval {}", fps,
              g_guest_refresh_hz, PresentInterval(fps));
#if defined(_WIN32)
  const bool wine = GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr;
  const int vblank_wait = REXCVAR_GET(tf3_vblank_wait);
  if (vblank_wait >= 0) {  // on Windows too: +2-3 % FPS on the Lenovo iGPU (fewer duplicate presents)
    REXLOG_INFO("TF3: timed WaitForVBlank at {} Hz: {}", display_hz > 1 ? display_hz : 60,
                InstallTimedWaitForVBlank(display_hz) ? "installed" : "FAILED");
  }
  if (RunningUnderWine() && REXCVAR_GET(tf3_wine_cpu_fixes)) {
    CalibrateTsc();
    REXLOG_INFO("TF3: Proton CPU fixes: TSC {:.1f} MHz, runtime QPC from the TSC: {}", g_tsc_per_us,
                InstallTscQpc() ? "on" : "off");
  }
  REXLOG_INFO("TF3: XInput wrappers (vibration dedup, capabilities cache): {}",
              InstallXInputHooks() ? "on" : "FAILED");
  // The timer thread spins ~0.1 ms per 1 ms tick on Windows as well (10 % of a core on the
  // Lenovo), so this one is installed everywhere.
  REXLOG_INFO("TF3: timer thread yield fix on:{}", InstallTimerThreadYieldFix());
  if (REXCVAR_GET(tf3_perf_log)) {
    REXLOG_INFO("TF3: perf log on (wine: {})",
                GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr);
    std::thread(PerfLogThread).detach();
  }
#endif
#if defined(TF3_PGO_GEN)
  // Instrumented build (CMake TF3_PGO=GEN): the runtime writes the profile only from exit(), which
  // a closed window may never reach, so rewrite it (cumulative counts) every 20 s.
  REXLOG_INFO("TF3: PGO instrumented build, profile written every 20 s");
  std::thread([] {
    for (;;) {
      std::this_thread::sleep_for(std::chrono::seconds(20));
      __llvm_profile_write_file();
    }
  }).detach();
#endif
}

namespace {
// Logs once (first presented frame, when the GPU plugin's cvars exist too) the effective value and
// source of every setting TF3Launcher.exe writes, e.g. `fullscreen=true(config)`. The runtime loads
// foobar.toml before logging starts, so a broken file would otherwise go unnoticed.
uint8_t* g_guest_base = nullptr;  // guest memory base, saved by the system settings hook

void LogEffectiveSettings() {
  static const char* const kNames[] = {
      "fullscreen", "tf3_fps", "tf3_fps_adaptive", "tf3_vblank_lock", "resolution_scale", "swap_post_effect", "anisotropic_override",
      "present_letterbox", "tf3_16_10", "tf3_3d_scale", "tf3_gpu_queued_frames", "mnk_mode", "mnk_mouse",
      "mnk_sensitivity", "keybind_lstick_up", "gpu_plugin", "render_target_path_d3d12",
      "input_backend", "tf3_wine_cpu_fixes", "video_mode_width", "video_mode_height",
      "video_mode_refresh_rate"};
  static const char* const kSources[] = {"default", "config", "env", "cmdline", "runtime"};
  std::string line = "TF3 settings:";
  for (const char* name : kNames) {
    if (!rex::cvar::GetFlagInfo(name)) {
      line += std::string(" ") + name + "=(unknown)";
      continue;
    }
    const int source = int(rex::cvar::GetFlagSource(name));
    line += std::string(" ") + name + "=" + rex::cvar::GetFlagByName(name) + "(" +
            (source >= 0 && source < 5 ? kSources[source] : "?") + ")";
  }
  REXLOG_INFO("{}", line);
  // Renderer state set up by the D3D device creation (sub_82F706D8) from the system settings:
  // 3D render size, resolution, the "3D width is 1040 / 960" flags, GSystemSettings (0x838F2ABC)
  // ScreenPercentage X/Y.
  if (g_guest_base) {
    auto g32 = [](uint32_t addr) {
      return uint32_t(*reinterpret_cast<const rex::be<uint32_t>*>(g_guest_base + addr));
    };
    REXLOG_INFO("TF3 renderer: 3D size {}x{}, res {}x{}, width==1040 {}, width==960 {}, "
                "ScreenPercentage {:.1f} x {:.1f}",
                g32(0x838AC34C), g32(0x838AC350), g32(0x838AC354), g32(0x838AC358),
                g32(0x838EC700), g32(0x838EC704), std::bit_cast<float>(g32(0x838F2C40)),
                std::bit_cast<float>(g32(0x838F2C44)));
  }
}
}  // namespace

// sub_82512010 @ 0x825120F4: `li r11,2` selects the presentation mode
// (0 = unlimited, 1 = every vblank, 2 = every 2nd vblank = 30 FPS). Runs after the instruction.
void TF3_FrameRateMode(PPCRegister& r11) {
  static bool settings_logged = false;
  if (!settings_logged) {
    settings_logged = true;
    // tf3_3d_scale: the device creation (sub_82F706D8) sets 0x838EC704 = "3D width > 960", and
    // sub_82CC1F88 picks the scene surface by it. The <= 960 path (meant for split screen?) drops
    // part of the lighting: at 896x504 the picture was half as bright (and 30 % faster for that
    // reason only). Keep the full path for any override; the game's own 1040 leaves it on anyway.
    if (g_guest_base && REXCVAR_GET(tf3_3d_scale) > 0) {
      *reinterpret_cast<rex::be<uint32_t>*>(g_guest_base + 0x838EC704) = 1u;
    }
    LogEffectiveSettings();
  }
  CountFrame();
#if defined(_WIN32)
  NoteGuestSwap();
  // Free pacing: this hook runs on the guest's swap path, before the swap is issued, so sleeping
  // here paces every kind of frame (gameplay, menus, movies - the engine limiter does not cover
  // movies, which ran at ~130 FPS without vblank pacing). Fixed schedule: frame i is released at
  // start + i/fps; a late frame goes out at once and the schedule continues from it.
  if (!g_vblank_lock) {
    static double next_release = 0.0;
    static double last_release = 0.0;
    double now = NowSeconds();
    const double arrival = now;
    // Work time without waits: the engine limiter's wait (tf3_pace_early) is not work.
    const double limiter_wait = g_limiter_wait_us.exchange(0) / 1e6;
    const int fps_before = EffectiveFps();
    if (last_release != 0.0) AdaptFrameRate(std::max(0.0, now - last_release - limiter_wait), now);
    const double period = 1.0 / EffectiveFps();
    // tf3_pace_early with the engine limiter running (it paced this frame before input was read):
    // only keep a minimum distance to the previous frame, so a frame that comes early because of
    // render-time jitter goes out almost at once instead of being held for the schedule.
    const bool early = REXCVAR_GET(tf3_pace_early) && now - g_limiter_last_us / 1e6 < 0.25;
    if (early) {
      next_release = 0.0;  // the schedule restarts when movies take over again
      static const double margin = [] {  // TF3_PACE_MARGIN_MS (tests): how early a frame may go out
        const char* e = std::getenv("TF3_PACE_MARGIN_MS");
        return e ? std::atof(e) / 1000.0 : 0.0005;
      }();
      const double release = last_release + period - margin;
      while (release - now > 0.0005) {
        Sleep(DWORD(std::max(1.0, std::floor((release - now) * 1000.0))));
        now = NowSeconds();
      }
    } else {
      if (next_release == 0.0 || now > next_release + period || EffectiveFps() != fps_before) {
        next_release = now;  // first frame, more than a frame late or a new rate: restart
      }
      while (next_release - now > 0.0005) {
        Sleep(DWORD(std::max(1.0, std::floor((next_release - now) * 1000.0))));
        now = NowSeconds();
      }
      next_release += period;
    }
    g_swap_wait_log_ms += (now - arrival) * 1000.0;
    last_release = now;
  }
#endif
  if (r11.s64 == 2) {
    r11.s64 = PresentInterval(TargetFps());
  }
}

// sub_82F46958 @ 0x82F46984: UE3 waits for a GPU query result in a tight loop
//   do { r3 = D3DQuery_GetData(q, &data, 4, D3DGETDATA_FLUSH); } while (r3 == S_FALSE && wait);
// r3 == 1 (S_FALSE) means "not ready yet".
void TF3_QueryWaitBackoff(PPCRegister& r3) {
  if (r3.u32 == 1) t_query_wait.Step();
}

// sub_82501348 @ 0x82501418 (its exit): one iteration of the D3D "wait for the GPU" helper used by
// several D3D loops (e.g. sub_82516AE0: wait until the GPU has consumed ring buffer space).
// r3 == 1: keep waiting; 0: GPU hang detected / wait aborted.
void TF3_GpuWaitBackoff(PPCRegister& r3) {
  if (r3.u32 == 1) t_gpu_wait.Step();
}

// Native 16:10 (tf3_16_10). sub_82F706D8 creates the D3D device: aspect = 16:9 for widescreen
// video modes (width / height of the mode for 4:3), render width = aspect x 720 clamped to
// [900, 1280], render height always 720, then the back buffer and the scene render targets.
// @0x82F70760 (before `stfs f0,0(r11)`, the global aspect): f0 = aspect, f13 = 720.0 (multiplied
// into the width) -> 1.6 and 800.0 give 1280.
void TF3_RenderAspect(PPCRegister& f0, PPCRegister& f13) {
  if (g_render_height == 720) return;
  f0.f64 = 1280.0 / g_render_height;
  f13.f64 = double(g_render_height);
}

// The same function's hard-coded heights: global render height (@0x82F70768), device settings
// (@0x82F7079C), scene buffer heights (@0x82F7083C, @0x82F708A8), back buffer height (@0x82F7091C).
void TF3_RenderHeight(PPCRegister& r) {
  if (r.s32 == 720) r.s64 = g_render_height;
}

// @0x82F70860 (before `stfs f0,396(r11)`): f0 = scene buffer height x a constant made for 720, a
// vertical scale next to the horizontal one at +392 (width / 1280). With 800 it became 1.11 and
// the character's shadow pass was drawn stretched (a dark "ghost" box). Keep the original value.
void TF3_RenderScaleY(PPCRegister& f0) {
  if (g_render_height != 720) f0.f64 = f0.f64 * 720.0 / g_render_height;
}

// sub_82771180 @ 0x82771270 (UEngine::UpdateTimeAndHandleMaxTickRate): f1 holds the max tick
// rate just returned by GetMaxTickRate() (30 in this game). The limiter below waits until 1/f1
// seconds have passed since the previous frame. Replace the 30 FPS cap by the target; leave
// "no limit" (0) and other values alone. When the present interval already paces the frames at
// the target (vblank-locked), the limiter is set a bit higher: two independent pacers at the same
// rate drift against each other and every miss costs a whole extra vblank.
bool g_limiter_paces = false;  // set per call: the limiter below waits for 1 / EffectiveFps()

void TF3_MaxTickRate(PPCRegister& f1) {
  g_limiter_paces = false;
  if (f1.f64 > 0.0 && f1.f64 <= 30.5) {
    if (!g_vblank_lock && REXCVAR_GET(tf3_pace_early)) {
      // tf3_pace_early: this limiter paces (before input is read); the swap hook only guards.
      f1.f64 = EffectiveFps();
      g_limiter_paces = true;
      return;
    }
    const int fps = TargetFps();
    const double paced_fps = g_guest_refresh_hz / PresentInterval(fps);
    // Free pacing: the swap hook paces exactly, the engine limiter only guards against runaway.
    const bool paced_elsewhere = !g_vblank_lock || std::abs(paced_fps - fps) < 0.5;
    f1.f64 = paced_elsewhere ? fps * REXCVAR_GET(tf3_tick_margin) : fps;
  }
}

// The whole UEngine::UpdateTimeAndHandleMaxTickRate: its wait is the limiter's, measured for the
// TF3 FPS line, for AdaptFrameRate (work time without waits) and to know the limiter is running
// (gameplay and menus; movies do not tick the engine).
// The engine's limiter sleeps until ~2 ms before the frame and spins on the time (appSeconds) for
// the rest: 1.1-1.5M time reads/s at 60 FPS. Under Wine (where Linux sleeps are precise to ~0.1 ms)
// sleep here first, when the limiter paced the previous frame, until 0.6 ms before the frame is due,
// so it spins only for the rest. Lenovo with the Wine paths forced, L1 capped at 60: main thread
// 20 -> 15 % of a core, time reads 1.44M -> 0.21M/s. (On Windows Sleep(1) overshoots by up to a
// millisecond and the engine already sleeps itself: no gain there, so not used.)
void SleepBeforeLimiter(double now) {
#if defined(_WIN32)
  if (!g_limiter_paces || !REXCVAR_GET(tf3_wait_backoff) || g_tsc_per_us <= 0 ||
      !RunningUnderWine() || !REXCVAR_GET(tf3_wine_cpu_fixes)) {
    return;
  }
  const double period = 1.0 / EffectiveFps();
  const double due = g_limiter_last_us / 1e6 + period;
  if (due - now > period) return;  // previous frame long ago (loading, menus): no estimate
  const double rest = due - now - 0.0006;
  if (rest > 0.0002) ShortSleep(int(rest * 1e6));
#endif
}

REX_EXTERN(__imp__sub_82771180);
extern "C" REX_FUNC(sub_82771180) {
  const double t0 = NowSeconds();
  SleepBeforeLimiter(t0);
  __imp__sub_82771180(ctx, base);
  const double t1 = NowSeconds();
  const int64_t waited = int64_t((t1 - t0) * 1e6);
  g_limiter_wait_us += waited;
  g_limiter_wait_log_us += waited;
  g_limiter_last_us = int64_t(t1 * 1e6);
}

// Occlusion diagnostics (TF3_OCCL_LOG only - it costs a hash map update per primitive per frame, which
// would skew tf3_perf_log runs; lens flares through rock). sub_82AC4C90(history =
// r3, view = r4, r5, primitive = r6) is the per-view occlusion history of one primitive (16-byte entries
// at *(history+4): query handle or -1, last result, frame of the last query, last visible frame); it
// decides whether the primitive is occluded this frame and passes that on (sub_82B12DD8). Visible when
// the query result (sub_82ABE630, read with wait = 1) is not 0 ("query"), when it had no query in the
// previous frame ("stale": visible primitives are re-queried only now and then), when the view has
// occlusion off ("noflag") or when it is not tracked. A blink = occluded, visible for exactly one frame,
// occluded again. Logged every 10 s: blinks per reason and the query results of the visible frame.
// Seen with it (2026-11-03): with real host queries a still L3 scene has ~300 blinks per 10 s, all by a
// query result of exactly 1 (in the game's units). Reporting small host results as 0 made it far worse
// (26k blinks per 10 s), so small results are a normal "visible" signal for the game.
namespace {
enum OcclReason : uint8_t { kOcclQuery, kOcclStale, kOcclNoFlag, kOcclUntracked, kOcclKeep, kOcclReasons };
const char* const kOcclReasonNames[kOcclReasons] = {"query", "stale", "noflag", "untracked", "keep"};
struct OcclHistory {
  uint32_t frame = 0, prev_frame = 0;
  bool visible = false, prev_visible = false;
  uint8_t reason = 0;
  uint32_t result = 0;
};
std::unordered_map<uint64_t, OcclHistory> g_occl_history;
uint64_t g_occl_decisions[kOcclReasons][2];  // [reason][visible]
uint64_t g_occl_blinks[kOcclReasons];
// Query results of the visible frame of blinks: 1, 2, 3-4, 5-8, 9-16, 17-64, 65+ samples.
uint64_t g_occl_blink_samples[7];
std::chrono::steady_clock::time_point g_occl_log_time = std::chrono::steady_clock::now();
bool OcclLogOn() {
  static const bool on = std::getenv("TF3_OCCL_LOG") != nullptr;
  return on;
}
}  // namespace

REX_EXTERN(__imp__sub_82AC4C90);
extern "C" REX_FUNC(sub_82AC4C90) {
  if (!OcclLogOn()) {
    __imp__sub_82AC4C90(ctx, base);
    return;
  }
  auto load = [&](uint32_t address) { return uint32_t(*reinterpret_cast<rex::be<uint32_t>*>(base + address)); };
  const uint32_t history = ctx.r3.u32, view = ctx.r4.u32, primitive = ctx.r6.u32;
  const uint32_t frame = load(load(view + 20) + 316);
  uint32_t entry = 0, handle = 0, last_frame = 0, last_result = 0;
  if (int32_t(load(history + 36)) > int32_t(primitive)) {
    const uint32_t words = load(history + 32) ? load(history + 32) : history + 16;
    if (load(words + (primitive >> 5) * 4) & (1u << (primitive & 31))) {
      entry = load(history + 4) + primitive * 16;
      handle = load(entry);
      last_result = load(entry + 4);
      last_frame = load(entry + 8);
    }
  }
  const bool occlusion_on = load(view + 1448) & 0x80000000u;
  __imp__sub_82AC4C90(ctx, base);

  uint8_t reason;
  bool visible;
  if (!entry) {
    reason = kOcclUntracked, visible = true;
  } else if (handle == 0xFFFFFFFFu) {
    reason = last_frame < frame - 1 ? kOcclStale : kOcclKeep;
    visible = reason == kOcclStale || last_result != 0;
  } else if (!occlusion_on) {
    reason = kOcclNoFlag, visible = true;
  } else {
    reason = kOcclQuery, visible = load(entry + 4) != 0;
  }
  ++g_occl_decisions[reason][visible];
  OcclHistory& h = g_occl_history[(uint64_t(history) << 32) | primitive];
  if (h.frame != frame) {
    if (!visible && h.visible && h.frame == frame - 1 && !h.prev_visible && h.prev_frame == frame - 2) {
      ++g_occl_blinks[h.reason];
      if (h.reason == kOcclQuery) {
        const uint32_t n = h.result;
        ++g_occl_blink_samples[n <= 1 ? 0 : n <= 2 ? 1 : n <= 4 ? 2 : n <= 8 ? 3 : n <= 16 ? 4 : n <= 64 ? 5 : 6];
      }
    }
    h.prev_visible = h.visible;
    h.prev_frame = h.frame;
  }
  h.frame = frame;
  h.visible = visible;
  h.reason = reason;
  h.result = entry ? load(entry + 4) : 0;

  const auto now = std::chrono::steady_clock::now();
  if (now - g_occl_log_time < std::chrono::seconds(10)) return;
  g_occl_log_time = now;
  std::string decisions, blinks;
  for (int r = 0; r < kOcclReasons; ++r) {
    decisions += fmt::format(" {} {}/{}", kOcclReasonNames[r], g_occl_decisions[r][1],
                             g_occl_decisions[r][0] + g_occl_decisions[r][1]);
    blinks += fmt::format(" {} {}", kOcclReasonNames[r], g_occl_blinks[r]);
    g_occl_decisions[r][0] = g_occl_decisions[r][1] = 0;
    g_occl_blinks[r] = 0;
  }
  const uint64_t* s = g_occl_blink_samples;
  REXLOG_INFO(
      "TF3 occl blinks:{} | samples 1:{} 2:{} 3-4:{} 5-8:{} 9-16:{} 17-64:{} 65+:{} | visible/all:{} | "
      "primitives {}",
      blinks, s[0], s[1], s[2], s[3], s[4], s[5], s[6], decisions, g_occl_history.size());
  for (auto& n : g_occl_blink_samples) n = 0;
}

// sub_82A53DE0 = FSystemSettings::LoadFromIni(this = r3, section = r4, ini = r5): reads the
// [SystemSettings] keys into the settings object, then - when ResX is 1280 and HighDef3DResX > 0 -
// sets ScreenPercentageX/Y = HighDef3DResX/Y relative to ResX/Y, i.e. the 3D scene is drawn smaller
// and upscaled. Field offsets come from the decompiled name -> field table (docs/foc-analysis.md,
// phase 5). The tf3_* overrides are written right after loading, as if they were in the ini; then
// the result is logged.
REX_EXTERN(__imp__sub_82A53DE0);
extern "C" REX_FUNC(sub_82A53DE0) {
  const uint32_t settings = ctx.r3.u32;
  const uint32_t section = ctx.r4.u32;
  g_guest_base = base;
  __imp__sub_82A53DE0(ctx, base);
  auto field = [&](uint32_t off) {
    return reinterpret_cast<rex::be<uint32_t>*>(base + settings + off);
  };
  auto u32 = [&](uint32_t off) { return uint32_t(*field(off)); };
  auto f32 = [&](uint32_t off) { return std::bit_cast<float>(u32(off)); };
  auto set_u32 = [&](uint32_t off, uint32_t v) { *field(off) = v; };
  auto set_f32 = [&](uint32_t off, float v) { *field(off) = std::bit_cast<uint32_t>(v); };

  // 3D resolution: HighDef3DResX/Y (+0x1A0/+0x1A4) and the ScreenPercentageX/Y (+0x184/+0x188)
  // the game derives from them; UpscaleScreenPercentage (+0x18C) on.
  if (const int scale = REXCVAR_GET(tf3_3d_scale); scale > 0) {
    set_u32(0x1A0, u32(0x198) * scale / 100);
    set_u32(0x1A4, u32(0x19C) * scale / 100);
    set_f32(0x184, float(scale));
    set_f32(0x188, float(scale));
    set_u32(0x18C, 1);
  }

  std::string name;  // UTF-16 big-endian section name
  for (uint32_t i = 0; section && i < 64; ++i) {
    const uint16_t c = *reinterpret_cast<const rex::be<uint16_t>*>(base + section + 2 * i);
    if (c == 0) break;
    name += c < 128 ? char(c) : '?';
  }
  REXLOG_INFO(
      "TF3 system settings [{}] @{:08X}: Res {}x{}, HighDef3DRes {}x{}, ScreenPercentage {:.1f} x "
      "{:.1f} (upscale {}), AmbientOcclusion {}, MotionBlur {}, DepthOfField {}, DetailMode {}, "
      "MaxShadowResolution {}, WholeSceneDominantShadow {}, MaxAnisotropy {}",
      name, settings, u32(0x198), u32(0x19C), u32(0x1A0), u32(0x1A4), f32(0x184), f32(0x188),
      u32(0x18C), u32(0x34), u32(0x2C), u32(0x30), u32(0x00), u32(0x74), u32(0x78), u32(0x174));
}
