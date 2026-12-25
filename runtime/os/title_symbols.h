// Title addresses the runtime needs (tools/recomp/config/<title>/symbols.txt, emitted by the
// recompiler into generated/title_symbols.cpp). A name missing from the title config is a link
// error, not a silent zero.
#pragma once
#include <cstdint>

namespace wrc::sym {
extern const uint32_t r2, r13, stack_top;
extern const uint32_t OSSaveContext, OSLoadContext, OSSetCurrentContext, OSClearContext, OSInitContext;
extern const uint32_t SelectThread, OSExitThread, __OSThreadInit, OSInitThreadQueue, OSCreateThread, OSResumeThread,
    OSSuspendThread, OSSleepThread, OSWakeupThread, OSJoinThread, OSYieldThread;
extern const uint32_t RunQueue, RunQueueBits, RunQueueHint, Reschedule, SwitchThreadCallback, IdleContext,
    DefaultThread;
extern const uint32_t DBInit, OSExceptionInit, __OSDispatchInterrupt, __OSInterruptInit, __OSSetInterruptHandler, __OSUnmaskInterrupts,
    DecrementerExceptionCallback, __OSInitAlarm, OSCreateAlarm, OSSetAlarm, __AIClockInit;
extern const uint32_t WPADChannelBlocks, WPADDecryptExtension, WPADExtAddTable, WPADExtXorTable;
extern const uint32_t WPADAutoSleepMinutes;
extern const uint32_t GameLevelLoaded, GamePausedFlag;  // input layer: menu / gameplay bindings
// Direct mouse aim (docs/INPUT.md): strat native, controller lookup, player strat offsets.
extern const uint32_t AssWiiGetPointerPos, WiiControllerForIndex, WiiControllerManager, StratBodyYaw, StratPitch,
    StratCamera,
    AssForceCameraUpdate, CameraStratTable, CameraUpdate, CameraFov;
// Frame rate (runtime/os/frame_rate.cpp).
extern const uint32_t EngineFrameRate, EngineFrameRateInit, EngineFrameUpdate, GameFrameDt, GameClock;
extern const uint32_t EngineFrameRateSwitch, EngineFpsInt, EngineFpsTarget, EngineRetracesPerFrame;
// Use prompts (runtime/input/input.cpp): strat native table, HUD instruction text natives and their table entries.
extern const uint32_t NativeTableStart, NativeTableEnd, AssFlashMovieCallY, AssFlashMovieCall, NativeFlashMovieCallY,
    NativeFlashMovieCall;
}  // namespace wrc::sym

namespace wrc::os {
// Fixed low-memory OS globals (docs/OS_NOTES_RCJP8P.md).
constexpr uint32_t kCurrentContextPhys = 0x800000C0;
constexpr uint32_t kCurrentContext = 0x800000D4;
constexpr uint32_t kActiveHead = 0x800000DC;
constexpr uint32_t kActiveTail = 0x800000E0;
constexpr uint32_t kCurrentThread = 0x800000E4;
// OSContext / OSThread offsets of this SDK build.
constexpr uint32_t kCtxCr = 0x80, kCtxLr = 0x84, kCtxCtr = 0x88, kCtxXer = 0x8C, kCtxFpr = 0x90, kCtxFpscr = 0x194,
                   kCtxSrr0 = 0x198, kCtxSrr1 = 0x19C, kCtxState = 0x1A2, kCtxGqr = 0x1A4, kCtxPsf = 0x1C8;
constexpr uint32_t kThState = 0x2C8, kThAttr = 0x2CA, kThSuspend = 0x2CC, kThPrio = 0x2D0, kThQueue = 0x2DC,
                   kThNext = 0x2E0, kThPrev = 0x2E4, kThActiveNext = 0x2FC, kThStackBase = 0x304,
                   kThStackEnd = 0x308;
}  // namespace wrc::os
