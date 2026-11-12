# RVL SDK OS internals as linked in RCJP8P (SDK build 0x4199_60831, OS Oct 2 2008)

Facts read from Ghidra decompiles of the game's own main.dol (`tools/ghidra/decompile.ps1`,
output in `gamedata/analysis/decomp/`, not committed). Addresses are this title's; layouts are
this SDK build's. Names: `tools/recomp/config/RCJP8P/names_RCJP8P.txt`.

## Low-memory OS globals

| Address | Meaning |
|---|---|
| 0x800000C0 | current context, physical address (`ctx & 0x3FFFFFFF`) |
| 0x800000C4 / 0x800000C8 | OS interrupt mask words (masked-out OS interrupt bits; ORed in `__OSDispatchInterrupt`) |
| 0x800000D4 | current OSContext (`OSGetCurrentContext`) |
| 0x800000D8 | thread owning the FPU (OSSetCurrentContext sets MSR[FP] in srr1 when it matches) |
| 0x800000DC / 0x800000E0 | active-thread list head / tail (OSThread link at +0x2FC next, +0x300 prev) |
| 0x800000E4 | current OSThread |

## OSContext (0x2C8 bytes, at offset 0 of OSThread)

gpr[32] +0x000 · cr +0x080 · lr +0x084 · ctr +0x088 · xer +0x08C · fpr[32] +0x090 · fpscr +0x194 ·
srr0 +0x198 · srr1 +0x19C · mode u16 +0x1A0 · state u16 +0x1A2 (bit 0x1 = FPU saved, bit 0x2 =
saved by an exception handler) · gqr[1..7] +0x1A8..+0x1C0 · psf[32] +0x1C8.

`OSSaveContext` (0x8013DD7C) stores r1, r2, r13-r31, GQR1-7, CR, LR (also as srr0), MSR,
CTR, XER, sets saved r3 = 1 and returns 0: loading the context later "returns 1 again".
`OSInitContext` (0x8013DF60): srr0 = entry, r1 = stack, srr1 = 0x9032, r2 / r13 = SDA bases.

## OSThread (0x318 bytes)

state u16 +0x2C8 (0 none, 1 READY, 2 RUNNING, 4 WAITING, 8 MORIBUND) · attr u16 +0x2CA (bit 0
DETACH) · suspend s32 +0x2CC · priority s32 +0x2D0 (effective) · base s32 +0x2D4 · val +0x2D8 ·
queue +0x2DC · link next +0x2E0 prev +0x2E4 · queueJoin +0x2E8 · mutex +0x2F0 · queueMutex
+0x2F4 · linkActive next +0x2FC prev +0x300 · stackBase +0x304 · stackEnd +0x308 · specific[2]
+0x310.

`OSCreateThread` (0x8014544C): thread is created suspended (suspend 1, state READY), context
initialised with `OSInitContext(thread, func, stack - 8)`, LR = `OSExitThread`, r3 = param;
appended to the active list. `OSResumeThread` decrements suspend and queues it.

## Scheduler

Globals: `RunQueue[32]` {head, tail} at 0x806490F0, `RunQueueBits` 0x80750D90 (bit 31 - prio),
`RunQueueHint` 0x80750D8C, `Reschedule` 0x80750D88 (OSDisableScheduler counter),
`SwitchThreadCallback` 0x8074A588, `DefaultThread` 0x80648DD8, idle context 0x806491F0.

`SelectThread(yield)` (0x801451D0), in order:
1. `Reschedule > 0` -> return 0. Current context != current thread -> return 0 (inside an
   interrupt handler's temporary context: no switch now, the hint stays).
2. Current thread RUNNING: unless `yield`, keep running if no queued priority is better
   (`cntlzw(RunQueueBits) >= prio`) -> return 0. Else make it READY and append to its queue.
3. Unless the context state has bit 0x2 (exception-saved), `OSSaveContext(current)`; when that
   returns non-zero (resumed later) -> return 0.
4. Run queue empty: `SwitchThreadCallback(cur, 0)`, current thread = 0, current context = idle
   context, spin with interrupts enabled until `RunQueueBits != 0`, clear idle context.
5. Take the head of the best queue, state RUNNING, `SwitchThreadCallback(cur, next)`, current
   thread = next, `OSSetCurrentContext(next)`, `OSLoadContext(next)` (does not return).
`__OSReschedule` = `if (RunQueueHint) SelectThread(0)`; `OSYieldThread` = `SelectThread(1)`.
Only caller of `OSSaveContext` in the game: SelectThread.

## Interrupts

`ExternalInterruptHandler` (asm, 0x8014272C) saves the interrupted registers into the current
context (state |= 0x2) and calls `__OSDispatchInterrupt(4, context)` (0x80142488):
- reads PI INTSR 0xCC003000 and INTMR 0xCC003004; nothing pending & unmasked -> `OSLoadContext`.
- maps PI causes to OS interrupt bits (MEM 0xCC00401E, DSP 0xCC00500A, AI 0xCD006C00 bit 8,
  EXI 0xCD006800/14/28, PI bits 0x2000 -> PI_CP, 0x1000 -> PI_PE_TOKEN, 0x400 -> VI, 0x200 ->
  PE_FINISH, 0x100 -> PE_TOKEN?, 8 -> DI, 4 -> SI, 2 -> RSW? 0x800 -> ..., 1 -> ERROR, 0x4000 ->
  ACR (IPC)); removes bits masked in 0x800000C4 | 0x800000C8; picks the first by the priority
  table at 0x80564890; handler from `*InterruptHandlerTable` (0x80750D60).
- `OSDisableScheduler(); handler(irq, context); OSEnableScheduler(); __OSReschedule();
  OSLoadContext(context)` - the reschedule may switch threads; the interrupted thread later
  continues from its exception-saved context.

Decrementer: `DecrementerExceptionHandler` (asm, 0x8013CBF0) saves the context and calls
`DecrementerExceptionCallback(8, context)` (0x8013C9C4), which fires due alarms and ends with
`OSLoadContext`.

`OSDisableInterrupts` / `OSEnableInterrupts` / `OSRestoreInterrupts` only clear / set MSR[EE].
