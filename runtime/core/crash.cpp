// Host exceptions in guest code -> a report with the guest function, guest address, registers
// and a thread dump (docs/RUNTIME.md "Failure reports").
#include "core/crash.h"

#include <windows.h>

#include "core/log.h"
#include "cpu/guest.h"
#include "os/threads.h"

namespace wrc {
namespace {
const char* name_of(DWORD code) {
  switch (code) {
    case EXCEPTION_ACCESS_VIOLATION: return "access violation";
    case EXCEPTION_STACK_OVERFLOW: return "host stack overflow (guest recursion too deep?)";
    case EXCEPTION_ILLEGAL_INSTRUCTION: return "illegal host instruction";
    case EXCEPTION_INT_DIVIDE_BY_ZERO: return "integer divide by zero";
    case EXCEPTION_PRIV_INSTRUCTION: return "privileged instruction";
    default: return nullptr;
  }
}

void dump_cpu(const CPU& c) {
  log_write(LogLevel::Error, "  guest function 0x%08X  LR 0x%08X  CTR 0x%08X  CR 0x%08X  MSR 0x%08X", c.pc, c.lr, c.ctr,
            get_cr(c), c.msr);
  for (int i = 0; i < 32; i += 4)
    log_write(LogLevel::Error, "  r%-2d %08X  r%-2d %08X  r%-2d %08X  r%-2d %08X", i, c.r[i], i + 1, c.r[i + 1], i + 2,
              c.r[i + 2], i + 3, c.r[i + 3]);
}

thread_local bool t_skip = false;  // crash_handler_skip_this_thread

LONG CALLBACK handler(EXCEPTION_POINTERS* ep) {
  if (t_skip) return EXCEPTION_CONTINUE_SEARCH;
  DWORD code = ep->ExceptionRecord->ExceptionCode;
  const char* what = name_of(code);
  if (!what) return EXCEPTION_CONTINUE_SEARCH;
  static bool once = false;
  if (once) return EXCEPTION_CONTINUE_SEARCH;
  once = true;
  log_write(LogLevel::Error, "CRASH: %s at host %p", what, ep->ExceptionRecord->ExceptionAddress);
  if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
    uintptr_t a = ep->ExceptionRecord->ExceptionInformation[1];
    const char* rw = ep->ExceptionRecord->ExceptionInformation[0] == 1 ? "write" : "read";
    uintptr_t base = reinterpret_cast<uintptr_t>(g_membase);
    if (g_membase && a >= base && a < base + 0x100000000ull)
      log_write(LogLevel::Error, "  %s of guest address 0x%08X (not mapped: outside MEM1/MEM2/locked cache)", rw,
                uint32_t(a - base));
    else
      log_write(LogLevel::Error, "  %s of host address %p (outside guest memory)", rw, reinterpret_cast<void*>(a));
  }
  if (const CPU* c = os::current_cpu()) dump_cpu(*c);
  run_fatal_hook();
  log_write(LogLevel::Error, "exiting (code 3)");
  TerminateProcess(GetCurrentProcess(), 3);
  return EXCEPTION_CONTINUE_SEARCH;
}
}  // namespace

void crash_handler_skip_this_thread() { t_skip = true; }

void crash_handler_install() {
  AddVectoredExceptionHandler(1, handler);
  set_fatal_hook([] { os::dump_threads(); });
}

}  // namespace wrc
