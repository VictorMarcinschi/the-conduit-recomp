// Sampling profiler for the game thread (all guest threads are fibers on it): WRC_PROFILE=<start
// seconds>:<seconds> samples the thread every ~1 ms during that window and writes a report of
// exclusive and inclusive samples per host function (recompiled guest functions are f_XXXXXXXX)
// to <out_path>. Dev tool; symbols come from the executable's PDB.
#pragma once

namespace wrc {

// Call on the thread to sample. Does nothing without WRC_PROFILE.
void profiler_start(const char* out_path);
// WRC_PROFILE_THREAD=<name> samples another thread instead of the game thread: that thread calls
// this with its name ("cp": the GX command processor, which records the renderer's draws).
void profiler_start_thread(const char* name);

}  // namespace wrc
