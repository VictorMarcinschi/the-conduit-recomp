// Native code calling guest functions, and native functions callable from guest code.
#pragma once
#include <cstdint>
#include <initializer_list>

#include "cpu/guest.h"

namespace wrc {

// Calls the recompiled (or HLE) function at `addr` with r3.. = args; returns r3. LR is preserved
// for the native caller; the callee's blr is checked against the return address as usual.
uint32_t call_guest(CPU& c, uint32_t addr, std::initializer_list<uint32_t> args = {});

// Register a native function under a guest address (tests, HLE trampolines). It is found by
// dispatch() / lookup() before the recompiled table. A native function must end with
// native_return(c) (pops the dev-build return check like a guest blr).
void register_native(uint32_t addr, GuestFn fn);
void native_return(CPU& c);

// The recompiled function at `addr`, ignoring registered natives (a native that wraps a guest
// function calls the original through it); nullptr if none starts there.
GuestFn generated_function(uint32_t addr);

}  // namespace wrc
