# Runtime core (Phase 3): execution model

## Guest threads are fibers on one host thread

- Every guest OSThread runs on its own Windows fiber (16 MiB reserved stack) with its own
  `wrc::CPU` register file. All fibers live on the single **guest host thread**, so exactly one
  guest thread runs at any time and a switch only happens where the guest OS switches: this
  is the Wii's single-core, priority-preemptive model without locks or races.
- The recompiled SDK keeps all scheduler decisions and data structures (run queues, priorities,
  suspend counts, wait queues, mutexes, message queues, alarms live in guest memory as the SDK
  lays them out). Native code replaces only what cannot be expressed in recompiled C++:
  - `SelectThread` (0x801451D0): same algorithm on the same guest structures
    (`docs/OS_NOTES_RCJP8P.md`); the save / load of the context is a fiber switch. When a parked
    thread is selected again its fiber resumes inside its own `SelectThread` call, which then
    returns 0, exactly what the original does after `OSSaveContext` returns 1. On switch-out the
    registers are also written into the guest OSContext, so guest code that reads saved contexts
    (OSDumpContext, stack walkers) sees real values.
  - A thread without a fiber (fresh from `OSCreateThread`) gets one that loads the CPU state from
    its context and calls the function at srr0 with LR = OSExitThread.
  - `OSLoadContext` (0x8013DDFC): only legal as the "return from exception" of the interrupt the
    current fiber is delivering -> `longjmp` back to the safe point. Anything else fails loudly.
  - `OSSaveContext` (0x8013DD7C): only SelectThread calls it in this game; any other caller fails.
- Idle (run queue empty): the switching thread's fiber waits on a host event for interrupts
  (no busy spin) and delivers them, as the SDK's idle loop does with interrupts enabled.

## Interrupts at safe points

- Devices (VI retrace clock, DSP / AI, DI, IPC, GX) run on host threads and only set bits in the
  PI interrupt cause register (0xCC003000) and an atomic "pending" flag, then signal the guest
  host thread's event.
- The guest host thread delivers an interrupt only at a **safe point** and only while MSR[EE]
  is set: at loop back-edges in recompiled code (`WRC_POLL`: one relaxed load + branch), when
  `mtmsr` turns EE on, and in the idle wait.
- The pending flag has two values: 1 = something new, look at ticks and interrupt lines; 2 = only
  an interrupt already seen that waits for MSR[EE]. With EE off a poll that finds 2 returns at
  once; the wake-ups of devices and of the clock thread always write 1.
- A decrementer value below 6 (0.1 us; the alarm code writes 0 for an alarm that is already due)
  is due at once: the guest thread sets the pending flag itself, without the clock thread.
- Delivery is what the exception vector does: snapshot the CPU, write the registers into the
  current OSContext with state bit 0x2, clear MSR[EE], call the recompiled
  `__OSDispatchInterrupt(4, context)` under `setjmp`; its final `OSLoadContext(context)` returns
  to the safe point, where the CPU snapshot is restored. If the handler wakes a better thread,
  `__OSReschedule` switches fibers inside the dispatch; the interrupted thread finishes its
  dispatch later, when it is selected again.
- Decrementer: DEC counts down at the time-base rate (60.75 MHz) from the value written; when it
  passes zero the decrementer exception is delivered the same way through the recompiled
  `DecrementerExceptionCallback(8, context)` (alarms). A clock thread wakes the guest thread at
  the deadline so idle waits do not oversleep.

## Time base

TB = 60.75 MHz (Wii bus 243 MHz / 4), derived from QueryPerformanceCounter, writable through
TBL / TBU (SPR 284 / 285) as an offset. `mftb` reads TBL (268) / TBU (269).

## Failure reports

- Access violations and other host exceptions in guest code: vectored exception handler prints
  the guest function (`CPU::pc`), the faulting guest address when it lies in guest memory, all
  GPRs, LR / CTR / CR, and a thread dump, then exits with code 3.
- Thread dump (also on `fatal()` and on request): every OSThread in the active list with state,
  priority, suspend count, wait queue, saved srr0 / r1, and for threads with a fiber the guest
  function they are in.

## Phase 3 result (2026-11-10)

Implemented: `runtime/os/threads.cpp` (fibers, native SelectThread / OSLoadContext /
OSSaveContext, idle wait, thread dump), `runtime/os/interrupts.cpp` (PI INTSR / INTMR, safe-point
delivery through the recompiled `__OSDispatchInterrupt` and `DecrementerExceptionCallback`),
`runtime/hw/timebase.cpp` (time base, decrementer, high-resolution clock thread),
`runtime/core/crash.cpp` (vectored handler + thread dump on `fatal()`), `runtime/core/loader.cpp`
(DOL into guest memory), MMIO registry (`runtime/hw/mmio.h`), back-edge polls in generated code
(9,566 in the game), title addresses from `tools/recomp/config/RCJP8P/symbols.txt` as
`wrc::sym::*`.

Self-test against the game's own recompiled OS (`conduit --headless --selftest threads`,
`launcher/selftest.cpp`), 3 of 3 runs pass:

| Scenario | Expected order | Result |
|---|---|---|
| OSCreateThread / OSResumeThread preemption, OSSleepThread / OSWakeupThread, OSJoinThread + exit value | 1 11 2 12 3 21 4, join value 0x2222 | PASS |
| VI interrupt raised by a host thread, delivered at a back-edge poll, handler wakes a priority-5 thread that runs before the interrupted code continues | 31 40 32 5 | PASS (handler ran 23 ms after the test step began; the device thread raised the interrupt after a 20 ms host sleep, whose exact length was not measured) |
| OSSetAlarm 10 ms while every thread sleeps: idle wait, decrementer -> DecrementerExceptionCallback -> alarm handler -> wakeup | 50 6 | PASS, fired after 10.09 / 10.26 / 10.16 ms |

The crash report was exercised by the first self-test runs (missing OSInit steps): guest read
address, guest function, registers and the OSThread list with fiber state. Instruction tests
unchanged (76,631 / 76,631).

Not yet exercised: nested interrupts, a thread re-created on a used OSThread (stale-fiber
detection), OSCancelThread of a parked thread; they will be checked on the real boot.

## Dev tracing (2026-11-10)

- `tools\build.ps1 -Config Trace` builds with `WRC_TRACE_ENTRY=ON`: every generated function
  starts with a trace hook (empty in Debug / Release). `WRC_TRACE_FUNCS=addr,...` logs the
  first 20 calls of those functions, then every power-of-two call, with LR and r3-r5;
  `WRC_TRACE_PEEK=addr,...` adds guest words to each line. Run with `-Config Trace`.
- `WRC_DISC_TRACE=1` logs every disc read (file, offset, size); without it the first read of each
  file is logged.
- `WRC_PRELOAD=1` keeps level files in RAM (docs/PERFORMANCE.md "Drive reads and GPU load"); the
  trace then shows only the reads that still go to the drive.
- MSL `printf` (0x80178C30) goes to the log as `[printf]` (the retail build prints little).
