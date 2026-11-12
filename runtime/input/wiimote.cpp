#include "input/wiimote.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "core/log.h"
#include "input/input.h"
#include "cpu/guest.h"
#include "os/title_symbols.h"

namespace wrc::input {

RemoteState& remote_state() {
  static RemoteState s;
  return s;
}

namespace {
// Accelerometer calibration as written into the remote's EEPROM / the extension registers:
// zero-g 0x80 (10-bit 0x200) and +1 g 0x9A per axis (8-bit upper bits). A block's last byte is
// its checksum: sum of the preceding bytes + 0x55 (WiiBrew "Wiimote", EEPROM layout).
void put_accel_calib(uint8_t* p) {
  const uint8_t zero = 0x80, one = 0x9A;
  p[0] = zero; p[1] = zero; p[2] = zero; p[3] = 0;
  p[4] = one; p[5] = one; p[6] = one; p[7] = 0;
  p[8] = 0;  // motor / volume
  uint8_t sum = 0;
  for (int i = 0; i < 9; ++i) sum += p[i];
  p[9] = uint8_t(sum + 0x55);
}
}  // namespace

Wiimote::Wiimote(std::function<void(const std::vector<uint8_t>&)> send) : send_(std::move(send)) {
  // EEPROM 0x00-0x15: IR calibration (two copies, last byte checksum); 0x16-0x1F accelerometer
  // calibration (two copies at 0x16 and 0x20).
  for (int copy = 0; copy < 2; ++copy) {
    uint8_t* p = &eeprom_[copy * 11];
    const uint8_t ir[10] = {0x64, 0x64, 0x64, 0x64, 0x64, 0x64, 0x64, 0x64, 0x64, 0x64};
    std::memcpy(p, ir, 10);
    uint8_t sum = 0;
    for (int i = 0; i < 10; ++i) sum += p[i];
    p[10] = uint8_t(sum + 0x55);
  }
  put_accel_calib(&eeprom_[0x16]);
  put_accel_calib(&eeprom_[0x20]);
  // Nunchuk registers: calibration 0x20-0x2F (accel zero / 1 g, stick max / min / center,
  // two checksum bytes), identifier at 0xFA (unencrypted: 00 00 A4 20 00 00).
  uint8_t* n = &ext_regs_[0x20];
  const uint8_t nc[14] = {0x80, 0x80, 0x80, 0, 0xB3, 0xB3, 0xB3, 0, 0xE0, 0x20, 0x80, 0xE0, 0x20, 0x80};
  std::memcpy(n, nc, 14);
  uint8_t s = 0;
  for (int i = 0; i < 14; ++i) s += n[i];
  n[14] = uint8_t(s + 0x55);  // checksum bytes: layout per common practice, to verify on the
  n[15] = uint8_t(s + 0xAA);  // game's calibration reads (logged)
  const uint8_t id[6] = {0x00, 0x00, 0xA4, 0x20, 0x00, 0x00};
  std::memcpy(&ext_regs_[0xFA], id, 6);
}

void Wiimote::send_report(std::vector<uint8_t> r) {
  r.insert(r.begin(), 0xA1);
  send_(r);
}

std::vector<uint8_t> Wiimote::core_buttons() const {
  uint16_t b = remote_state().buttons;
  return {uint8_t(b >> 8), uint8_t(b)};
}

std::vector<uint8_t> Wiimote::accel_bytes() const {
  const auto& a = remote_state().accel;
  return {uint8_t(a[0] >> 2), uint8_t(a[1] >> 2), uint8_t(a[2] >> 2)};
}

// Two sensor-bar dots around the pointed position (camera image is 1024 x 768 and mirrored).
std::vector<uint8_t> Wiimote::ir_bytes(int n) const {
  std::vector<uint8_t> out(n, 0xFF);
  const auto& st = remote_state();
  if (!ir_on_ || !st.pointer_valid) return out;
  int cx = int((1.0f - st.pointer_x) * 1023.0f), cy = int(st.pointer_y * 767.0f);
  int dots[2][2] = {{cx - 100, cy}, {cx + 100, cy}};
  auto seen = [&](int i) { return dots[i][0] >= 0 && dots[i][0] <= 1023 && dots[i][1] >= 0 && dots[i][1] <= 767; };
  if (n == 10) {  // basic: two objects per 5 bytes; an object the camera does not see is all ones
    int x1 = dots[0][0], y1 = dots[0][1], x2 = dots[1][0], y2 = dots[1][1];
    if (!seen(0)) x1 = y1 = 0x3FF;
    if (!seen(1)) x2 = y2 = 0x3FF;
    out[0] = uint8_t(x1);
    out[1] = uint8_t(y1);
    out[2] = uint8_t(((y1 >> 8) & 3) << 6 | ((x1 >> 8) & 3) << 4 | ((y2 >> 8) & 3) << 2 | ((x2 >> 8) & 3));
    out[3] = uint8_t(x2);
    out[4] = uint8_t(y2);
  } else if (n == 12) {  // extended: 3 bytes per object
    for (int i = 0; i < 2; ++i) {
      if (!seen(i)) continue;  // stays 0xFF
      int x = dots[i][0], y = dots[i][1];
      out[3 * i + 0] = uint8_t(x);
      out[3 * i + 1] = uint8_t(y);
      out[3 * i + 2] = uint8_t(((y >> 8) & 3) << 6 | ((x >> 8) & 3) << 4 | 3);  // size 3
    }
  }
  return out;
}

// Extension encryption (WiiBrew "Wiimote/Extension Controllers"): after 0xAA -> 0xA400F0 and a
// 16-byte key at 0xA40040, the extension sends (x - table2[a % 8]) ^ table1[a % 8] and the host
// decrypts with (y ^ table1) + table2, the tables derived from the key on both sides. Both sides
// run in this process: the virtual extension takes the tables WPAD derived (its channel control
// block, title symbols WPADExt*Table; decrypt routine WPADDecryptExtension, verified by its
// first bytes) instead of re-deriving them. 0x55 -> 0xA400F0 switches encryption off.
bool Wiimote::crypt(uint8_t* p, size_t n, uint32_t off) {
  static int verified = -1;
  if (verified < 0) {
    const uint8_t* code = host(sym::WPADDecryptExtension);
    uint64_t h = 0xCBF29CE484222325ull;
    for (int i = 0; i < 0x40; ++i) h = (h ^ code[i]) * 0x100000001B3ull;
    verified = h == 0xFE1F9DCE2528CF8Full;
    if (!verified)
      log_write(LogLevel::Error, "wiimote: WPAD decrypt routine at 0x%08X not as expected (hash %016llX): extension "
                "data stays unencrypted", sym::WPADDecryptExtension, (unsigned long long)h);
  }
  if (!verified) return false;
  const uint8_t* pb = host(sym::WPADChannelBlocks);  // channel 0
  uint32_t block = uint32_t(pb[0]) << 24 | pb[1] << 16 | pb[2] << 8 | pb[3];
  if (block < 0x80000000u || block >= 0x94000000u) return false;
  const uint8_t* add = host(block + sym::WPADExtAddTable);
  const uint8_t* xr = host(block + sym::WPADExtXorTable);
  for (size_t i = 0; i < n; ++i) {
    uint32_t k = (off + uint32_t(i)) & 7;
    p[i] = uint8_t((p[i] - add[k]) ^ xr[k]);
  }
  return true;
}

std::vector<uint8_t> Wiimote::ext_bytes(int n) {
  std::vector<uint8_t> out(n, 0);
  const auto& st = remote_state();
  if (!st.nunchuk) return std::vector<uint8_t>(n, 0xFF);
  uint8_t d[6];
  d[0] = st.stick_x;
  d[1] = st.stick_y;
  d[2] = uint8_t(st.nc_accel[0] >> 2);
  d[3] = uint8_t(st.nc_accel[1] >> 2);
  d[4] = uint8_t(st.nc_accel[2] >> 2);
  // byte 5: Z (bit 0) and C (bit 1), 0 = pressed; accel LSBs in bits 2-7.
  d[5] = uint8_t((st.z ? 0 : 1) | (st.c ? 0 : 2) | (st.nc_accel[0] & 3) << 2 | (st.nc_accel[1] & 3) << 4 |
                 (st.nc_accel[2] & 3) << 6);
  std::memcpy(&ext_regs_[0], d, 6);
  for (int i = 0; i < 6 && i < n; ++i) out[i] = d[i];
  if (ext_regs_[0xF0] == 0xAA) crypt(out.data(), std::min<size_t>(6, size_t(n)), 0);
  return out;
}

void Wiimote::status_report() {
  auto r = core_buttons();
  uint8_t flags = uint8_t((remote_state().nunchuk ? 0x02 : 0) | (speaker_on_ ? 0x04 : 0) | (ir_on_ ? 0x08 : 0) |
                          (leds_ & 0xF0));
  r.insert(r.begin(), 0x20);
  r.push_back(flags);
  r.push_back(0);
  r.push_back(0);
  r.push_back(0xC0);  // battery level
  send_report(r);
  ext_reported_ = true;
}

void Wiimote::ack(uint8_t report, uint8_t err) {
  auto r = core_buttons();
  r.insert(r.begin(), 0x22);
  r.push_back(report);
  r.push_back(err);
  send_report(r);
}

void Wiimote::read_memory(uint32_t space, uint32_t addr, uint16_t size) {
  // Reply in 16-byte chunks: 21 BB BB SE AA AA DD*16 (S = size - 1, E = error).
  while (size) {
    uint8_t n = uint8_t(std::min<uint16_t>(size, 16));
    std::vector<uint8_t> data(16, 0);
    uint8_t err = 0;
    if (space == 0) {  // EEPROM
      if (addr + n > eeprom_.size()) err = 8;
      else std::memcpy(data.data(), &eeprom_[addr], n);
    } else {
      uint32_t reg = addr & 0xFFFF00, off = addr & 0xFF;
      std::vector<uint8_t>* file = reg == 0xA40000 ? &ext_regs_ : reg == 0xB00000 ? &ir_regs_
                                 : reg == 0xA20000 ? &spk_regs_ : nullptr;
      if (reg == 0xA40000 && !remote_state().nunchuk) err = 7;
      else if (!file || off + n > file->size()) err = 8;  // e.g. 0xA6xxxx: no MotionPlus
      else {
        std::memcpy(data.data(), &(*file)[off], n);
        if (reg == 0xA40000 && ext_regs_[0xF0] == 0xAA) crypt(data.data(), n, off);
      }
    }
    log_write(LogLevel::Trace, "wiimote read %s 0x%06X +%u -> err %u", space ? "reg" : "eeprom", addr, n, err);
    auto r = core_buttons();
    r.insert(r.begin(), 0x21);
    r.push_back(uint8_t(((n - 1) << 4) | err));
    r.push_back(uint8_t(addr >> 8));
    r.push_back(uint8_t(addr));
    r.insert(r.end(), data.begin(), data.end());
    send_report(r);
    if (err) return;
    addr += n;
    size -= n;
  }
}

void Wiimote::write_memory(uint32_t space, uint32_t addr, const uint8_t* d, uint8_t size) {
  uint8_t err = 0;
  if (space == 0) {
    if (addr + size > eeprom_.size()) err = 8;
    else std::memcpy(&eeprom_[addr], d, size);
  } else {
    uint32_t reg = addr & 0xFFFF00, off = addr & 0xFF;
    std::vector<uint8_t>* file = reg == 0xA40000 ? &ext_regs_ : reg == 0xB00000 ? &ir_regs_
                               : reg == 0xA20000 ? &spk_regs_ : nullptr;
    if (reg == 0xA40000 && !remote_state().nunchuk) err = 7;
    else if (!file || off + size > file->size()) err = 8;
    else std::memcpy(&(*file)[off], d, size);
    if (reg == 0xA40000) log_write(LogLevel::Info, "wiimote: extension register 0x%02X <- %u bytes (first 0x%02X)", off, size, d[0]);
  }
  ack(0x16, err);
}

void Wiimote::output_report(const uint8_t* d, size_t len) {
  if (len < 1) return;
  uint8_t id = d[0];
  const uint8_t* p = d + 1;
  if (len >= 2) rumble_ = p[0] & 1;
  // Byte 1 bit 1 asks for an acknowledgement (report 0x22) on the plain output reports; WPAD sets
  // it on 0x12 and disconnects after ~4 s without it (boot bt10). 0x15 / 0x17 answer with their
  // own reports, 0x16 always acks. (WiiBrew "Wiimote": output reports.)
  bool want_ack = len >= 2 && (p[0] & 2);
  switch (id) {
    case 0x10: break;  // rumble
    case 0x11: leds_ = p[0] & 0xF0; break;
    case 0x12:
      continuous_ = p[0] & 4;
      mode_ = p[1];
      last_report_.clear();
      log_write(LogLevel::Info, "wiimote: reporting mode 0x%02X%s", mode_, continuous_ ? " (continuous)" : "");
      break;
    case 0x13: case 0x1A: ir_on_ = p[0] & 4; break;
    case 0x14: speaker_on_ = p[0] & 4; break;
    case 0x19: break;  // speaker mute
    case 0x18: break;  // speaker data: speaker sounds are not routed yet
    case 0x15: status_report(); return;
    case 0x16: {
      uint32_t space = (p[0] & 0x0C) ? 1 : 0, addr = (uint32_t(p[1]) << 16) | (p[2] << 8) | p[3];
      write_memory(space, addr, p + 5, std::min<uint8_t>(p[4], 16));
      return;
    }
    case 0x17: {
      uint32_t space = (p[0] & 0x0C) ? 1 : 0, addr = (uint32_t(p[1]) << 16) | (p[2] << 8) | p[3];
      read_memory(space, addr, uint16_t((p[4] << 8) | p[5]));
      return;
    }
    default:
      log_once(0x4D0000ull | id, LogLevel::Warn, "wiimote: output report 0x%02X (%zu bytes) not handled", id, len);
      return;
  }
  if (want_ack && id != 0x18) ack(id, 0);
}

void Wiimote::tick() {
  input_poll(remote_state());
  static uint64_t ticks = 0;
  static const bool trace = [] {
    const char* e = std::getenv("WRC_BT_TRACE");
    return e && *e == '1';
  }();
  if (trace && ++ticks % 500 == 0) {  // every 5 s: what WPAD made of us (channel 0 control block)
    const uint8_t* pb = host(sym::WPADChannelBlocks);
    uint32_t b = uint32_t(pb[0]) << 24 | pb[1] << 16 | pb[2] << 8 | pb[3];
    if (b >= 0x80000000u && b < 0x94000000u) {
      const uint8_t* q = host(b);
      log_write(LogLevel::Info, "wiimote: WPAD ch0 dev type %u, ext state %u, tables add %02X%02X.. xor %02X%02X..",
                uint32_t(q[0x8F4]) << 24 | q[0x8F5] << 16 | q[0x8F6] << 8 | q[0x8F7], q[0x9DD], q[0x974], q[0x975],
                q[0x97C], q[0x97D]);
    }
  }
  std::vector<uint8_t> r = {mode_};
  auto b = core_buttons();
  r.insert(r.end(), b.begin(), b.end());
  auto add = [&](std::vector<uint8_t> v) { r.insert(r.end(), v.begin(), v.end()); };
  switch (mode_) {
    case 0x30: break;
    case 0x31: add(accel_bytes()); break;
    case 0x32: add(ext_bytes(8)); break;
    case 0x33: add(accel_bytes()); add(ir_bytes(12)); break;
    case 0x34: add(ext_bytes(19)); break;
    case 0x35: add(accel_bytes()); add(ext_bytes(16)); break;
    case 0x36: add(ir_bytes(10)); add(ext_bytes(9)); break;
    case 0x37: add(accel_bytes()); add(ir_bytes(10)); add(ext_bytes(6)); break;
    default:
      log_once(0x4D5000ull | mode_, LogLevel::Warn, "wiimote: data reporting mode 0x%02X not produced", mode_);
      return;
  }
  if (!continuous_ && r == last_report_) return;  // non-continuous: only on change
  last_report_ = r;
  send_report(r);
}

}  // namespace wrc::input
