#pragma once

namespace wrc {
// Vectored handler for host exceptions in guest code + thread dump on fatal().
void crash_handler_install();
}  // namespace wrc
