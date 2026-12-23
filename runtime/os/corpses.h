// Dead enemies (runtime/os/corpses.cpp).
#pragma once

namespace wrc::os {
// After the DOL is loaded, before __start: dead enemies stay (WRC_KEEP_BODIES=1, opt-in) and the
// dev strat census / teleport / aim helpers (WRC_STRAT_CENSUS=1, docs/STRATS_RCJP8P.md).
void corpses_init();
}  // namespace wrc::os
