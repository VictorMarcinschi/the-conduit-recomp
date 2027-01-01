// Phase 3 self-test: drives the game's own recompiled OS (threads, scheduler, interrupts, alarms)
// through the native SelectThread / fibers / safe points and checks the order of events.
//   conduit --selftest threads
#include <windows.h>

#include <chrono>
#include <cstring>
#include <thread>
#include <vector>

#include "core/log.h"
#include "cpu/guest.h"
#include "hw/timebase.h"
#include "os/guest_call.h"
#include "os/interrupts.h"
#include "os/title_symbols.h"

namespace wrc {
namespace {
std::vector<int> g_trace;
constexpr uint32_t kNative = 0x81F00000u;  // native "guest" functions live here (outside MEM1)
constexpr uint32_t kHeap = 0x81000000u;    // test objects (free MEM1 above the DOL)
constexpr uint32_t kT1 = kHeap + 0x0000, kT2 = kHeap + 0x0400, kT3 = kHeap + 0x0800;
constexpr uint32_t kQ1 = kHeap + 0x1000, kQ2 = kHeap + 0x1010, kQ3 = kHeap + 0x1020;
constexpr uint32_t kAlarm = kHeap + 0x1100, kJoinVal = kHeap + 0x1200, kFlag = kHeap + 0x1210;
constexpr uint32_t kStack1 = kHeap + 0x20000, kStack2 = kHeap + 0x40000, kStack3 = kHeap + 0x60000;
constexpr uint32_t kStackSize = 0x10000;
constexpr uint32_t kOsIrqVi = 24;  // __OS_INTERRUPT_PI_VI (OS bit 0x80 <- PI cause 0x100)

void trace(int v) {
  g_trace.push_back(v);
  log_write(LogLevel::Info, "selftest: event %d", v);
}

void t1_main(CPU& c) {  // prio 10
  trace(11);
  call_guest(c, sym::OSSleepThread, {kQ1});
  trace(12);
  c.r[3] = 0;
  native_return(c);
}
void t2_main(CPU& c) {  // prio 20
  trace(21);
  c.r[3] = 0x2222;
  native_return(c);
}
void t3_main(CPU& c) {  // prio 5, woken from the interrupt handler
  trace(31);
  call_guest(c, sym::OSSleepThread, {kQ2});
  trace(32);
  c.r[3] = 0;
  native_return(c);
}
void vi_handler(CPU& c) {  // (OSInterrupt, OSContext*)
  trace(40);
  os::clear_irq(os::kPiVi);
  wr32(c, kFlag, 1);
  call_guest(c, sym::OSWakeupThread, {kQ2});
  native_return(c);
}
void alarm_handler(CPU& c) {  // (OSAlarm*, OSContext*)
  trace(50);
  call_guest(c, sym::OSWakeupThread, {kQ3});
  native_return(c);
}

bool expect(const char* what, const std::vector<int>& want) {
  bool ok = g_trace == want;
  std::string got, exp;
  for (int v : g_trace) got += std::to_string(v) + " ";
  for (int v : want) exp += std::to_string(v) + " ";
  log_write(ok ? LogLevel::Info : LogLevel::Error, "selftest %s: %s (events: %s; expected: %s)", what,
            ok ? "PASS" : "FAIL", got.c_str(), exp.c_str());
  g_trace.clear();
  return ok;
}
}  // namespace

int selftest_threads(CPU& c) {
  register_native(kNative + 0x00, t1_main);
  register_native(kNative + 0x10, t2_main);
  register_native(kNative + 0x20, t3_main);
  register_native(kNative + 0x30, vi_handler);
  register_native(kNative + 0x40, alarm_handler);
  bool ok = true;

  // OS pieces the tests use (OSInit would do these).
  call_guest(c, sym::DBInit);  // OSInit order: DBInit, OSExceptionInit, ...
  call_guest(c, sym::OSExceptionInit);
  call_guest(c, sym::__OSThreadInit);
  call_guest(c, sym::__OSInterruptInit);
  call_guest(c, sym::__OSInitAlarm);
  for (uint32_t q : {kQ1, kQ2, kQ3}) call_guest(c, sym::OSInitThreadQueue, {q});
  c.msr |= 0x8000;  // interrupts on

  // 1. Threads: preemption on resume, sleep / wakeup, join.
  call_guest(c, sym::OSCreateThread, {kT1, kNative + 0x00, 0, kStack1 + kStackSize, kStackSize, 10, 0});
  call_guest(c, sym::OSCreateThread, {kT2, kNative + 0x10, 0, kStack2 + kStackSize, kStackSize, 20, 0});
  call_guest(c, sym::OSResumeThread, {kT2});  // lower priority than main (16): does not run yet
  trace(1);
  call_guest(c, sym::OSResumeThread, {kT1});  // higher: runs at once, sleeps
  trace(2);
  call_guest(c, sym::OSWakeupThread, {kQ1});  // T1 runs again and exits
  trace(3);
  call_guest(c, sym::OSJoinThread, {kT2, kJoinVal});  // main waits, T2 runs and exits
  trace(4);
  ok &= expect("threads (preempt, sleep/wakeup, join)", {1, 11, 2, 12, 3, 21, 4});
  ok &= rd32(c, kJoinVal) == 0x2222;
  log_write(LogLevel::Info, "selftest join value 0x%X (expected 0x2222)", rd32(c, kJoinVal));

  // 2. Interrupt from a host thread, delivered at a safe point, waking a higher-priority thread.
  call_guest(c, sym::__OSSetInterruptHandler, {kOsIrqVi, kNative + 0x30});
  call_guest(c, sym::__OSUnmaskInterrupts, {0x80000000u >> kOsIrqVi});
  call_guest(c, sym::OSCreateThread, {kT3, kNative + 0x20, 0, kStack3 + kStackSize, kStackSize, 5, 0});
  call_guest(c, sym::OSResumeThread, {kT3});  // runs (prio 5), sleeps on Q2
  wr32(c, kFlag, 0);
  std::thread dev([] {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    os::raise_irq(os::kPiVi);
  });
  auto t0 = std::chrono::steady_clock::now();
  while (!rd32(c, kFlag)) {
    WRC_POLL(c);  // what a guest loop back-edge does
    if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(5)) fatal("selftest: interrupt not delivered");
  }
  dev.join();
  trace(5);
  ok &= expect("interrupt (safe point, handler wakes higher priority)", {31, 40, 32, 5});

  // 3. Alarm through the decrementer while every thread sleeps (idle wait).
  call_guest(c, sym::OSCreateAlarm, {kAlarm});
  uint64_t ticks = hw::kTimebaseHz / 100;  // 10 ms
  uint64_t tb0 = hw::tb_now();
  call_guest(c, sym::OSSetAlarm, {kAlarm, 0, uint32_t(ticks >> 32), uint32_t(ticks), kNative + 0x40});
  call_guest(c, sym::OSSleepThread, {kQ3});  // nothing runnable: idle until the alarm
  double ms = double(hw::tb_now() - tb0) * 1000.0 / double(hw::kTimebaseHz);
  trace(6);
  ok &= expect("alarm (decrementer, idle wait)", {50, 6});
  log_write(LogLevel::Info, "selftest alarm fired after %.2f ms (asked 10 ms)", ms);
  ok &= ms >= 9.5 && ms < 50.0;

  log_write(ok ? LogLevel::Info : LogLevel::Error, "selftest threads: %s", ok ? "ALL PASS" : "FAILED");
  return ok ? 0 : 1;
}

}  // namespace wrc

// Native versions against the recompiled originals (runtime/cpu/native_fns.cpp): random, special and
// denormal matrices, aliased outputs, both settings of FPSCR[NI]; fills of every small size and offset.
//   conduit --selftest natives
#if WRC_HAVE_GENERATED
namespace wrc {
void f_80149EF8_orig(WRC_CPU_PARAM);
void f_80004388_orig(WRC_CPU_PARAM);
namespace hle {
bool fill_mem(CPU& c);
bool mtx44_concat(CPU& c);
}
int selftest_natives() {
  constexpr uint32_t kA = kHeap, kB = kHeap + 0x40, kOut = kHeap + 0x80, kBuf = kHeap + 0x1000;
  CPU& c = *new CPU{};
  uint64_t s = 0x9E3779B97F4A7C15ull;
  auto rnd = [&] { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return uint32_t(s >> 16); };
  auto run = [&](GuestFn f, uint32_t a, uint32_t b, uint32_t o) {
    c.r[3] = a, c.r[4] = b, c.r[5] = o, c.lr = 0xDEAD0000u;
#if WRC_DEV_CHECKS
    c.ret_depth = 0;
    push_ret(c, c.lr);
#endif
    f(c);
  };
  static const uint32_t kSpecial[] = {0, 0x80000000u, 0x3F800000u, 0xBF800000u, 0x7F7FFFFFu, 0x00800000u, 0x00000001u,
                                      0x807FFFFFu, 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0x7F800001u};
  uint64_t cases = 0, native = 0, wrong = 0;
  for (uint32_t i = 0; i < 4000000; ++i) {
    c.fpscr = (i & 1) ? 4 : 0;
    fpscr_changed(c);
    const uint32_t kind = (i >> 1) % 5;
    uint32_t in[32], want[32], got[32];
    for (uint32_t& w : in) {
      const uint32_t r = rnd();
      w = kind == 0 ? (r & 0x807FFFFFu) | ((110 + rnd() % 36) << 23)            // ordinary sizes
        : kind == 1 ? (r & 0x807FFFFFu) | ((1 + rnd() % 254) << 23)             // any normal number
        : kind == 2 ? (r & 0x807FFFFFu) | ((50 + rnd() % 28) << 23)             // products near the denormals
        : kind == 3 ? (r % 8 ? (r & 0x80700000u) | ((126 + rnd() % 3) << 23) : 0)  // short, exact, zeros
                    : (r % 16 ? (r & 0x807FFFFFu) | ((120 + rnd() % 16) << 23) : kSpecial[rnd() % 12]);
    }
    const uint32_t alias = rnd() % 4, out = alias == 1 ? kA : alias == 2 ? kB : kOut;
    auto load = [&] { for (uint32_t k = 0; k < 32; ++k) wr32(c, kA + 4 * k, in[k]); };
    auto read = [&](uint32_t* o) { for (uint32_t k = 0; k < 32; ++k) o[k] = rd32(c, (k < 16 ? kA : out) + 4 * (k & 15)); };
    load();
    run(f_80149EF8_orig, kA, kB, out);
    read(want);
    load();
    c.r[3] = kA, c.r[4] = kB, c.r[5] = out;
    ++cases;
    if (!hle::mtx44_concat(c)) continue;  // left to the original
    ++native;
    read(got);
    if (std::memcmp(want, got, sizeof want) && wrong++ < 5) {
      for (uint32_t k = 16; k < 32; ++k)
        if (want[k] != got[k]) log_write(LogLevel::Error, "selftest: matrix case %u (kind %u) word %u: 0x%08X, original 0x%08X", i, kind, k - 16, got[k], want[k]);
    }
  }
  log_write(wrong ? LogLevel::Error : LogLevel::Info, "selftest matrices: %llu cases, %llu done natively, %llu wrong",
            (unsigned long long)cases, (unsigned long long)native, (unsigned long long)wrong);
  uint64_t fills = 0, bad = 0;
  for (uint32_t n = 0; n < 300; ++n)
    for (uint32_t off = 0; off < 8; ++off) {
      const uint32_t v = rnd();
      std::vector<uint8_t> want;
      for (int pass = 0; pass < 2; ++pass) {
        std::memset(host(kBuf), 0x5A, 400);
        if (pass == 0) run(f_80004388_orig, kBuf + 16 + off, v, n);
        else {
          c.r[3] = kBuf + 16 + off, c.r[4] = v, c.r[5] = n;
          if (!hle::fill_mem(c)) ++bad;
        }
        if (pass == 0) want.assign(host(kBuf), host(kBuf) + 400);
        else if (std::memcmp(want.data(), host(kBuf), 400)) ++bad;
      }
      ++fills;
    }
  c.r[3] = 0xCC008000u, c.r[4] = 0, c.r[5] = 32;  // registers and ranges that leave the memory: the original's
  if (hle::fill_mem(c)) ++bad;
  c.r[3] = 0x817FFFF0u;
  if (hle::fill_mem(c)) ++bad;
  log_write(bad ? LogLevel::Error : LogLevel::Info, "selftest fills: %llu cases, %llu wrong", (unsigned long long)fills, (unsigned long long)bad);
  return wrong || bad || native < cases / 2 ? 1 : 0;
}
}  // namespace wrc
#endif
