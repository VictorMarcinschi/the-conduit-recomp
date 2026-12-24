#include "hw/timebase.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <mutex>

#include "cpu/guest.h"

namespace wrc::hw {
namespace {
LARGE_INTEGER g_qpc0, g_freq;
std::atomic<int64_t> g_tb_offset{0};
std::once_flag g_init;

// Decrementer: value written at time-base `dec_tb0`; counts down at the time-base rate.
std::atomic<uint32_t> g_dec_value{0x7FFFFFFF};
std::atomic<uint64_t> g_dec_tb0{0};
std::atomic<bool> g_dec_armed{false};

HANDLE g_guest_event = nullptr;  // auto-reset: wakes the idle guest thread
HANDLE g_clock_event = nullptr;  // auto-reset: re-arm the clock thread
std::atomic<uint64_t> g_device_deadline{UINT64_MAX};
// When the clock thread will next look at the deadlines (time base): a deadline armed before
// that needs a signal, a later one is seen anyway. SetEvent on every re-arm cost 8-18 % of the
// game thread (profiles l0101, l0101c).
std::atomic<uint64_t> g_clock_planned{0};
std::atomic<uint32_t> g_guest_waiting{0};  // the guest thread is in guest_wait
constexpr uint64_t kClockPoll = kTimebaseHz / 10000;  // 100 us after a deadline fired
void kick_clock(uint64_t tb_deadline) {
  if (tb_deadline < g_clock_planned.load(std::memory_order_seq_cst)) SetEvent(g_clock_event);
}

std::atomic<bool> g_ready{false};
void init() {
  if (g_ready.load(std::memory_order_acquire)) [[likely]]
    return;
  std::call_once(g_init, [] {
    QueryPerformanceFrequency(&g_freq);
    QueryPerformanceCounter(&g_qpc0);
    g_guest_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_clock_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_ready.store(true, std::memory_order_release);
  });
}

uint64_t raw_tb() {
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  uint64_t d = uint64_t(now.QuadPart - g_qpc0.QuadPart), f = uint64_t(g_freq.QuadPart);
  // The usual 10 MHz counter: 60.75 / 10 = 243 / 40, the same integer without two divisions by f.
  if (f == 10000000) return d * 243 / 40;
  // d * 60.75 MHz / f split into whole seconds and remainder: no overflow, no 128-bit helpers.
  return (d / f) * kTimebaseHz + (d % f) * kTimebaseHz / f;
}

uint64_t dec_deadline() {
  if (!g_dec_armed.load()) return UINT64_MAX;
  // The exception is taken when the value goes from 0 to -1 (PEM 2.3.14.1 "Decrementer").
  return g_dec_tb0.load() + uint64_t(g_dec_value.load()) + 1;
}

uint64_t next_deadline() { return std::min(dec_deadline(), g_device_deadline.load()); }
}  // namespace

uint64_t tb_now() {
  init();
  return raw_tb() + uint64_t(g_tb_offset.load());
}

void tb_write(bool upper, uint32_t v) {
  uint64_t cur = tb_now();
  uint64_t want = upper ? ((uint64_t(v) << 32) | uint32_t(cur)) : ((cur & 0xFFFFFFFF00000000ull) | v);
  g_tb_offset.fetch_add(int64_t(want - cur));
}

void dec_write(uint32_t v) {
  init();
  g_dec_value = v;
  g_dec_tb0 = tb_now();
  // A value with bit 31 set has already "passed zero": no exception until it wraps (not modelled).
  g_dec_armed = !(v & 0x80000000u);
  if (!g_dec_armed.load()) return;
  // The alarm code writes 0 for an alarm that is already due (14,000 of 18,700 signals to the clock
  // thread in the 04_01 lobby, 5 % of the game thread): due now, and the guest thread, which is the
  // one writing here, looks at its next safe point. No clock thread needed.
  if (v < 6) {  // 0.1 us
    g_dec_tb0 = g_dec_tb0.load() - v - 1;
    g_irq_pending.store(1, std::memory_order_seq_cst);
    return;
  }
  kick_clock(dec_deadline());
}

uint32_t dec_read() { return uint32_t(g_dec_value.load() - uint32_t(tb_now() - g_dec_tb0.load())); }

bool dec_expired() { return g_dec_armed.load() && tb_now() >= dec_deadline(); }
void dec_ack() { g_dec_armed = false; }

void guest_wake() {
  init();
  g_irq_pending.store(1, std::memory_order_seq_cst);
  if (g_guest_waiting.load(std::memory_order_seq_cst)) SetEvent(g_guest_event);  // only an idle guest needs it
}

void clock_arm(uint64_t tb_deadline) {
  init();
  uint64_t cur = g_device_deadline.load();
  while (tb_deadline < cur) {
    if (g_device_deadline.compare_exchange_weak(cur, tb_deadline)) {
      kick_clock(tb_deadline);  // only when the clock thread would look too late
      break;
    }
  }
}

void guest_wait(uint32_t max_ms) {
  init();
  uint64_t dl = next_deadline(), now = tb_now();
  uint32_t ms = max_ms;
  if (dl != UINT64_MAX) ms = dl <= now ? 0 : uint32_t(std::min<uint64_t>(max_ms, (dl - now) * 1000 / kTimebaseHz + 1));
  if (!ms) return;
  g_guest_waiting.store(1, std::memory_order_seq_cst);
  if (!g_irq_pending.load(std::memory_order_seq_cst)) WaitForSingleObject(g_guest_event, ms);
  g_guest_waiting.store(0, std::memory_order_seq_cst);
}

void clock_start() {
  init();
  static std::once_flag started;
  std::call_once(started, [] {
    CreateThread(
        nullptr, 0,
        [](void*) -> DWORD {
          SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
          HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
          for (;;) {
            uint64_t dl = next_deadline(), now = tb_now();
            if (dl <= now) {
              // Devices re-arm when their ticks run; compare-and-swap so a deadline armed meanwhile
              // is not wiped (that lost the wake-up for good).
              uint64_t seen = g_device_deadline.load();
              if (seen <= now) g_device_deadline.compare_exchange_strong(seen, UINT64_MAX);
              guest_wake();
              // Look again in 100 us (devices re-arm at the guest's next safe point; this also
              // keeps it from spinning while the guest has not acknowledged the decrementer).
              g_clock_planned.store(now + kClockPoll, std::memory_order_seq_cst);
              LARGE_INTEGER due;
              due.QuadPart = -int64_t(kClockPoll * 10000000 / kTimebaseHz);
              SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
              HANDLE w2[2] = {g_clock_event, timer};
              WaitForMultipleObjects(2, w2, FALSE, INFINITE);
              continue;
            }
            // Publish when we look next, then re-read: an earlier deadline armed in between is
            // either seen here or signalled by its writer (both sides seq_cst).
            g_clock_planned.store(dl, std::memory_order_seq_cst);
            if (next_deadline() < dl) continue;
            HANDLE wait[2] = {g_clock_event, timer};
            DWORD n = 1;
            if (dl != UINT64_MAX) {
              LARGE_INTEGER due;
              due.QuadPart = -int64_t((dl - now) * 10000000 / kTimebaseHz);  // 100 ns units, relative
              if (due.QuadPart == 0) due.QuadPart = -1;
              SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
              n = 2;
            }
            WaitForMultipleObjects(n, wait, FALSE, INFINITE);
          }
        },
        nullptr, 0, nullptr);
  });
}

}  // namespace wrc::hw
