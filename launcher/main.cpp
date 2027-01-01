// Entry point of the recompiled game.
//   conduit [--headless] [--seconds N] [--gamedata DIR] [--user DIR] [--log FILE] [--selftest NAME]
//   self-tests: threads, bindings, settings, pads, controls, prompts (pictures go next to the log)
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <set>
#include <string>
#include <vector>
#include <thread>
#include <chrono>

#include "core/crash.h"
#include "core/loader.h"
#include "core/log.h"
#include "core/profiler.h"
#include "core/memory.h"
#include "core/settings.h"
#include "cpu/guest.h"

#if WRC_HAVE_GENERATED
#include "gx/gx.h"
#include "audio/audio_out.h"
#include "gx/capture.h"
#include "gx/present.h"
#include "input/bindings.h"
#include "input/controls_overlay.h"
#include "input/input.h"
#include "input/pads.h"
#if WRC_HAVE_VULKAN
#include "gpu/prompts.h"
#include "gpu/renderer.h"
#endif
#include "window.h"
#include "hw/vi.h"
#include "ios/ios.h"
#include "os/boot.h"
#include "os/corpses.h"
#include "os/frame_rate.h"
#include "os/guest_call.h"
#include "os/interrupts.h"
#include "os/quit_menu.h"
#include "os/threads.h"
#include "os/title_symbols.h"
#endif

#ifdef WRC_PGO_GENERATE
extern "C" int __llvm_profile_write_file(void);
#endif
namespace wrc {
int selftest_threads(CPU& c);
int selftest_natives();
}

namespace {
struct Options {
  bool headless = false;
  double seconds = 0.0;  // 0 = no limit
  std::string gamedata = "gamedata/extracted";
  std::string userdata = "userdata";
  std::string log = "";
  std::string selftest = "";
};

Options parse(int argc, char** argv) {
  Options o;
  for (int i = 1; i < argc; ++i) {
    auto is = [&](const char* s) { return std::strcmp(argv[i], s) == 0; };
    auto next = [&]() -> const char* {
      if (i + 1 >= argc) wrc::fatal("option %s needs a value", argv[i]);
      return argv[++i];
    };
    if (is("--headless")) o.headless = true;
    else if (is("--seconds")) o.seconds = std::atof(next());
    else if (is("--gamedata")) o.gamedata = next();
    else if (is("--user")) o.userdata = next();
    else if (is("--log")) o.log = next();
    else if (is("--selftest")) o.selftest = next();
    else wrc::fatal("unknown option %s", argv[i]);
  }
  return o;
}

#if WRC_HAVE_GENERATED
// Time limit for bounded runs (recomp-test-runs rules) and a heartbeat showing where the guest
// is, so a stall is visible in the log. Reads guest state racily: diagnostics only.
void start_watchdog(double seconds) {
  std::thread([seconds] {
    using clock = std::chrono::steady_clock;
    auto t0 = clock::now();
    for (int beat = 1;; ++beat) {
      std::this_thread::sleep_for(std::chrono::seconds(5));
      double el = std::chrono::duration<double>(clock::now() - t0).count();
      if (const wrc::CPU* c = wrc::os::current_cpu())
        WRC_INFO("heartbeat %.0f s: guest function 0x%08X lr 0x%08X", el, c->pc, c->lr);
      WRC_INFO("%s", wrc::ios::ios_debug_state().c_str());
      WRC_INFO("%s", wrc::os::tick_debug_state().c_str());
      // GPU output stall: no new XFB copy for 10 s after the game had been drawing. Logs the CP
      // and every guest thread once per stall (live run livesel: picture froze, game kept running).
      {
        static uint64_t last_xfb = 0, same = 0;
        static bool reported = false;
        uint64_t x = wrc::gx::stats().xfb_copies;
        same = (x == last_xfb) ? same + 1 : 0;
        last_xfb = x;
        WRC_INFO("%s", wrc::gx::cp_debug_state().c_str());
        if (same >= 2 && x > 300 && !reported) {
          reported = true;
          WRC_WARN("GPU output stalled: no XFB copy for %llu s (after %llu); guest threads:",
                   (unsigned long long)(same * 5), (unsigned long long)x);
          wrc::os::dump_threads();
        }
        if (!same) reported = false;
      }
      if (seconds > 0 && el >= seconds) {
        WRC_INFO("time limit of %.0f s reached: stopping", seconds);
        wrc::os::dump_threads();
        std::fflush(nullptr);
#ifdef WRC_PGO_GENERATE
        __llvm_profile_write_file();
#endif
        TerminateProcess(GetCurrentProcess(), 0);  // _Exit ran DLL shutdown, which can block in the GPU driver (run mdiff2)
      }
    }
  }).detach();
}
#endif

// PC defaults for windowed runs (2026-11-12, decided after seeing
// each live). Only unset variables are filled, so every switch still turns its feature off
// (WRC_FPS=30, WRC_RES_SCALE=1, WRC_FULLSCREEN=0, WRC_KEEP_BODIES=0;
// kept bodies added 2026-11-14 after live run livebodies3; frames in flight and presenting each
// copy when it is made, WRC_FRAME_DEFER=0 / WRC_PRESENT_AT_COPY=0, added 2026-11-14 after live runs
// visdefer1 / visatcopy1, docs/PERFORMANCE.md; level files in RAM, WRC_PRELOAD=0, added 2026-12-25
// after live run vispreload1; pixel shaders per material, WRC_SHADER_SPEC=0, added 2026-12-25 after
// live run visspec2; 20 fps in a pause menu left alone, WRC_IDLE_FPS=0, added 2026-12-25 on the
// owner's decision before a live run; Quit to Desktop in the main menu, WRC_QUIT_MENU=0, added
// 2026-12-26 after a live run). Ray tracing (WRC_RT_AO / _GI / _SHADOWS / _REFL=1) is
// opt-in: a default from 2026-11-12 to 2026-12-24.
// WRC_PC_DEFAULTS=0 skips them all (console behaviour). Headless runs keep the console defaults
// so automated checks and measurements stay comparable with earlier runs.
void apply_pc_defaults(bool headless) {
  const char* d = std::getenv("WRC_PC_DEFAULTS");
  if (headless || (d && *d == '0')) return;
  static const char* const kDefaults[][2] = {
      {"WRC_FPS", "60"},       {"WRC_RES_SCALE", "auto"}, {"WRC_FULLSCREEN", "1"},
      {"WRC_KEEP_BODIES", "1"}, {"WRC_FRAME_DEFER", "1"}, {"WRC_PRESENT_AT_COPY", "1"},
      {"WRC_PRELOAD", "1"},     {"WRC_SHADER_SPEC", "1"},
      {"WRC_IDLE_FPS", "20"}, {"WRC_PROMPTS", "1"}, {"WRC_QUIT_MENU", "1"},
  };
  std::string set;
  for (const auto& kv : kDefaults) {
    const char* e = std::getenv(kv[0]);
    if (e && *e) continue;
    _putenv_s(kv[0], kv[1]);
    set += std::string(" ") + kv[0] + "=" + kv[1];
  }
  if (!set.empty()) WRC_INFO("PC defaults (WRC_PC_DEFAULTS=0 off):%s", set.c_str());
}

std::string find_dol(const std::string& root) {
  namespace fs = std::filesystem;
  for (const fs::path p : {fs::path(root) / "sys" / "main.dol", fs::path(root) / "DATA" / "sys" / "main.dol"})
    if (fs::exists(p)) return p.string();
  return "";
}
}  // namespace

// WRC_ONE_PER_CORE=1 (opt-in): asks Windows to run this process on one logical processor per physical
// core. With SMT it otherwise puts two of the busy threads (game, command processor, driver, completion)
// on one core in about half of the runs, and every one of them is then ~1.4x slower for the whole run:
// 46-50 instead of 57-60 fps in the memorial fight of 03_16 (docs/PERFORMANCE.md). CPU sets are a
// preference, not an affinity mask: nothing is taken from other programs.
void one_thread_per_core() {
  const char* e = std::getenv("WRC_ONE_PER_CORE");
  if (!e || !*e || !std::strcmp(e, "0")) return;
  ULONG bytes = 0;
  GetSystemCpuSetInformation(nullptr, 0, &bytes, GetCurrentProcess(), 0);
  std::vector<uint8_t> buf(bytes);
  if (!bytes || !GetSystemCpuSetInformation(reinterpret_cast<SYSTEM_CPU_SET_INFORMATION*>(buf.data()), bytes, &bytes,
                                            GetCurrentProcess(), 0)) {
    WRC_WARN("cpu: no processor list from Windows (error %lu), WRC_ONE_PER_CORE ignored", GetLastError());
    return;
  }
  std::vector<ULONG> ids;
  std::set<std::pair<int, int>> cores;  // (group, core)
  size_t logical = 0;
  for (ULONG at = 0; at < bytes;) {
    const auto* i = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buf.data() + at);
    at += i->Size;
    if (i->Type != CpuSetInformation) continue;
    ++logical;
    if (cores.insert({i->CpuSet.Group, i->CpuSet.CoreIndex}).second) ids.push_back(i->CpuSet.Id);
  }
  // Without SMT there is nothing to do; with few cores the second threads are worth more than they cost.
  if (ids.size() == logical || ids.size() < 6) {
    WRC_INFO("cpu: %zu cores, %zu logical processors: WRC_ONE_PER_CORE not used", ids.size(), logical);
    return;
  }
  if (SetProcessDefaultCpuSets(GetCurrentProcess(), ids.data(), ULONG(ids.size())))
    WRC_INFO("cpu: one thread per core preferred (%zu cores, %zu logical processors)", ids.size(), logical);
  else
    WRC_WARN("cpu: SetProcessDefaultCpuSets failed (error %lu)", GetLastError());
}

int main(int argc, char** argv) {
  Options opt = parse(argc, argv);
  wrc::log_init(opt.log.empty() ? nullptr : opt.log.c_str());
  WRC_INFO("The Conduit (RCJP8P / RCJE8P) static recompilation");
  WRC_INFO("gamedata=%s user=%s headless=%d seconds=%.1f vulkan=%d generated=%d", opt.gamedata.c_str(),
           opt.userdata.c_str(), opt.headless, opt.seconds, WRC_HAVE_VULKAN, WRC_HAVE_GENERATED);
  if (!opt.headless && opt.selftest.empty())  // the launcher's settings; a variable set outside wins
    WRC_INFO("%s", wrc::settings::apply(opt.userdata).c_str());
  apply_pc_defaults(opt.headless);
  one_thread_per_core();
#if !WRC_HAVE_GENERATED
  WRC_WARN("no generated guest code linked (run the recompiler on the extracted main.dol first)");
  return 0;
#else
  wrc::crash_handler_install();
  if (!opt.selftest.empty() && opt.selftest != "threads" && opt.selftest != "natives") {  // these need no game
    const std::string dir = opt.log.empty() ? "logs/selftest" : std::filesystem::path(opt.log).parent_path().string();
    if (opt.selftest == "bindings") return wrc::input::selftest_bindings();
    if (opt.selftest == "settings") return wrc::settings::selftest(dir);
    if (opt.selftest == "pads") return wrc::input::selftest_pads();
    if (opt.selftest == "controls") return wrc::input::selftest_controls(dir);
#if WRC_HAVE_VULKAN
    if (opt.selftest == "menus") return wrc::input::selftest_menus();
    if (opt.selftest == "prompts") return wrc::gpu::prompts::selftest(dir.c_str());
#endif
    wrc::fatal("unknown self-test '%s'", opt.selftest.c_str());
  }
  const char* merr = nullptr;
  if (!wrc::memory_init(&merr)) wrc::fatal("guest memory: %s", merr);
  std::string dol = find_dol(opt.gamedata), err;
  if (dol.empty()) wrc::fatal("main.dol not found under %s (README: extraction)", opt.gamedata.c_str());
  uint32_t entry = wrc::load_dol(dol, &err);
  if (!entry) wrc::fatal("loading %s: %s", dol.c_str(), err.c_str());
  WRC_INFO("loaded %s, entry 0x%08X", dol.c_str(), entry);
  if (opt.selftest == "natives") return wrc::selftest_natives();
  wrc::os::corpses_init();  // dead enemies (dev census: WRC_STRAT_CENSUS=1)
  wrc::os::frame_rate_init();  // WRC_FPS=60: the engine's own 60 fps mode

  static wrc::CPU boot{};
  boot.r[1] = wrc::sym::stack_top - 0x40;
  boot.r[2] = wrc::sym::r2;
  boot.r[13] = wrc::sym::r13;
  boot.msr = 0x2032;            // FP | IR | DR | RI, interrupts off (as after the apploader)
  boot.hid2 = 0xA0000000u;      // LSQE | PSE: paired singles and quantized loads enabled
  boot.gqr[0] = 0;
  wrc::fpscr_changed(boot);
  wrc::os::threads_init(boot);
  wrc::os::interrupts_init();

  if (opt.selftest == "threads") return wrc::selftest_threads(boot);

  // Boot: what the apploader / IOS leave behind, then the DOL entry on the boot fiber.
  wrc::os::BootOptions bo;
  bo.disc_root = std::filesystem::path(dol).parent_path().parent_path().string();
  if (!wrc::os::boot_environment(boot, bo, &err)) wrc::fatal("boot environment: %s", err.c_str());
  wrc::ios::ios_init(bo.disc_root, opt.userdata);
  wrc::hw::vi_init();
  wrc::hw::ai_init();
  wrc::hw::dsp_init();
  wrc::audio::audio_out_init(32029);  // the DSP's 32 kHz is 54 MHz / 1686
  wrc::gx::gx_init();
#if WRC_HAVE_VULKAN
  if (!std::getenv("WRC_NO_RENDER")) {  // WRC_NO_RENDER=1: parse GX only (Phase 5 behaviour)
    std::string rerr;
    wrc::gpu::prompts::set_sources(&wrc::input::last_device, &wrc::input::in_gameplay);  // WRC_PROMPTS=1
    if (!wrc::gpu::renderer_init(&rerr)) wrc::fatal("renderer: %s", rerr.c_str());
    wrc::gx::set_before_read(&wrc::gpu::renderer_xfb_settle);  // WRC_FRAME_DEFER: a frame still on its way to the XFB
    // WRC_CAPTURE_DARK=1: capture two frames when the picture turns black after bright frames
    // (up to 3 times per run): the dark-frame bug of live run live0203.
    if (std::getenv("WRC_CAPTURE_DARK"))
      wrc::gpu::set_xfb_brightness_hook([](uint32_t mean) {
        static uint32_t bright_frames = 0, triggers = 0;
        if (mean >= 20) ++bright_frames;
        else if (mean < 3 && bright_frames >= 900 && triggers < 3) {  // 30 s bright first: skips the intro
          ++triggers;
          bright_frames = 0;
          WRC_INFO("capture: picture turned black (mean %u): capturing the next 2 frames", mean);
          wrc::gx::capture_request_next(2);
        }
      });
  }
#endif
  wrc::input::input_init(!opt.headless);
  wrc::os::quit_menu_init();  // WRC_QUIT_MENU=1
  bool vk_present = false;
#if WRC_HAVE_VULKAN
  // Swapchain presenter (WRC_RES_SCALE > 1 / WRC_PRESENT=vulkan): VI retraces pick the frame;
  // guest-memory frames only for XFBs the CPU drew. The GDI window then takes no frames.
  if (!opt.headless && !std::getenv("WRC_NO_RENDER") && wrc::gpu::presenter_wanted()) {
    vk_present = true;
    wrc::gx::set_scanout_listener([](uint32_t top, bool on) { wrc::gpu::presenter_retrace(top, on); });
    wrc::gx::set_frame_listener(
        [](const wrc::gx::Frame& f) { wrc::gpu::presenter_cpu_frame(f.rgba.data(), f.width, f.height); },
        [] { return wrc::gpu::presenter_wants_cpu_frame(); });
  }
#endif
  wrc::gx::present_init(!opt.headless && !vk_present);
  if (!opt.headless) wrc::start_window();
  start_watchdog(opt.seconds);
  // WRC_MEMDUMP=<s>[,<s>...]: write MEM1 (24 MB at 0x80000000) next to the log at those seconds
  // (WRC_MEMDUMP_MEM2=1: MEM2 too)
  // (dev: finding game variables by diffing; racy by design).
  if (const char* md = std::getenv("WRC_MEMDUMP"); md && !opt.log.empty()) {
    std::string dir = opt.log.substr(0, opt.log.find_last_of("/\\") + 1), list = md;
    std::thread([dir, list] {
      auto t0 = std::chrono::steady_clock::now();
      size_t pos = 0;
      while (pos < list.size()) {
        size_t e = list.find(',', pos);
        double at = std::atof(list.substr(pos, e == std::string::npos ? std::string::npos : e - pos).c_str());
        pos = e == std::string::npos ? list.size() : e + 1;
        std::this_thread::sleep_until(t0 + std::chrono::duration<double>(at));
        char name[64];
        std::snprintf(name, sizeof name, "mem1_%07.2f.bin", at);
        if (FILE* f = std::fopen((dir + name).c_str(), "wb")) {
          std::fwrite(wrc::host(0x80000000u), 1, 24u << 20, f);
          std::fclose(f);
          WRC_INFO("memdump: %s", name);
        }
        if (const char* m2 = std::getenv("WRC_MEMDUMP_MEM2"); m2 && *m2 == '1') {  // + MEM2 (64 MB at 0x90000000)
          std::snprintf(name, sizeof name, "mem2_%07.2f.bin", at);
          if (FILE* f = std::fopen((dir + name).c_str(), "wb")) {
            std::fwrite(wrc::host(0x90000000u), 1, 64u << 20, f);
            std::fclose(f);
          }
        }
      }
    }).detach();
  }
  if (!opt.log.empty()) {  // WRC_PROFILE: report next to the log
    std::string dir = opt.log.substr(0, opt.log.find_last_of("/\\") + 1);
    wrc::profiler_start((dir + "profile.txt").c_str());
  }
  WRC_INFO("starting __start at 0x%08X", entry);
  wrc::call_guest(boot, entry);
  wrc::fatal("__start returned (function 0x%08X)", boot.pc);
#endif
}
