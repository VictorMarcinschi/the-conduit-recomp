// See profiler.h. Sampling: suspend the thread, read its context, walk the stack with the x64
// unwind tables (RtlVirtualUnwind; no dbghelp while sampling), resume. Symbols are resolved once
// at the end.
#include "core/profiler.h"

#include <windows.h>
#include <dbghelp.h>
#include <timeapi.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/crash.h"
#include "core/log.h"

#pragma comment(lib, "dbghelp.lib")
#pragma comment(lib, "winmm.lib")

namespace wrc {
namespace {

constexpr int kDepth = 48;

struct Sample {
  uint64_t pc[kDepth];
  int n;
};

// A frame without usable unwind data (a thread stopped inside a driver, as the CP thread often
// is) can send the walk through a wild stack pointer: the read faults, and the sample keeps the
// frames found so far (run defer-base-profcp crashed there before this guard).
int walk(CONTEXT ctx, uint64_t* out) {
  volatile int n = 0;
  __try {
    for (; n < kDepth && ctx.Rip; n = n + 1) {
      out[n] = ctx.Rip;
      DWORD64 base = 0;
      PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(ctx.Rip, &base, nullptr);
      if (!fe) {  // leaf without unwind data: return address on top of the stack
        if (!ctx.Rsp) break;
        ctx.Rip = *reinterpret_cast<DWORD64*>(ctx.Rsp);
        ctx.Rsp += 8;
        continue;
      }
      void* hd = nullptr;
      DWORD64 ef = 0;
      RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, ctx.Rip, fe, &ctx, &hd, &ef, nullptr);
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    if (n < kDepth) n = n + 1;  // the frame whose unwind faulted is recorded
  }
  return n;
}

std::string g_out_path;  // set by the game thread's profiler_start, for profiler_start_thread

void report(const std::vector<Sample>& samples, const std::string& out_path, double seconds, const std::string& who) {
  HANDLE proc = GetCurrentProcess();
  SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME);
  SymInitialize(proc, nullptr, TRUE);
  std::unordered_map<uint64_t, std::string> names;  // pc -> function
  auto name = [&](uint64_t pc) -> const std::string& {
    auto it = names.find(pc);
    if (it != names.end()) return it->second;
    alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 512];
    auto* si = reinterpret_cast<SYMBOL_INFO*>(buf);
    si->SizeOfStruct = sizeof(SYMBOL_INFO);
    si->MaxNameLen = 511;
    DWORD64 disp = 0;
    std::string s;
    if (SymFromAddr(proc, pc, &disp, si)) s.assign(si->Name, si->NameLen);
    else {
      char b[32];
      std::snprintf(b, sizeof b, "?%llX", (unsigned long long)pc);
      s = b;
    }
    return names.emplace(pc, std::move(s)).first->second;
  };
  std::unordered_map<std::string, uint64_t> excl, incl;
  for (const Sample& s : samples) {
    if (!s.n) continue;
    ++excl[name(s.pc[0])];
    std::unordered_set<std::string> seen;
    for (int i = 0; i < s.n; ++i)
      if (seen.insert(name(s.pc[i])).second) ++incl[name(s.pc[i])];
  }
  auto sorted = [](const std::unordered_map<std::string, uint64_t>& m) {
    std::vector<std::pair<std::string, uint64_t>> v(m.begin(), m.end());
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
    return v;
  };
  FILE* f = std::fopen(out_path.c_str(), "w");
  if (!f) return;
  double total = double(samples.size());
  std::fprintf(f, "%zu samples over %.1f s of the %s thread\n\n== exclusive ==\n", samples.size(), seconds, who.c_str());
  int k = 0;
  for (auto& [n, c] : sorted(excl)) {
    if (++k > 80) break;
    std::fprintf(f, "%6.2f %%  %7llu  %s\n", 100.0 * c / total, (unsigned long long)c, n.c_str());
  }
  std::fprintf(f, "\n== inclusive ==\n");
  k = 0;
  for (auto& [n, c] : sorted(incl)) {
    if (++k > 150) break;
    std::fprintf(f, "%6.2f %%  %7llu  %s\n", 100.0 * c / total, (unsigned long long)c, n.c_str());
  }
  // Who calls the top exclusive functions: the first 4 frames above each, as one chain.
  std::fprintf(f, "\n== callers of the top exclusive functions ==\n");
  k = 0;
  for (auto& [n, c] : sorted(excl)) {
    if (++k > 12) break;
    std::unordered_map<std::string, uint64_t> chains;
    for (const Sample& s : samples) {
      if (!s.n || name(s.pc[0]) != n) continue;
      std::string ch;
      for (int i = 1; i < s.n && i <= 5; ++i) ch += (i > 1 ? " < " : "") + name(s.pc[i]);
      ++chains[ch];
    }
    std::fprintf(f, "%s (%llu)\n", n.c_str(), (unsigned long long)c);
    int j = 0;
    for (auto& [ch, cc] : sorted(chains)) {
      if (++j > 4) break;
      std::fprintf(f, "    %6llu  %s\n", (unsigned long long)cc, ch.c_str());
    }
  }
  // WRC_PROFILE_TREE=<function>[,...]: what runs below it (part of the name; the outermost match counts).
  if (const char* want = std::getenv("WRC_PROFILE_TREE"); want && *want) {
    std::string list = want;
    for (size_t at = 0; at <= list.size();) {
      const size_t end = std::min(list.find(',', at), list.size());
      const std::string root = list.substr(at, end - at);
      at = end + 1;
      if (root.empty()) continue;
      std::map<std::string, uint64_t> paths;  // "a/b/c" -> samples; sorted, so parents come first
      for (const Sample& s : samples) {
        int i = s.n - 1;
        while (i >= 0 && name(s.pc[i]).find(root) == std::string::npos) --i;
        std::string path;
        for (int d = 0; i >= 0 && d < 7; --i, ++d) ++paths[path += (d ? "\x01" : "") + name(s.pc[i])];
      }
      std::fprintf(f, "\n== below %s ==\n", root.c_str());
      for (auto& [path, n] : paths) {
        if (double(n) < total * 0.002) continue;
        const size_t cut = path.rfind('\x01');
        const auto depth = std::count(path.begin(), path.end(), '\x01');
        std::fprintf(f, "%6.2f %%  %*s%s\n", 100.0 * double(n) / total, int(depth * 2), "",
                     path.c_str() + (cut == std::string::npos ? 0 : cut + 1));
      }
    }
  }
  std::fclose(f);
  log_write(LogLevel::Info, "profiler: %zu samples written to %s", samples.size(), out_path.c_str());
}

}  // namespace

namespace {
void start_on(HANDLE th, const char* out_path, const char* who_name);
HANDLE this_thread() {
  HANDLE th = nullptr;
  DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &th,
                  THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0);
  return th;
}
// A thread named by WRC_PROFILE_THREAD that started before the game thread set the output path.
HANDLE g_named_thread = nullptr;
std::string g_named;
}  // namespace

void profiler_start(const char* out_path) {
  if (!std::getenv("WRC_PROFILE") || !out_path) return;
  g_out_path = out_path;
  const char* other = std::getenv("WRC_PROFILE_THREAD");
  if (other && *other && std::strcmp(other, "game")) {  // that thread is sampled (profiler_start_thread)
    if (g_named_thread) start_on(g_named_thread, out_path, g_named.c_str());
    return;
  }
  start_on(this_thread(), out_path, "game");
}

void profiler_start_thread(const char* name) {
  const char* other = std::getenv("WRC_PROFILE_THREAD");
  if (!other || std::strcmp(other, name) || !std::getenv("WRC_PROFILE")) return;
  if (g_out_path.empty()) {  // the game thread starts it once it knows where to write
    g_named_thread = this_thread();
    g_named = name;
    return;
  }
  start_on(this_thread(), g_out_path.c_str(), name);
}

namespace {
void start_on(HANDLE th, const char* out_path, const char* who_name) {
  const char* e = std::getenv("WRC_PROFILE");
  if (!e || !out_path || !th) return;
  const std::string who = who_name;
  double start = std::atof(e), len = 10;
  if (const char* c = std::strchr(e, ':')) len = std::atof(c + 1);
  std::string out = out_path;
  log_write(LogLevel::Info, "profiler: sampling the %s thread from %.0f s for %.0f s", who_name, start, len);
  std::thread([th, start, len, out, who] {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    crash_handler_skip_this_thread();  // walk() catches its own faults
    // a high-resolution timer: Sleep(1) can be 15.6 ms when the process has no visible window
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    timeBeginPeriod(1);
    auto t0 = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(std::chrono::duration<double>(start));
    std::vector<Sample> samples;
    samples.reserve(size_t(len * 1100));
    auto t1 = std::chrono::steady_clock::now();
    uint32_t rnd = 0x2F6E2B1u;
    while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t1).count() < len) {
      // The timer below wakes on the system tick, and so does the clock thread that delivers the
      // guest's 1 ms alarms: without a random delay the samples land in the interrupt handlers
      // (40 % of the game thread in a profile, 2.5 % measured with the time stamp counter).
      rnd ^= rnd << 13, rnd ^= rnd >> 17, rnd ^= rnd << 5;
      const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(rnd % 1000);
      while (std::chrono::steady_clock::now() < until) YieldProcessor();
      if (SuspendThread(th) != DWORD(-1)) {
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        Sample s{};
        if (GetThreadContext(th, &ctx)) s.n = walk(ctx, s.pc);
        ResumeThread(th);
        samples.push_back(s);
      }
      LARGE_INTEGER due;
      due.QuadPart = -10000;  // 1 ms, relative
      SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
      WaitForSingleObject(timer, INFINITE);
    }
    (void)t0;
    report(samples, out, len, who);
  }).detach();
}
}  // namespace

}  // namespace wrc
