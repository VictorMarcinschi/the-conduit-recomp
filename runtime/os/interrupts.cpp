#include "os/interrupts.h"

#include <setjmp.h>

#include <algorithm>
#include <string>
#include <cstdio>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <vector>

#include "core/log.h"
#include "cpu/guest.h"
#include "hw/mmio.h"
#include "hw/timebase.h"
#include "os/guest_call.h"
#include "os/threads.h"
#include "os/title_symbols.h"

namespace wrc {
extern void (*g_safe_point_hook)(CPU& c);
}

namespace wrc::os {
namespace {
std::atomic<uint32_t> g_cause{0};
std::atomic<uint32_t> g_mask{0};
std::atomic<uint64_t> g_n_safe{0}, g_n_ext{0}, g_n_dec{0};  // counts for the status line
void count(std::atomic<uint64_t>& n) { n.store(n.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed); }
constexpr uint32_t kMsrEE = 0x8000;
constexpr uint32_t kExcExternal = 4, kExcDecrementer = 8;  // __OS_EXCEPTION_* numbers

uint32_t pi_read(CPU& c, uint32_t off, uint32_t size) {
  switch (off & ~3u) {
    case 0x00: return g_cause.load();
    case 0x04: return g_mask.load();
    default:
      log_once(0x91000000ull | off, LogLevel::Warn, "PI register 0x%03X read%u not handled (function 0x%08X)", off,
               size * 8, c.pc);
      return 0;
  }
}

void pi_write(CPU& c, uint32_t off, uint32_t size, uint32_t v) {
  switch (off & ~3u) {
    case 0x00:  // INTSR: only the reset-switch latch is cleared by software
      g_cause.fetch_and(~(v & kPiRsw));
      return;
    case 0x04:
      g_mask = v;
      if (g_cause.load() & v) g_irq_pending.store(1);
      return;
    default:
      log_once(0x92000000ull | off, LogLevel::Warn, "PI register 0x%03X write%u = 0x%X not handled (function 0x%08X)",
               off, size * 8, v, c.pc);
  }
}

// What the exception vector does: save into the current context (state bit 0x2), call the
// recompiled handler with EE off; its OSLoadContext(context) longjmps back here.
void deliver(CPU& c, uint32_t exception, uint32_t handler) {
  GuestThread* t = current();
  if (t->irq_depth >= 4) fatal("interrupts nested more than 4 deep");
  uint32_t ctx = rd32(c, kCurrentContext);
  // The registers; the return stack stays: the handler only uses entries above this depth.
#if WRC_DEV_CHECKS
  constexpr size_t kSaved = offsetof(CPU, ret_stack);
  const uint32_t ret_depth = c.ret_depth;
#else
  constexpr size_t kSaved = sizeof(CPU);
#endif
  alignas(CPU) uint8_t saved[kSaved];
  std::memcpy(saved, &c, kSaved);
  for (uint32_t i = 0; i < 32; ++i) wr32(c, ctx + 4 * i, c.r[i]);
  wr32(c, ctx + kCtxCr, get_cr(c));
  wr32(c, ctx + kCtxLr, c.lr);
  wr32(c, ctx + kCtxCtr, c.ctr);
  wr32(c, ctx + kCtxXer, get_xer(c));
  wr32(c, ctx + kCtxSrr0, c.pc);  // function the interrupt arrived in (exact PC is not tracked)
  wr32(c, ctx + kCtxSrr1, c.msr);
  wr16(c, ctx + kCtxState, uint16_t(rd16(c, ctx + kCtxState) | 2));
  GuestThread::IrqFrame frame;
  frame.ctx = ctx;
  t->irq[t->irq_depth++] = &frame;
  c.msr &= ~kMsrEE;
  c.r[1] = (c.r[1] - 0x400) & ~0xFu;  // keep clear of the interrupted code's frame
  if (setjmp(frame.jb) == 0) {
#if defined(_M_X64)
    // Frame 0: longjmp only restores the registers. With a frame it unwinds the stack through
    // RtlUnwind on every interrupt return (10,400 cycles instead of 300, 3,100 times per
    // second), and nothing it skips (guest functions, call_guest, OSLoadContext) has a destructor.
    reinterpret_cast<_JUMP_BUFFER*>(&frame.jb)->Frame = 0;
#endif
    call_guest(c, handler, {exception, ctx});
    fatal("exception handler 0x%08X returned without OSLoadContext", handler);
  }
  GuestThread* me = current();  // same thread: the fiber that set the frame
  me->irq_depth--;
  std::memcpy(static_cast<void*>(&c), saved, kSaved);
#if WRC_DEV_CHECKS
  c.ret_depth = ret_depth;
#endif
}

struct Tick {
  uint64_t period, next;
  void (*fn)(CPU& c);
  bool steady;
};
std::vector<Tick> g_ticks;
bool g_in_ticks = false;

void run_ticks(CPU& c) {
  if (g_ticks.empty() || g_in_ticks) return;
  g_in_ticks = true;
  uint64_t now = hw::tb_now(), soonest = UINT64_MAX;
  for (auto& t : g_ticks) {
    if (now >= t.next) {
      if (t.steady) {  // keeps the rate: from when it was due
        t.next += t.period;
        if (t.next <= now) t.next = now + t.period;  // a stall: no burst
      } else {
        t.next = t.period ? now + t.period : UINT64_MAX;  // period 0: runs only when asked (tick_at)
      }
      t.fn(c);
    }
    soonest = std::min(soonest, t.next);
  }
  hw::clock_arm(soonest);
  g_in_ticks = false;
}

void safe_point_impl(CPU& c) {
  // Clear the wake flag before looking at anything: a wake that arrives while the ticks run or
  // interrupts are checked must cause the next safe point, not be cleared here (lost-wakeup race
  // with the clock thread: device ticks stopped for good, boot hang in run aud8).
  g_irq_pending.store(0, std::memory_order_seq_cst);
  count(g_n_safe);
  run_ticks(c);
  for (;;) {
    bool ext = (g_cause.load() & g_mask.load()) != 0;
    bool dec = hw::dec_expired();
    if (!ext && !dec) return;
    if (!(c.msr & kMsrEE)) {
      // Deliver when EE comes back. Unless something new was signalled meanwhile this is a 2:
      // polls with EE off then cost nothing (each one used to redo all of this: 385,000 safe
      // points for 2,700 interrupts per second in the 04_01 lobby, run irqcount).
      uint32_t none = 0;
      g_irq_pending.compare_exchange_strong(none, 2);
      return;
    }
    if (ext) {
      count(g_n_ext);
      deliver(c, kExcExternal, sym::__OSDispatchInterrupt);
    } else {
      hw::dec_ack();
      count(g_n_dec);
      deliver(c, kExcDecrementer, sym::DecrementerExceptionCallback);
    }
  }
}
}  // namespace

std::string tick_debug_state() {
  char b[320];
  uint64_t now = hw::tb_now(), soon = UINT64_MAX;
  for (auto& t : g_ticks) soon = std::min(soon, t.next);
  std::snprintf(b, sizeof b, "ticks: in_ticks %d, irq_pending %u, soonest tick in %lld us, cause 0x%X mask 0x%X; so far %llu safe points, %llu external + %llu decrementer interrupts",
                g_in_ticks, g_irq_pending.load(), (long long)((int64_t(soon) - int64_t(now)) * 1000000 / int64_t(hw::kTimebaseHz)),
                g_cause.load(), g_mask.load(), (unsigned long long)g_n_safe.load(), (unsigned long long)g_n_ext.load(),
                (unsigned long long)g_n_dec.load());
  return b;
}

void register_tick(uint64_t period_tb, void (*fn)(CPU& c), bool steady) {
  g_ticks.push_back({period_tb, period_tb ? hw::tb_now() + period_tb : UINT64_MAX, fn, steady && period_tb != 0});
  if (period_tb) hw::clock_arm(g_ticks.back().next);
}

void tick_at(void (*fn)(CPU& c), uint64_t tb) {
  for (auto& t : g_ticks)
    if (t.fn == fn) {
      t.next = std::min(t.next, tb);
      hw::clock_arm(tb);
      return;
    }
}

void raise_irq(uint32_t bits) {
  g_cause.fetch_or(bits);
  hw::guest_wake();
}
void clear_irq(uint32_t bits) { g_cause.fetch_and(~bits); }
uint32_t pending_irqs() { return g_cause.load(); }

void interrupts_init() {
  g_safe_point_hook = &safe_point_impl;
  hw::register_block({"PI", 0xCC003000, 0x100, &pi_read, &pi_write});
  hw::clock_start();
}

}  // namespace wrc::os
