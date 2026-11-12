#pragma once
#include <cstdint>
#include <string>

namespace wrc {
// Loads main.dol into guest memory: BSS zeroed first, then every section copied (.sdata /
// .sdata2 lie inside the BSS range). Returns the entry point, 0 on failure (message in err).
uint32_t load_dol(const std::string& path, std::string* err);
}  // namespace wrc
