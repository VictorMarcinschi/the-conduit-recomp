#include "ios/disc.h"

#include <windows.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <new>
#include <thread>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <unordered_map>

#include "core/log.h"

namespace wrc::ios {
namespace {
bool slurp(const std::filesystem::path& p, std::vector<uint8_t>* out) {
  FILE* f = _wfopen(p.c_str(), L"rb");
  if (!f) return false;
  std::fseek(f, 0, SEEK_END);
  out->resize(size_t(std::ftell(f)));
  std::fseek(f, 0, SEEK_SET);
  bool ok = std::fread(out->data(), 1, out->size(), f) == out->size();
  std::fclose(f);
  return ok;
}
uint32_t be32(const std::vector<uint8_t>& b, size_t o) {
  return (uint32_t(b[o]) << 24) | (uint32_t(b[o + 1]) << 16) | (uint32_t(b[o + 2]) << 8) | b[o + 3];
}

// Small cache of open file handles (the game reads many files repeatedly).
struct FileCache {
  std::mutex m;
  std::unordered_map<std::wstring, FILE*> open;
  FILE* get(const std::wstring& p) {
    auto it = open.find(p);
    if (it != open.end()) return it->second;
    if (open.size() > 64) {
      for (auto& [k, f] : open) std::fclose(f);
      open.clear();
    }
    FILE* f = _wfopen(p.c_str(), L"rb");
    if (f) open[p] = f;
    return f;
  }
} g_files;

// WRC_PRELOAD=1: whole level files in RAM, so that a level does not go back to the drive while it
// is played (the game streams sounds in 32 KB reads all the time). Level files are NN_*: 99 is
// shared by all levels (349 MB, loaded at the start and kept), the others belong to one chapter
// (32-167 MB, loaded when the game first reads one of its files). The two chapters used last stay.
// Movies are read once, front to back, and are not kept. Until a file is in RAM, and whenever it
// cannot be, reads go to the file as before.
constexpr int kSharedGroup = 99;
struct Preload {
  bool on = false;
  int current = -1, previous = -1;  // chapters
  std::deque<int> queue;
  std::condition_variable cv;
  uint64_t bytes = 0;               // in RAM now
  uint64_t from_ram = 0, from_file = 0;  // reads of level files
} g_pre;

int level_group(const std::filesystem::path& p) {
  const std::wstring n = p.filename().wstring();
  auto digit = [](wchar_t c) { return c >= L'0' && c <= L'9'; };
  if (n.size() < 3 || !digit(n[0]) || !digit(n[1]) || n[2] != L'_') return -1;
  return (n[0] - L'0') * 10 + (n[1] - L'0');
}
}  // namespace

DiscImage& disc() {
  static DiscImage d;
  return d;
}

bool DiscImage::open(const std::string& root, std::string* err) {
  namespace fs = std::filesystem;
  fs::path sys = fs::path(root) / "sys", files = fs::path(root) / "files";
  std::vector<uint8_t> fst;
  if (!slurp(sys / "boot.bin", &header_) || !slurp(sys / "fst.bin", &fst)) {
    *err = "cannot read sys/boot.bin / sys/fst.bin";
    return false;
  }
  slurp(fs::path(root) / "tmd.bin", &tmd_);
  // Wii boot.bin: 0x420 DOL offset >> 2, 0x424 FST offset >> 2 (YAGCD / WiiBrew "Wii disc").
  uint64_t dol = uint64_t(be32(header_, 0x420)) << 2, fsto = uint64_t(be32(header_, 0x424)) << 2;
  auto add = [&](uint64_t off, const fs::path& p) {
    std::error_code ec;
    uint64_t sz = fs::file_size(p, ec);
    if (!ec) extents_.push_back({off, sz, p.wstring()});
  };
  add(0, sys / "boot.bin");
  add(0x440, sys / "bi2.bin");
  add(0x2440, sys / "apploader.img");
  add(dol, sys / "main.dol");
  add(fsto, sys / "fst.bin");
  // FST: 12-byte entries, Wii file offsets stored >> 2; names after the entries.
  uint32_t count = be32(fst, 8), strtab = count * 12;
  std::vector<std::pair<uint32_t, fs::path>> dirs{{count, files}};
  for (uint32_t i = 1; i < count; ++i) {
    while (dirs.size() > 1 && i >= dirs.back().first) dirs.pop_back();
    uint32_t w0 = be32(fst, i * 12), a = be32(fst, i * 12 + 4), b = be32(fst, i * 12 + 8);
    std::string name(reinterpret_cast<const char*>(&fst[strtab + (w0 & 0xFFFFFF)]));
    fs::path p = dirs.back().second / name;
    if (w0 >> 24) dirs.push_back({b, p});
    else extents_.push_back({uint64_t(a) << 2, b, p.wstring()});
  }
  // WRC_OVERLAY=<dir>: a file at <dir>/<path under files/> with the same size replaces the
  // extracted one (test start points, e.g. CDGame.txt LOAD_TO_START_LEVEL ON; the
  // extracted files stay untouched). Different sizes are refused (the FST is not rewritten).
  if (const char* ov = std::getenv("WRC_OVERLAY")) {
    fs::path odir(ov);
    for (auto& e : extents_) {
      std::error_code ec;
      fs::path rel = fs::path(e.path).lexically_relative(files);
      if (rel.empty() || rel.native()[0] == L'.') continue;
      fs::path o = odir / rel;
      if (!fs::exists(o, ec)) continue;
      uint64_t sz = fs::file_size(o, ec);
      if (ec || sz != e.size) {
        log_write(LogLevel::Error, "disc overlay: %s has %llu bytes, the disc file %llu: not used",
                  o.string().c_str(), (unsigned long long)sz, (unsigned long long)e.size);
        continue;
      }
      log_write(LogLevel::Info, "disc overlay: %s replaces files/%s", o.string().c_str(), rel.string().c_str());
      e.path = o.wstring();
    }
  }
  std::sort(extents_.begin(), extents_.end(), [](const Extent& x, const Extent& y) { return x.offset < y.offset; });
  for (auto& e : extents_) end_ = std::max(end_, e.offset + e.size);
  log_write(LogLevel::Info, "disc: %zu extents, partition data up to 0x%llX", extents_.size(),
            (unsigned long long)end_);
  preload_init();
  return true;
}

void DiscImage::preload_init() {
  const char* e = std::getenv("WRC_PRELOAD");
  if (!e || *e != '1') return;
  for (auto& x : extents_) x.group = level_group(x.path);
  g_pre.on = true;
  g_pre.queue.push_back(kSharedGroup);
  std::thread([this] { preload_thread(); }).detach();
}

void DiscImage::preload_touch(int group) {
  if (group == kSharedGroup || group == g_pre.current) return;
  if (group == g_pre.previous) {
    std::swap(g_pre.current, g_pre.previous);
    return;
  }
  const int drop = g_pre.previous;
  g_pre.previous = g_pre.current;
  g_pre.current = group;
  if (drop >= 0)
    for (auto& x : extents_)
      if (x.group == drop && x.ram) {
        x.ram.reset();
        g_pre.bytes -= x.size;
      }
  g_pre.queue.push_back(group);
  g_pre.cv.notify_one();
}

void DiscImage::preload_thread() {
  for (;;) {
    int group;
    {
      std::unique_lock lk(g_files.m);
      g_pre.cv.wait(lk, [] { return !g_pre.queue.empty(); });
      // The chapter being loaded by the game goes before the shared files.
      auto it = std::find(g_pre.queue.begin(), g_pre.queue.end(), g_pre.current);
      if (it == g_pre.queue.end()) it = g_pre.queue.begin();
      group = *it;
      g_pre.queue.erase(it);
    }
    const ULONGLONG t0 = GetTickCount64();
    uint64_t loaded = 0;
    // offset, size, path and group never change after open(); only ram needs the mutex.
    for (auto& x : extents_) {
      if (x.group != group || !x.size) continue;
      {
        std::lock_guard lk(g_files.m);
        if (x.ram) continue;
        if (group != kSharedGroup && group != g_pre.current && group != g_pre.previous) break;  // left already
      }
      MEMORYSTATUSEX ms{sizeof ms};
      if (GlobalMemoryStatusEx(&ms) && ms.ullAvailPhys < x.size + (1ull << 30)) {
        log_once(0xD15E0000000ull, LogLevel::Warn, "disc preload: under 1 GB of memory would stay free: files are read from the drive");
        break;
      }
      std::unique_ptr<uint8_t[]> b(new (std::nothrow) uint8_t[size_t(x.size)]);
      FILE* f = b ? _wfopen(x.path.c_str(), L"rb") : nullptr;
      if (!f) continue;
      const bool ok = std::fread(b.get(), 1, size_t(x.size), f) == x.size;
      std::fclose(f);
      if (!ok) {
        log_write(LogLevel::Warn, "disc preload: cannot read all of %ls: read from the drive when needed", x.path.c_str());
        continue;
      }
      std::lock_guard lk(g_files.m);
      if (group != kSharedGroup && group != g_pre.current && group != g_pre.previous) break;
      x.ram = std::move(b);
      g_pre.bytes += x.size;
      loaded += x.size;
    }
    std::lock_guard lk(g_files.m);
    log_write(LogLevel::Info, "disc preload: files %02d_*: %.0f MB in %.1f s, %.0f MB in RAM (level file reads so far: %llu from RAM, %llu from the drive)",
              group, double(loaded) / 1048576.0, double(GetTickCount64() - t0) / 1000.0, double(g_pre.bytes) / 1048576.0,
              (unsigned long long)g_pre.from_ram, (unsigned long long)g_pre.from_file);
  }
}

bool DiscImage::read(uint64_t offset, void* dst, uint32_t len) {
  auto* out = static_cast<uint8_t*>(dst);
  std::memset(out, 0, len);
  if (offset + len > end_ + 0x100000) return false;
  std::lock_guard lk(g_files.m);
  auto it = std::upper_bound(extents_.begin(), extents_.end(), offset,
                             [](uint64_t o, const Extent& e) { return o < e.offset; });
  if (it != extents_.begin()) --it;
  uint64_t covered = 0;
  for (; it != extents_.end() && it->offset < offset + len; ++it) {
    uint64_t lo = std::max(offset, it->offset), hi = std::min(offset + len, it->offset + it->size);
    if (lo >= hi) continue;
    if (g_pre.on && it->group >= 0) {
      preload_touch(it->group);
      if (it->ram) {
        std::memcpy(out + (lo - offset), it->ram.get() + (lo - it->offset), size_t(hi - lo));
        covered += hi - lo;
        ++g_pre.from_ram;
        continue;
      }
      ++g_pre.from_file;
    }
    FILE* f = g_files.get(it->path);
    if (!f) continue;
    // First read of each disc file, with the time (which files a screen streams; WRC_DISC_TRACE=1
    // logs every read).
    static const bool trace = [] {
      const char* e = std::getenv("WRC_DISC_TRACE");
      return e && *e == '1';
    }();
    if (trace) log_write(LogLevel::Info, "disc: read %ls +0x%llX 0x%llX", it->path.c_str(),
                         (unsigned long long)(lo - it->offset), (unsigned long long)(hi - lo));
    else log_once(0xD15D0000000ull ^ it->offset, LogLevel::Info, "disc: first read of %ls", it->path.c_str());
    _fseeki64(f, int64_t(lo - it->offset), SEEK_SET);
    covered += std::fread(out + (lo - offset), 1, size_t(hi - lo), f);
  }
  if (covered < len)
    log_once(0xD15C0000000ull ^ offset, LogLevel::Warn,
             "disc read 0x%llX + 0x%X: %llu bytes not backed by any extracted file (read as zero)",
             (unsigned long long)offset, len, (unsigned long long)(len - covered));
  return true;
}

}  // namespace wrc::ios
