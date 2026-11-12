#pragma once
// Logging. Rule from static-recomp: unknown things log once per reason, with the guest PC.
#include <cstdint>

namespace wrc {

enum class LogLevel { Trace, Info, Warn, Error };

void log_init(const char* path);  // nullptr: stderr only
// Folder of the log file (run folder for captures / screenshots); "." without a log file.
const char* run_dir();
void log_write(LogLevel lvl, const char* fmt, ...);
// Logs only the first time `key` is seen (e.g. a hardware register address, an unknown ioctl).
bool log_once(uint64_t key, LogLevel lvl, const char* fmt, ...);
[[noreturn]] void fatal(const char* fmt, ...);
// Called by fatal() before exiting (thread dump etc.); also by the crash handler.
void set_fatal_hook(void (*hook)());
void run_fatal_hook();

}  // namespace wrc

#define WRC_INFO(...) ::wrc::log_write(::wrc::LogLevel::Info, __VA_ARGS__)
#define WRC_WARN(...) ::wrc::log_write(::wrc::LogLevel::Warn, __VA_ARGS__)
#define WRC_ERROR(...) ::wrc::log_write(::wrc::LogLevel::Error, __VA_ARGS__)
