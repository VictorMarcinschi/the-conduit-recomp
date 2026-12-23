#pragma once

namespace wrc {
// Vectored handler for host exceptions in guest code + thread dump on fatal().
void crash_handler_install();
// This thread catches its own access violations from now on (the profiler's stack walks of
// another thread can read through a frame without unwind data): the handler leaves them alone.
void crash_handler_skip_this_thread();
}  // namespace wrc
