// Indirect calls, native registrations, and the loud failure paths of generated code.
#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <cstdio>
#include <vector>
#include <cstdlib>
#include <unordered_map>

#include "core/log.h"
#include "cpu/guest.h"
#include "os/guest_call.h"

namespace wrc {

struct DispatchEntry {
  uint32_t addr;
  GuestFn fn;
};
// Defined in generated/dispatch.cpp (sorted by address).
extern const uint32_t g_dispatch_count;
extern const DispatchEntry g_dispatch[];

namespace {
std::unordered_map<uint32_t, GuestFn>& natives() {
  static std::unordered_map<uint32_t, GuestFn> m;
  return m;
}
// One pointer per instruction word from the first to the last function: indirect calls look up
// here instead of in the map and by binary search. Natives replace their entry.
std::atomic<GuestFn*> g_table{nullptr};
uint32_t g_table_base = 0, g_table_words = 0;
std::once_flag g_table_once;
GuestFn* table() {
  if (GuestFn* t = g_table.load(std::memory_order_acquire)) [[likely]]
    return t;
  std::call_once(g_table_once, [] {
    if (g_dispatch_count) {
      g_table_base = g_dispatch[0].addr;
      g_table_words = (g_dispatch[g_dispatch_count - 1].addr - g_table_base) / 4 + 1;
    }
    auto* t = static_cast<GuestFn*>(std::calloc(size_t(g_table_words) + 1, sizeof(GuestFn)));
    if (!t) fatal("no memory for the dispatch table");
    for (uint32_t i = 0; i < g_dispatch_count; ++i) t[(g_dispatch[i].addr - g_table_base) / 4] = g_dispatch[i].fn;
    g_table.store(t, std::memory_order_release);
  });
  return g_table.load(std::memory_order_acquire);
}
constexpr uint32_t kNativeReturnLr = 0xFFFFFFF0u;  // LR seen by guest code called from native code
}  // namespace

void register_native(uint32_t addr, GuestFn fn) {
  natives()[addr] = fn;
  GuestFn* t = table();
  const uint32_t off = addr - g_table_base;
  if (!(off & 3) && off / 4 < g_table_words) t[off / 4] = fn;
}

void native_return(CPU& c) {
#if WRC_DEV_CHECKS
  check_ret(c, 0xFFFFFFFFu);
#else
  (void)c;
#endif
}

GuestFn generated_function(uint32_t target) {
  const DispatchEntry* end = g_dispatch + g_dispatch_count;
  const DispatchEntry* it =
      std::lower_bound(g_dispatch, end, target, [](const DispatchEntry& e, uint32_t a) { return e.addr < a; });
  return (it != end && it->addr == target) ? it->fn : nullptr;
}

GuestFn lookup(uint32_t target) {
  GuestFn* t = table();
  const uint32_t off = target - g_table_base;
  if (!(off & 3) && off / 4 < g_table_words) [[likely]]
    return t[off / 4];
  if (!natives().empty()) {  // outside the recompiled code
    auto it = natives().find(target);
    if (it != natives().end()) return it->second;
  }
  return generated_function(target);
}

void dispatch(CPU& c, uint32_t target) {
  GuestFn fn = lookup(target);
  if (!fn)
    fatal("indirect branch to 0x%08X from function 0x%08X: no recompiled function starts there "
          "(teach the analysis or add a config entry)",
          target, c.pc);
  fn(c);
}

uint32_t call_guest(CPU& c, uint32_t addr, std::initializer_list<uint32_t> args) {
  GuestFn fn = lookup(addr);
  if (!fn) fatal("native call to guest 0x%08X: no function there", addr);
  uint32_t lr = c.lr, pc = c.pc, i = 3;
  for (uint32_t a : args) c.r[i++] = a;
  c.lr = kNativeReturnLr;
#if WRC_DEV_CHECKS
  push_ret(c, c.lr);
#endif
  fn(c);
  c.lr = lr;
  c.pc = pc;
  return c.r[3];
}

void unresolved_switch(CPU& c, uint32_t pc, uint32_t target) {
  fatal("switch at 0x%08X (function 0x%08X) jumped to 0x%08X, which is not in its jump table", pc, c.pc, target);
}

void invalid_insn(CPU& c, uint32_t pc, uint32_t word) {
  fatal("invalid / untranslated instruction 0x%08X at 0x%08X (function 0x%08X)", word, pc, c.pc);
}

void invalid_target(CPU& c) { fatal("bl to an address that is not a function start (function 0x%08X)", c.pc); }

#if WRC_DEV_CHECKS
void bad_return(CPU& c, uint32_t pc) {
  fatal("blr at 0x%08X returns to LR=0x%08X but the caller expected 0x%08X (depth %u): guest code "
        "changed LR (setjmp / longjmp / context switch?)",
        pc, c.lr, c.ret_depth && c.ret_depth <= 4096 ? c.ret_stack[c.ret_depth - 1] : 0u, c.ret_depth);
}
#endif

}  // namespace wrc

// ---- function-entry trace (WRC_TRACE_ENTRY builds) -----------------------------------------
namespace wrc {
const uint8_t* g_trace_bits = nullptr;
namespace {
std::vector<uint8_t> g_trace_store;
std::unordered_map<uint32_t, int> g_trace_hits;
struct TraceInit {
  TraceInit() {
    const char* e = std::getenv("WRC_TRACE_FUNCS");
    if (!e) return;
    g_trace_store.assign(0x01800000 / 32, 0);
    for (const char* p = e; *p;) {
      char* end;
      unsigned long a = std::strtoul(p, &end, 16);
      if (end == p) break;
      if (a >= 0x80000000u && a < 0x81800000u) g_trace_store[(a - 0x80000000u) >> 5] |= uint8_t(1u << ((a >> 2) & 7));
      p = *end ? end + 1 : end;
    }
    g_trace_bits = g_trace_store.data();
  }
} g_trace_init;
}  // namespace
void trace_entry(CPU& c, uint32_t addr) {
  int& n = g_trace_hits[addr];
  ++n;
  if (n <= 20 || (n & (n - 1)) == 0)  // the first 20, then every power of two
  {
    // WRC_TRACE_PEEK=addr,...: guest words printed with each traced call
    static std::vector<uint32_t> peek = [] {
      std::vector<uint32_t> v;
      if (const char* e = std::getenv("WRC_TRACE_PEEK"))
        for (const char* p = e; *p;) {
          char* end;
          unsigned long a = std::strtoul(p, &end, 16);
          if (end == p) break;
          v.push_back(uint32_t(a));
          p = *end ? end + 1 : end;
        }
      return v;
    }();
    std::string extra;
    for (uint32_t a : peek) {
      char b[32];
      std::snprintf(b, sizeof b, " [%08X]=%08X", a, rd32(c, a));
      extra += b;
    }
    log_write(LogLevel::Info, "trace: 0x%08X called from LR 0x%08X (r3 0x%08X r4 0x%08X r5 0x%08X) #%d%s", addr, c.lr,
              c.r[3], c.r[4], c.r[5], n, extra.c_str());
  }
}
}  // namespace wrc
