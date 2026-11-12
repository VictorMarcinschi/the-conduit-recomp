// Guest threads as fibers (docs/RUNTIME.md, docs/OS_NOTES_RCJP8P.md).
#pragma once
#include <setjmp.h>

#include <cstdint>

#include "cpu/guest.h"

namespace wrc::os {

struct GuestThread {
  uint32_t ctx = 0;          // OSThread / OSContext guest address (0 = boot thread before binding)
  void* fiber = nullptr;     // host fiber
  CPU* cpu = nullptr;        // this thread's register file
  bool owns_cpu = false;
  bool parked = false;       // suspended inside SelectThread (resumes there)
  uint32_t stamp_srr0 = 0, stamp_r1 = 0;  // values written into the context at switch-out
  // Interrupt returns: OSLoadContext(ctx) of an exception-saved context longjmps here.
  struct IrqFrame {
    jmp_buf jb;
    uint32_t ctx;
  };
  IrqFrame* irq[4] = {};
  int irq_depth = 0;
};

// Converts the calling host thread into the guest host thread; `boot` is the boot CPU.
void threads_init(CPU& boot);
GuestThread* current();
CPU* current_cpu();  // for crash reports

// Print every OSThread in the active list (state, priority, saved context, host-side position).
void dump_threads();

}  // namespace wrc::os
