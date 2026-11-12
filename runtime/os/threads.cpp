// Native SelectThread / OSLoadContext / OSSaveContext: the recompiled SDK scheduler decides, the
// switch is a fiber switch. Algorithm: docs/OS_NOTES_RCJP8P.md ("Scheduler").
#include "os/threads.h"

#include <windows.h>

#include <unordered_map>

#include "core/log.h"
#include "cpu/guest.h"
#include "hw/timebase.h"
#include "os/guest_call.h"
#include "os/title_symbols.h"

namespace wrc::os {
namespace {
std::unordered_map<uint32_t, GuestThread*> g_threads;  // by context address
GuestThread* g_cur = nullptr;
GuestThread g_boot;
void* g_retire = nullptr;  // fiber of an exited thread, deleted after the next switch

constexpr SIZE_T kFiberStack = 16u << 20;

uint32_t r32(CPU& c, uint32_t a) { return rd32(c, a); }
void w32(CPU& c, uint32_t a, uint32_t v) { wr32(c, a, v); }
uint16_t r16(CPU& c, uint32_t a) { return rd16(c, a); }
void w16(CPU& c, uint32_t a, uint16_t v) { wr16(c, a, v); }

// Registers -> guest OSContext, as OSSaveContext / the exception handlers store them.
void save_to_context(CPU& c, uint32_t ctx, uint32_t srr0, bool r3_one) {
  for (uint32_t i = 0; i < 32; ++i) w32(c, ctx + 4 * i, c.r[i]);
  if (r3_one) w32(c, ctx + 12, 1);
  w32(c, ctx + kCtxCr, get_cr(c));
  w32(c, ctx + kCtxLr, c.lr);
  w32(c, ctx + kCtxCtr, c.ctr);
  w32(c, ctx + kCtxXer, get_xer(c));
  for (uint32_t i = 0; i < 32; ++i) {
    wr64(c, ctx + kCtxFpr + 8 * i, dbits(c.f[i].ps0));
    wr64(c, ctx + kCtxPsf + 8 * i, dbits(c.f[i].ps1));
  }
  w32(c, ctx + kCtxFpscr, c.fpscr);
  w32(c, ctx + kCtxSrr0, srr0);
  w32(c, ctx + kCtxSrr1, c.msr);
  for (uint32_t i = 1; i < 8; ++i) w32(c, ctx + kCtxGqr + 4 * i, c.gqr[i]);
}

void load_from_context(CPU& c, uint32_t ctx) {
  for (uint32_t i = 0; i < 32; ++i) c.r[i] = r32(c, ctx + 4 * i);
  set_cr_masked(c, r32(c, ctx + kCtxCr), 0xFF);
  c.lr = r32(c, ctx + kCtxLr);
  c.ctr = r32(c, ctx + kCtxCtr);
  set_xer(c, r32(c, ctx + kCtxXer));
  for (uint32_t i = 0; i < 32; ++i) {
    c.f[i].ps0 = bitsd(rd64(c, ctx + kCtxFpr + 8 * i));
    c.f[i].ps1 = bitsd(rd64(c, ctx + kCtxPsf + 8 * i));
  }
  c.fpscr = r32(c, ctx + kCtxFpscr);
  c.msr = r32(c, ctx + kCtxSrr1);
  for (uint32_t i = 1; i < 8; ++i) c.gqr[i] = r32(c, ctx + kCtxGqr + 4 * i);
}

void WINAPI fiber_main(void* p) {
  auto* t = static_cast<GuestThread*>(p);
  CPU& c = *t->cpu;
  if (g_retire) {
    DeleteFiber(g_retire);
    g_retire = nullptr;
  }
  load_from_context(c, t->ctx);
  fpscr_changed(c);
  uint32_t entry = r32(c, t->ctx + kCtxSrr0);
  c.pc = entry;
  GuestFn fn = lookup(entry);
  if (!fn) fatal("thread 0x%08X starts at 0x%08X, which has no recompiled function", t->ctx, entry);
#if WRC_DEV_CHECKS
  push_ret(c, c.lr);
#endif
  fn(c);
  // The entry function returned: continue at its LR (OSExitThread for OSCreateThread threads).
  uint32_t lr = c.lr;
  GuestFn ex = lookup(lr);
  if (!ex) fatal("thread 0x%08X returned to 0x%08X, which has no recompiled function", t->ctx, lr);
#if WRC_DEV_CHECKS
  push_ret(c, 0xFFFFFFFFu);
#endif
  ex(c);
  fatal("thread 0x%08X ran past its exit function 0x%08X", t->ctx, lr);
}

GuestThread* thread_for(CPU& c, uint32_t ctx) {
  auto it = g_threads.find(ctx);
  if (it != g_threads.end()) {
    GuestThread* t = it->second;
    // A parked thread whose context was re-initialised (OSCreateThread on the same OSThread after
    // exit / cancel) starts fresh: its old fiber is stale.
    if (t->parked && t != g_cur &&
        (r32(c, ctx + kCtxSrr0) != t->stamp_srr0 || r32(c, ctx + 4) != t->stamp_r1)) {
      log_write(LogLevel::Info, "thread 0x%08X was re-initialised: new fiber (old srr0 0x%08X, new 0x%08X)", ctx,
                t->stamp_srr0, r32(c, ctx + kCtxSrr0));
      if (t->fiber) DeleteFiber(t->fiber);
      t->fiber = nullptr;
      t->parked = false;
    }
    return t;
  }
  auto* t = new GuestThread;
  t->ctx = ctx;
  t->cpu = new CPU();
  t->owns_cpu = true;
  g_threads[ctx] = t;
  return t;
}

// Switch the host to thread `next` (selected and made current by SelectThread).
void switch_to(CPU& c, GuestThread* next) {
  GuestThread* me = g_cur;
  if (next == me) return;
  if (!next->fiber) {
    next->fiber = CreateFiberEx(64 * 1024, kFiberStack, FIBER_FLAG_FLOAT_SWITCH, fiber_main, next);
    if (!next->fiber) fatal("CreateFiberEx failed for thread 0x%08X", next->ctx);
  }
  // Leaving thread: is it dead (exited / cancelled)? Then its fiber is retired after the switch.
  uint32_t st = me->ctx ? r16(c, me->ctx + kThState) : 2;
  bool dead = me->ctx && (st == 0 || st == 8) && me != &g_boot;
  me->parked = !dead;
  if (dead) {
    g_threads.erase(me->ctx);
    g_retire = me->fiber;  // deleted by the next fiber to run (cannot delete itself)
  }
  g_cur = next;
  next->parked = false;
  SwitchToFiber(next->fiber);
  // Resumed: some other thread selected us again.
  g_cur = me;
  if (g_retire && g_retire != me->fiber) {
    DeleteFiber(g_retire);
    g_retire = nullptr;
  }
}

void call_switch_callback(CPU& c, uint32_t from, uint32_t to) {
  uint32_t cb = r32(c, sym::SwitchThreadCallback);
  if (cb) call_guest(c, cb, {from, to});
}

void idle_wait(CPU& c) {
  // The SDK spins with interrupts enabled until a thread becomes ready; here the host thread
  // sleeps until a device or the decrementer has something, delivering at this safe point.
  uint32_t msr = c.msr;
  c.msr |= 0x8000;
  while (r32(c, sym::RunQueueBits) == 0) {
    hw::guest_wait(100);
    safe_point(c);
  }
  c.msr = msr;
}
}  // namespace

void threads_init(CPU& boot) {
  if (!ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH)) fatal("ConvertThreadToFiberEx failed");
  g_boot.fiber = GetCurrentFiber();
  g_boot.cpu = &boot;
  g_cur = &g_boot;
}

GuestThread* current() { return g_cur; }
CPU* current_cpu() { return g_cur ? g_cur->cpu : nullptr; }

void dump_threads() {
  CPU* cp = current_cpu();
  if (!cp) return;
  CPU& c = *cp;
  uint32_t cur = r32(c, kCurrentThread);
  log_write(LogLevel::Error, "--- guest threads (current OSThread 0x%08X, current context 0x%08X) ---", cur,
            r32(c, kCurrentContext));
  uint32_t t = r32(c, kActiveHead);
  for (int n = 0; t && n < 256; ++n, t = r32(c, t + kThActiveNext)) {
    auto it = g_threads.find(t);
    GuestThread* gt = it != g_threads.end() ? it->second : (t == g_boot.ctx ? &g_boot : nullptr);
    log_write(LogLevel::Error,
              "  thread 0x%08X state %u prio %d suspend %d queue 0x%08X srr0 0x%08X r1 0x%08X stack 0x%08X-0x%08X%s%s",
              t, r16(c, t + kThState), int32_t(r32(c, t + kThPrio)), int32_t(r32(c, t + kThSuspend)),
              r32(c, t + kThQueue), r32(c, t + kCtxSrr0), r32(c, t + 4), r32(c, t + kThStackEnd),
              r32(c, t + kThStackBase), t == cur ? "  <- current" : "",
              gt ? (gt->parked ? "  [parked in SelectThread]" : "  [fiber]") : "  [no fiber yet]");
    if (gt && gt->cpu)
      log_write(LogLevel::Error, "      host: function 0x%08X lr 0x%08X r1 0x%08X msr 0x%08X", gt->cpu->pc, gt->cpu->lr,
                gt->cpu->r[1], gt->cpu->msr);
  }
}

}  // namespace wrc::os

namespace wrc::hle {
using namespace wrc::os;

// SelectThread(BOOL yield) -> OSThread* (returns 0 when the caller keeps / regains the CPU).
void SelectThread(CPU& c) {
  const uint32_t yield = c.r[3];
  c.r[3] = 0;
  if (int32_t(r32(c, sym::Reschedule)) > 0) return;
  uint32_t cur = r32(c, kCurrentThread);
  if (r32(c, kCurrentContext) != cur) return;  // inside an interrupt handler's own context
  if (cur) {
    if (r16(c, cur + kThState) == 2) {  // RUNNING
      int32_t prio = int32_t(r32(c, cur + kThPrio));
      if (!yield && int32_t(cntlzw(r32(c, sym::RunQueueBits))) >= prio) return;  // nothing better
      w16(c, cur + kThState, 1);  // READY: append to its run queue
      uint32_t q = sym::RunQueue + 8 * uint32_t(prio), tail = r32(c, q + 4);
      w32(c, cur + kThQueue, q);
      if (tail) w32(c, tail + kThNext, cur);
      else w32(c, q, cur);
      w32(c, cur + kThPrev, tail);
      w32(c, cur + kThNext, 0);
      w32(c, q + 4, cur);
      w32(c, sym::RunQueueBits, r32(c, sym::RunQueueBits) | (1u << (31 - prio)));
      w32(c, sym::RunQueueHint, 1);
    }
    // Bind the running host fiber to the current thread the first time we see it.
    if (g_cur == &g_boot && !g_boot.ctx) {
      g_boot.ctx = cur;
      g_threads[cur] = &g_boot;
    } else if (g_cur->ctx != cur) {
      fatal("SelectThread: current OSThread 0x%08X but the running fiber belongs to 0x%08X", cur, g_cur->ctx);
    }
    // OSSaveContext unless an exception handler already saved it; resume point = this call.
    if (!(r16(c, cur + kCtxState) & 2)) {
      save_to_context(c, cur, c.lr, true);
      g_cur->stamp_srr0 = c.lr;
      g_cur->stamp_r1 = c.r[1];
    } else {
      g_cur->stamp_srr0 = r32(c, cur + kCtxSrr0);
      g_cur->stamp_r1 = r32(c, cur + 4);
    }
  }
  if (r32(c, sym::RunQueueBits) == 0) {
    call_switch_callback(c, r32(c, kCurrentThread), 0);
    w32(c, kCurrentThread, 0);
    call_guest(c, sym::OSSetCurrentContext, {sym::IdleContext});
    idle_wait(c);
    call_guest(c, sym::OSClearContext, {sym::IdleContext});
  }
  w32(c, sym::RunQueueHint, 0);
  uint32_t bits = r32(c, sym::RunQueueBits);
  uint32_t prio = cntlzw(bits);
  uint32_t q = sym::RunQueue + 8 * prio;
  uint32_t next = r32(c, q), after = r32(c, next + kThNext);
  if (after) w32(c, after + kThPrev, 0);
  else w32(c, q + 4, 0);
  w32(c, q, after);
  if (!after) w32(c, sym::RunQueueBits, bits & ~(1u << (31 - prio)));
  w32(c, next + kThQueue, 0);
  w16(c, next + kThState, 2);  // RUNNING
  call_switch_callback(c, r32(c, kCurrentThread), next);
  w32(c, kCurrentThread, next);
  call_guest(c, sym::OSSetCurrentContext, {next});
  // OSLoadContext(next): a fiber switch. A thread that was parked resumes inside its own
  // SelectThread call (returning 0); a new one starts at its context's srr0.
  if (g_cur->ctx == next) {
    w16(c, next + kCtxState, uint16_t(r16(c, next + kCtxState) & ~2u));
    c.r[3] = 0;
    return;
  }
  switch_to(c, thread_for(c, next));
  // Resumed. Clear the exception-saved mark as OSLoadContext would.
  if (g_cur->ctx) w16(c, g_cur->ctx + kCtxState, uint16_t(r16(c, g_cur->ctx + kCtxState) & ~2u));
  c.r[3] = 0;
}

// OSLoadContext(context): only the return from the exception this fiber is delivering.
void OSLoadContext(CPU& c) {
  uint32_t ctx = c.r[3];
  GuestThread* t = current();
  if (t && t->irq_depth > 0 && t->irq[t->irq_depth - 1]->ctx == ctx) {
    w16(c, ctx + kCtxState, uint16_t(r16(c, ctx + kCtxState) & ~2u));
    longjmp(t->irq[t->irq_depth - 1]->jb, 1);
  }
  fatal("OSLoadContext(0x%08X) outside an interrupt return (function 0x%08X): not supported", ctx, c.pc);
}

// OSSaveContext: in this title only SelectThread (native) calls it.
void OSSaveContext(CPU& c) {
  fatal("OSSaveContext(0x%08X) called from guest code (LR 0x%08X): 'returns twice' is not supported outside "
        "SelectThread",
        c.r[3], c.lr);
}

}  // namespace wrc::hle
