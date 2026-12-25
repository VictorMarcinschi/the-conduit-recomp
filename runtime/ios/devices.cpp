// IOS devices, added in the order the boot log asks for them (docs/BOOT_RCJP8P.md).
// Facts: WiiBrew "/dev/di", "/dev/fs", "/shared2/sys/SYSCONF" (fetched 2026-11-10), noted per item.
#include <windows.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "core/log.h"
#include "ios/disc.h"
#include "ios/ios.h"

namespace wrc::ios {
namespace {
namespace fs = std::filesystem;

void wbytes(CPU& c, uint32_t dst, const void* src, uint32_t n) {
  const auto* p = static_cast<const uint8_t*>(src);
  for (uint32_t i = 0; i < n; ++i) wr8(c, dst + i, p[i]);
}
void rbytes(CPU& c, uint32_t src, void* dst, uint32_t n) {
  auto* p = static_cast<uint8_t*>(dst);
  for (uint32_t i = 0; i < n; ++i) p[i] = rd8(c, src + i);
}
std::string guest_str(CPU& c, uint32_t a, uint32_t max = 64) {
  std::string s;
  for (uint32_t i = 0; i < max; ++i) {
    char ch = char(rd8(c, a + i));
    if (!ch) break;
    s += ch;
  }
  return s;
}

// ---- /dev/stm ---------------------------------------------------------------------------------
// WiiBrew does not document the STM ioctl numbers: immediate requests succeed (logged once per
// number); the event hook waits for a power / reset event, which never comes here.
class StmImmediate : public Handle {
 public:
  int32_t ioctl(CPU&, uint32_t cmd, uint32_t, uint32_t in_len, uint32_t, uint32_t out_len) override {
    log_once(0x57300000ull | cmd, LogLevel::Info, "STM immediate ioctl 0x%X (in %u, out %u) -> 0", cmd, in_len, out_len);
    return kOk;
  }
};
class StmEventHook : public Handle {
 public:
  int32_t ioctl(CPU&, uint32_t cmd, uint32_t, uint32_t, uint32_t, uint32_t) override {
    log_write(LogLevel::Info, "STM event hook ioctl 0x%X: pending (no power / reset events)", cmd);
    return kPending;
  }
};

// ---- /dev/di (WiiBrew "/dev/di"): 1 = success, 2 = drive error, 0x80 = bad argument -------------
// Single-layer Wii DVD: 0x118240000 bytes (the reference dump size, docs/DISCOVERY). Reads past it
// fail like a real drive; the game's device check expects that (Error #001 otherwise).
constexpr uint64_t kSingleLayerSize = 0x118240000ull;
// Drive error code reported by RequestError (0xE0) after a failed read: sense key 5, ASC 0x21
// "logical block address out of range".
constexpr uint32_t kDiErrLbaOutOfRange = 0x00052100;

class Di : public Handle {
  uint32_t last_error_ = 0;

 public:
  int32_t ioctl(CPU& c, uint32_t cmd, uint32_t in, uint32_t, uint32_t out, uint32_t out_len) override {
    uint8_t op = rd8(c, in);
    switch (op) {
      case 0x12: {  // Inquiry: revision 2, device code 0x20, date 2006-05-26 (drive identification)
        const uint32_t v[8] = {0x00000002, 0x20060526, 0x41000000, 0, 0, 0, 0, 0};
        for (uint32_t i = 0; i < 8 && 4 * i < out_len; ++i) wr32(c, out + 4 * i, v[i]);
        return 1;
      }
      case 0x70: {  // ReadDiskID: first 0x20 bytes of the disc header
        wbytes(c, out, disc().header().data(), std::min<uint32_t>(0x20, out_len));
        return 1;
      }
      case 0x71: {  // Read: +4 length, +8 offset >> 2, decrypted partition data
        uint32_t len = rd32(c, in + 4);
        uint64_t off = uint64_t(rd32(c, in + 8)) << 2;
        if (len > out_len) return 0x20;
        std::vector<uint8_t> buf(len);
        if (!disc().read(off, buf.data(), len)) return 2;
        wbytes(c, out, buf.data(), len);
        return 1;
      }
      case 0x7A: if (out) wr32(c, out, 0); return 1;  // cover register: closed, no interrupt
      case 0x88: if (out) wr32(c, out, 2); return 1;  // cover status: 2 = disc inserted
      case 0x83: case 0x84: case 0x95: case 0x96: if (out) wr32(c, out, 0); return 1;
      case 0xE0: if (out) wr32(c, out, last_error_); return 1;  // request error
      case 0x79: return 4;                            // wait for cover close
      case 0xA4:  // ReportKey (CSS): a Wii drive refuses it; the game's __DVDCheckDevice requires
                  // the error and accepts RequestError 0x053100 or 0x052000 afterwards.
        last_error_ = 0x00053100;
        return 2;
      case 0x7E: case 0x85: case 0x86: case 0x87: case 0x89: case 0x8A: case 0x8C: case 0xAB: case 0xE3:
        return 1;
      case 0x8D: {  // unencrypted read (outside the partition)
        uint32_t len = rd32(c, in + 4);
        uint64_t off = uint64_t(rd32(c, in + 8)) << 2;
        if (off + len > kSingleLayerSize) {
          last_error_ = kDiErrLbaOutOfRange;
          log_write(LogLevel::Info, "DI unencrypted read 0x%llX + 0x%X beyond the disc: drive error",
                    (unsigned long long)off, len);
          return 2;
        }
        last_error_ = 0;
        for (uint32_t i = 0; i < len; ++i) wr8(c, out + i, 0);
        if (off < disc().header().size())  // disc header (game ID ...) is the partition's boot.bin start
          wbytes(c, out, disc().header().data() + off, uint32_t(std::min<uint64_t>(len, disc().header().size() - off)));
        else
          log_once(0x8D0000000ull ^ off, LogLevel::Warn, "DI unencrypted read 0x%llX + 0x%X: not available, zeros",
                   (unsigned long long)off, len);
        return 1;
      }
      default:
        log_once(0xD100000000ull | op, LogLevel::Warn, "DI ioctl 0x%02X (out %u bytes): not implemented, returning 0x80",
                 op, out_len);
        return 0x80;
    }
  }
  int32_t ioctlv(CPU& c, uint32_t cmd, const std::vector<Vec>& in, const std::vector<Vec>& io) override {
    uint8_t op = in.empty() ? 0 : rd8(c, in[0].addr);
    if (op == 0x8B) {  // open partition: out[0] TMD, out[1] ES error
      const auto& tmd = disc().tmd();
      if (!io.empty()) wbytes(c, io[0].addr, tmd.data(), std::min<uint32_t>(io[0].len, uint32_t(tmd.size())));
      if (io.size() > 1) wr32(c, io[1].addr, 0);
      log_write(LogLevel::Info, "DI open partition at 0x%llX (TMD %zu bytes)",
                (unsigned long long)(uint64_t(rd32(c, in[0].addr + 4)) << 2), tmd.size());
      return 1;
    }
    log_once(0xD1F000000ull | op, LogLevel::Warn, "DI ioctlv 0x%02X (cmd 0x%X): not implemented, returning 0x80", op, cmd);
    return 0x80;
  }
};

// ---- /dev/fs and NAND files (WiiBrew "/dev/fs") ---------------------------------------------
constexpr int32_t kFsEInval = -101, kFsEAccess = -102, kFsEExist = -105, kFsENoEnt = -106;

fs::path nand_path(const std::string& p) { return fs::path(user_root()) / "nand" / fs::path(p).relative_path(); }

// BT.DINF: u8 count, 10 registered + 6 active entries of {BD address (6), name (0x40)}. The
// virtual remote (00:1F:32:52:43:4A, runtime/ios/bluetooth.cpp) is registered and active, as a
// paired remote would be. Address byte order: as displayed (MSB first) - to confirm in the log.
std::vector<uint8_t> bt_dinf() {
  std::vector<uint8_t> d(1 + 16 * 0x46, 0);
  d[0] = 1;
  const uint8_t addr[6] = {0x00, 0x1F, 0x32, 0x52, 0x43, 0x4A};
  const char* name = "Nintendo RVL-CNT-01";
  for (int slot : {0, 10}) {  // registered[0], active[0]
    uint8_t* e = &d[1 + slot * 0x46];
    std::memcpy(e, addr, 6);
    std::memcpy(e + 6, name, std::strlen(name));
  }
  return d;
}

// SYSCONF as written by the system menu, with the settings the port uses (docs/BOOT_RCJP8P.md):
// English, 16:9, EuRGB60, progressive, stereo, sensor bar below the screen. The console's region
// is the disc's.
std::vector<uint8_t> make_sysconf() {
  enum T { BIG = 1, SMALL = 2, BYTE = 3, SHORT = 4, LONG = 5, LONGLONG = 6, BOOL = 7 };
  struct Item {
    const char* name;
    int type;
    std::vector<uint8_t> data;
  };
  auto be = [](uint64_t v, int n) {
    std::vector<uint8_t> d(n);
    for (int i = 0; i < n; ++i) d[i] = uint8_t(v >> (8 * (n - 1 - i)));
    return d;
  };
  std::vector<uint8_t> nik(0x16, 0);
  const char* name = "Conduit";
  for (int i = 0; name[i]; ++i) nik[2 * i + 1] = uint8_t(name[i]);
  nik[0x14] = 0;
  nik[0x15] = uint8_t(std::strlen(name));
  std::vector<Item> items = {
      {"IPL.LNG", BYTE, {1}},        // 1 = English (WiiBrew conf.c order)
      {"IPL.AR", BYTE, {1}},         // 16:9
      {"IPL.E60", BYTE, {1}},        // 60 Hz (EuRGB60)
      {"IPL.PGS", BYTE, {1}},        // progressive scan on
      {"IPL.SND", BYTE, {1}},        // stereo
      {"IPL.CB", LONG, be(0, 4)},
      {"IPL.SADR", BIG, std::vector<uint8_t>(0x1007, 0)},
      {"IPL.IDL", SMALL, {0, 0, 0}},
      {"IPL.EULA", BOOL, {1}},
      {"IPL.FRC", LONG, be(0, 4)},
      {"IPL.CD", BOOL, {1}},
      {"IPL.CD2", BOOL, {1}},
      {"IPL.UPT", BYTE, {0}},
      {"IPL.INC", LONG, be(0, 4)},
      {"IPL.SSV", BYTE, {0}},
      {"IPL.NIK", SMALL, nik},
      {"IPL.PC", SMALL, std::vector<uint8_t>(0x4A, 0)},
      {"IPL.DH", BYTE, {0}},
      {"IPL.ARN", BYTE, {0}},
      {"BT.BAR", BYTE, {0}},         // sensor bar below the screen
      {"BT.SENS", LONG, be(3, 4)},
      {"BT.MOT", BYTE, {1}},
      {"BT.SPKV", BYTE, {0x58}},
      {"BT.DINF", BIG, bt_dinf()},
      {"BT.CDIF", BIG, std::vector<uint8_t>(0x204, 0)},
      {"NET.CTPC", LONG, be(0, 4)},
      {"NET.WCFG", LONG, be(0, 4)},  // WiiConnect24 off
      {"NET.WCPC", BOOL, {0}},
      {"DEV.BTM", BYTE, {0}},        // production boot mode
      {"DEV.VIM", BYTE, {uint8_t(disc().usa() ? 0 : 1)}},  // NTSC / PAL
      {"DEV.CTC", BYTE, {uint8_t(disc().usa() ? 1 : 2)}},  // region code USA / EUR (WiiBrew: JPN 0 ... CHN 11)
      {"DEV.DSM", BYTE, {0}},
      {"WWW.RST", BYTE, {0}},
  };
  std::vector<uint8_t> f(0x4000, 0);
  std::memcpy(f.data(), "SCv0", 4);
  uint32_t n = uint32_t(items.size());
  f[4] = uint8_t(n >> 8);
  f[5] = uint8_t(n);
  uint32_t pos = 6 + 2 * (n + 1);
  for (uint32_t i = 0; i < n; ++i) {
    auto& it = items[i];
    f[6 + 2 * i] = uint8_t(pos >> 8);
    f[7 + 2 * i] = uint8_t(pos);
    uint32_t nl = uint32_t(std::strlen(it.name));
    f[pos++] = uint8_t((it.type << 5) | (nl - 1));
    std::memcpy(&f[pos], it.name, nl);
    pos += nl;
    // Array lengths are stored as length - 1 (WiiBrew "SYSCONF").
    if (it.type == BIG) {
      uint32_t l = uint32_t(it.data.size()) - 1;
      f[pos++] = uint8_t(l >> 8);
      f[pos++] = uint8_t(l);
    } else if (it.type == SMALL) {
      f[pos++] = uint8_t(it.data.size() - 1);
    }
    std::memcpy(&f[pos], it.data.data(), it.data.size());
    pos += uint32_t(it.data.size());
  }
  f[6 + 2 * n] = uint8_t(pos >> 8);  // end-of-entries offset
  f[7 + 2 * n] = uint8_t(pos);
  std::memcpy(&f[0x3FFC], "SCed", 4);
  return f;
}

void ensure_system_files(bool region_changed) {
  fs::path sc = nand_path("/shared2/sys/SYSCONF");
  if (region_changed || !fs::exists(sc)) {
    fs::create_directories(sc.parent_path());
    auto data = make_sysconf();
    FILE* f = _wfopen(sc.c_str(), L"wb");
    if (f) {
      std::fwrite(data.data(), 1, data.size(), f);
      std::fclose(f);
      log_write(LogLevel::Info, "NAND: wrote %s", sc.string().c_str());
    }
  }
}

int g_writers = 0;  // guest thread
std::chrono::steady_clock::time_point g_last_write{};

class NandFile : public Handle {
 public:
  FILE* f = nullptr;
  bool writer = false;  // counted in g_writers
  ~NandFile() override { shut(); }
  int32_t close(CPU&) override {
    shut();
    return kOk;
  }
  void shut() {
    if (f) std::fclose(f);
    f = nullptr;
    if (writer) {
      --g_writers;
      g_last_write = std::chrono::steady_clock::now();
      writer = false;
    }
  }
  int32_t read(CPU& c, uint32_t buf, uint32_t len) override {
    std::vector<uint8_t> b(len);
    size_t n = std::fread(b.data(), 1, len, f);
    wbytes(c, buf, b.data(), uint32_t(n));
    return int32_t(n);
  }
  int32_t write(CPU& c, uint32_t buf, uint32_t len) override {
    std::vector<uint8_t> b(len);
    rbytes(c, buf, b.data(), len);
    return int32_t(std::fwrite(b.data(), 1, len, f));
  }
  int32_t seek(CPU&, int32_t off, int32_t whence) override {
    if (_fseeki64(f, off, whence == 0 ? SEEK_SET : whence == 1 ? SEEK_CUR : SEEK_END)) return kFsEInval;
    return int32_t(_ftelli64(f));
  }
  int32_t ioctl(CPU& c, uint32_t cmd, uint32_t, uint32_t, uint32_t out, uint32_t) override {
    if (cmd == 0x0B) {  // GetFileStats: size, position
      int64_t pos = _ftelli64(f);
      _fseeki64(f, 0, SEEK_END);
      int64_t size = _ftelli64(f);
      _fseeki64(f, pos, SEEK_SET);
      wr32(c, out, uint32_t(size));
      wr32(c, out + 4, uint32_t(pos));
      return kOk;
    }
    return Handle::ioctl(c, cmd, 0, 0, out, 0);
  }
};

class FsDevice : public Handle {
 public:
  int32_t ioctl(CPU& c, uint32_t cmd, uint32_t in, uint32_t in_len, uint32_t out, uint32_t out_len) override {
    switch (cmd) {
      case 0x02: {  // GetStats: cluster size, free, used, bad, reserved, free inodes, used inodes
        const uint32_t v[7] = {0x4000, 0x5000, 0x1000, 0, 0, 0x1000, 0x400};
        for (uint32_t i = 0; i < 7 && 4 * i < out_len; ++i) wr32(c, out + 4 * i, v[i]);
        return kOk;
      }
      case 0x03: case 0x09: {  // CreateDir / CreateFile: owner, group, path[64], perms, attr
        std::string p = guest_str(c, in + 6);
        fs::path hp = nand_path(p);
        if (fs::exists(hp)) return kFsEExist;
        fs::create_directories(cmd == 0x03 ? hp : hp.parent_path());
        if (cmd == 0x09) {
          FILE* f = _wfopen(hp.c_str(), L"wb");
          if (f) std::fclose(f);
        }
        log_write(LogLevel::Info, "FS %s %s", cmd == 0x03 ? "CreateDir" : "CreateFile", p.c_str());
        return kOk;
      }
      case 0x05: return kOk;  // SetAttr: permissions are not modelled
      case 0x06: {            // GetAttr: in path[64]; out owner, group, path, perms, attr
        std::string p = guest_str(c, in);
        if (!fs::exists(nand_path(p))) return kFsENoEnt;
        for (uint32_t i = 0; i < out_len; ++i) wr8(c, out + i, 0);
        wr32(c, out, 0x1000);  // owner (arbitrary user id)
        wr16(c, out + 4, 0x3031);
        for (uint32_t i = 0; i < p.size() && i < 63; ++i) wr8(c, out + 6 + i, uint8_t(p[i]));
        wr8(c, out + 0x46, 3);  // owner rw
        wr8(c, out + 0x47, 3);
        wr8(c, out + 0x48, 3);
        return kOk;
      }
      case 0x07: {  // Delete
        std::string p = guest_str(c, in);
        std::error_code ec;
        if (!fs::exists(nand_path(p))) return kFsENoEnt;
        fs::remove_all(nand_path(p), ec);
        log_write(LogLevel::Info, "FS Delete %s", p.c_str());
        return kOk;
      }
      case 0x08: {  // Rename: old[64], new[64]
        std::string a = guest_str(c, in), b = guest_str(c, in + 64);
        std::error_code ec;
        if (!fs::exists(nand_path(a))) return kFsENoEnt;
        fs::create_directories(nand_path(b).parent_path());
        fs::remove_all(nand_path(b), ec);
        fs::rename(nand_path(a), nand_path(b), ec);
        log_write(LogLevel::Info, "FS Rename %s -> %s", a.c_str(), b.c_str());
        return ec ? kFsEInval : kOk;
      }
      default: return Handle::ioctl(c, cmd, in, in_len, out, out_len);
    }
  }
  int32_t ioctlv(CPU& c, uint32_t cmd, const std::vector<Vec>& in, const std::vector<Vec>& io) override {
    std::string p = in.empty() ? "" : guest_str(c, in[0].addr);
    fs::path hp = nand_path(p);
    if (cmd == 0x04) {  // ReadDir: 1 in / 1 out -> count; 2 in / 2 out -> names + count
      if (!fs::is_directory(hp)) return kFsENoEnt;
      std::vector<std::string> names;
      for (auto& e : fs::directory_iterator(hp)) names.push_back(e.path().filename().string());
      if (in.size() >= 2 && io.size() >= 2) {
        uint32_t max = rd32(c, in[1].addr), at = io[0].addr, n = 0;
        for (auto& nm : names) {
          if (n >= max) break;
          for (char ch : nm) wr8(c, at++, uint8_t(ch));
          wr8(c, at++, 0);
          ++n;
        }
        wr32(c, io[1].addr, n);
      } else if (!io.empty()) {
        wr32(c, io[0].addr, uint32_t(names.size()));
      }
      return kOk;
    }
    if (cmd == 0x0C) {  // GetUsage: clusters, inodes
      if (!fs::exists(hp)) return kFsENoEnt;
      uint64_t bytes = 0, inodes = 0;
      for (auto& e : fs::recursive_directory_iterator(hp)) {
        ++inodes;
        if (e.is_regular_file()) bytes += e.file_size();
      }
      if (io.size() >= 2) {
        wr32(c, io[0].addr, uint32_t((bytes + 0x3FFF) / 0x4000));
        wr32(c, io[1].addr, uint32_t(inodes + 1));
      }
      return kOk;
    }
    return Handle::ioctlv(c, cmd, in, io);
  }
};

// ---- /dev/es (WiiBrew "/dev/es") ------------------------------------------------------------
// 00010000-<first four letters of the disc's game ID>: RCJP = 52434A50 (as in the partition TMD,
// docs/DISCOVERY), RCJE = 52434A45. Each region so has its own save folder.
uint64_t title_id() {
  const auto& h = disc().header();
  return 0x0001000000000000ull | (uint32_t(h[0]) << 24) | (uint32_t(h[1]) << 16) | (uint32_t(h[2]) << 8) | h[3];
}

std::vector<uint8_t> slurp_file(const fs::path& p) {
  std::vector<uint8_t> b;
  FILE* f = _wfopen(p.c_str(), L"rb");
  if (!f) return b;
  std::fseek(f, 0, SEEK_END);
  b.resize(size_t(std::ftell(f)));
  std::fseek(f, 0, SEEK_SET);
  b.resize(std::fread(b.data(), 1, b.size(), f));
  std::fclose(f);
  return b;
}

class Es : public Handle {
  std::vector<uint8_t> ticket_ = slurp_file(fs::path(disc_root()) / "ticket.bin");
  // tikview (0xD8): u32 view version, then ticket bytes 0x1D0-0x2A4 (ticket id, device type,
  // title id, access mask, content index mask, limits).
  void write_tikview(CPU& c, uint32_t dst) {
    wr32(c, dst, 0);
    if (ticket_.size() >= 0x2A4) wbytes(c, dst + 4, ticket_.data() + 0x1D0, 0xD4);
  }

 public:
  int32_t ioctlv(CPU& c, uint32_t cmd, const std::vector<Vec>& in, const std::vector<Vec>& io) override {
    auto in64 = [&](size_t i) { return (uint64_t(rd32(c, in[i].addr)) << 32) | rd32(c, in[i].addr + 4); };
    switch (cmd) {
      case 0x20:  // GetTitleId
        wr32(c, io[0].addr, uint32_t(title_id() >> 32));
        wr32(c, io[0].addr + 4, uint32_t(title_id()));
        return kOk;
      case 0x1D: {  // GetDataDir(title id) -> "/title/%08x/%08x/data"
        uint64_t t = in64(0);
        char path[64];
        std::snprintf(path, sizeof path, "/title/%08x/%08x/data", uint32_t(t >> 32), uint32_t(t));
        fs::create_directories(nand_path(path));
        for (uint32_t i = 0; i <= std::strlen(path) && i < io[0].len; ++i) wr8(c, io[0].addr + i, uint8_t(path[i]));
        return kOk;
      }
      case 0x12:  // GetNumTicketViews(title id)
        wr32(c, io[0].addr, in64(0) == title_id() ? 1 : 0);
        return kOk;
      case 0x13:  // GetTicketViews(title id, count)
        if (in64(0) == title_id() && rd32(c, in[1].addr) >= 1) write_tikview(c, io[0].addr);
        return kOk;
      case 0x1B:  // DiGetTicketView(ticket or empty): the disc's ticket
        write_tikview(c, io[0].addr);
        return kOk;
      case 0x39:  // GetDiTmdSize
        wr32(c, io[0].addr, uint32_t(disc().tmd().size()));
        return kOk;
      case 0x3A:  // GetDiTmd
        wbytes(c, io[0].addr, disc().tmd().data(), std::min<uint32_t>(io[0].len, uint32_t(disc().tmd().size())));
        return kOk;
      case 0x07:  // GetDeviceID: any stable value (no console identity is used or needed)
        wr32(c, io[0].addr, 0x0403AC68);
        return kOk;
      case 0x16:  // GetConsumption: no limits
        if (io.size() >= 2) wr32(c, io[1].addr, 0);
        return kOk;
      default: return Handle::ioctlv(c, cmd, in, io);
    }
  }
};

// setting.txt (WiiBrew "/title/00000001/00000002/data/setting.txt"): KEY=value lines, 0x100
// bytes, XOR with a key starting at 0x73B5DBFA rotated left by one bit per byte. The file follows the
// disc's region; returns true when a file of the other region was replaced (one user folder used
// with both discs).
bool write_setting_txt() {
  fs::path p = nand_path("/title/00000001/00000002/data/setting.txt");
  const char* text = disc().usa() ?
      "AREA=USA\r\n"
      "MODEL=RVL-001(USA)\r\n"
      "DVD=0\r\n"
      "MPCH=0x7FFE\r\n"
      "CODE=LU\r\n"
      "SERNO=000000000\r\n"
      "VIDEO=NTSC\r\n"
      "GAME=US\r\n" :
      "AREA=EUR\r\n"
      "MODEL=RVL-001(EUR)\r\n"
      "DVD=0\r\n"
      "MPCH=0x7FFE\r\n"
      "CODE=LEH\r\n"
      "SERNO=000000000\r\n"
      "VIDEO=PAL\r\n"
      "GAME=EU\r\n";
  std::vector<uint8_t> b(0x100, 0);
  std::memcpy(b.data(), text, std::strlen(text));
  uint32_t key = 0x73B5DBFA;
  for (auto& ch : b) {
    ch ^= uint8_t(key);
    key = (key << 1) | (key >> 31);
  }
  const bool existed = fs::exists(p);
  if (existed && slurp_file(p) == b) return false;
  fs::create_directories(p.parent_path());
  FILE* f = _wfopen(p.c_str(), L"wb");
  if (f) {
    std::fwrite(b.data(), 1, b.size(), f);
    std::fclose(f);
    log_write(LogLevel::Info, "NAND: wrote %s", p.string().c_str());
  }
  return existed;
}

std::unique_ptr<Handle> open_nand_file(CPU&, const std::string& path, uint32_t mode, int32_t* err) {
  fs::path hp = nand_path(path);
  if (!fs::is_regular_file(hp)) {
    *err = kFsENoEnt;
    return nullptr;
  }
  auto h = std::make_unique<NandFile>();
  // mode: 1 read, 2 write, 3 read/write (WiiBrew ISFS open modes)
  h->f = _wfopen(hp.c_str(), mode & 2 ? L"r+b" : L"rb");
  if (!h->f) {
    *err = kFsEAccess;
    return nullptr;
  }
  h->writer = (mode & 2) != 0;
  g_writers += h->writer;
  return h;
}
}  // namespace

bool nand_writing() {
  return g_writers > 0 || std::chrono::steady_clock::now() - g_last_write < std::chrono::milliseconds(500);
}

void register_bluetooth();  // ios/bluetooth.cpp

void register_builtin_devices() {
  register_bluetooth();
  std::string err;
  if (!disc().open(disc_root(), &err)) fatal("disc: %s", err.c_str());
  log_write(LogLevel::Info, "disc: game %.6s, %s", reinterpret_cast<const char*>(disc().header().data()),
            disc().usa() ? "USA (NTSC)" : "Europe (PAL)");
  ensure_system_files(write_setting_txt());
  register_device({"/dev/stm/immediate", true, [](CPU&, const std::string&, uint32_t, int32_t*) -> std::unique_ptr<Handle> {
                     return std::make_unique<StmImmediate>();
                   }});
  register_device({"/dev/stm/eventhook", true, [](CPU&, const std::string&, uint32_t, int32_t*) -> std::unique_ptr<Handle> {
                     return std::make_unique<StmEventHook>();
                   }});
  register_device({"/dev/di", true, [](CPU&, const std::string&, uint32_t, int32_t*) -> std::unique_ptr<Handle> {
                     return std::make_unique<Di>();
                   }});
  register_device({"/dev/es", true, [](CPU&, const std::string&, uint32_t, int32_t*) -> std::unique_ptr<Handle> {
                     return std::make_unique<Es>();
                   }});
  register_device({"/dev/fs", true, [](CPU&, const std::string&, uint32_t, int32_t*) -> std::unique_ptr<Handle> {
                     return std::make_unique<FsDevice>();
                   }});
  // NAND files: any path outside /dev.
  register_device({"/shared2/", false, &open_nand_file});
  register_device({"/title/", false, &open_nand_file});
  register_device({"/tmp/", false, &open_nand_file});
  register_device({"/meta/", false, &open_nand_file});
}

}  // namespace wrc::ios
