#include "ios/disc.h"

#include <windows.h>

#include <algorithm>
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
  return true;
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
