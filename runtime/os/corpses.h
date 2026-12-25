// Dead enemies (runtime/os/corpses.cpp).
#pragma once
#include "cpu/guest.h"

namespace wrc::os {
// After the DOL is loaded, before __start: dead enemies stay (WRC_KEEP_BODIES=1, opt-in) and the
// dev strat census / teleport / aim helpers (WRC_STRAT_CENSUS=1, docs/STRATS_RCJP8P.md).
void corpses_init();
// Once per game frame (guest thread, from ass_WiiGetPointerPos): keeps room in the strat heaps kept bodies fill.
void corpses_frame(CPU& c);
}  // namespace wrc::os
