// Small OS replacements whose originals only talk to hardware the runtime implements natively.
// Each one says what the original does and what is kept (docs/BOOT_RCJP8P.md).
#include "core/log.h"
#include "cpu/guest.h"
#include "os/guest_call.h"
#include "os/title_symbols.h"

namespace wrc::hle {

// Original (0x8013D434): __AIClockInit(1); then boots the DSP with a 0x80-byte init program
// (reset via DSP CSR 0xCC00500A, ARAM DMA 0xCC005020-28, mailbox 0xCC005000-06 handshake) and
// restores the 0x80 bytes at 0x81000000 it borrowed. The DSP is replaced by native AX microcode
// HLE (Phase 7), so only the AI clock setup is kept.
void __OSInitAudioSystem(CPU& c) { call_guest(c, sym::__AIClockInit, {1}); }

// Original (0x8013D5FC): halts the DSP through the same CSR / mailbox handshake. Nothing to stop.
void __OSStopAudioSystem(CPU& c) { (void)c; }

// Original (0x80142F5C): rfi into fn's physical address with MSR[IR|DR] cleared (real mode); fn
// reprograms BATs and rfi's back to LR with the MMU on. No MMU in the runtime: call fn at its
// cached address. It is a nested call: fn's closing rfi returns here, then we return.
void RealMode(CPU& c) {
#if WRC_DEV_CHECKS
  push_ret(c, c.lr);
#endif
  dispatch(c, c.r[3] | 0x80000000u);
}

}  // namespace wrc::hle
