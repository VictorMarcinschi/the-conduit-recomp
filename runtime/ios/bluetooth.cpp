// Emulated Bluetooth adapter at /dev/usb/oh1/57e/305 (design decision: option A, CLAUDE.md).
// USB transport (WiiBrew "/dev/usb/oh1"): ioctlv 0 control (HCI commands), 1 bulk (ACL, EP 0x02
// out / 0x82 in), 2 interrupt (HCI events, EP 0x81). HCI and L2CAP per the Bluetooth Core
// Specification 2.0 (standard opcodes, events, signalling). The guest's own Broadcom stack
// (BTA / BTE / WUD / WPAD) drives it; everything it sends is logged.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <deque>
#include <map>
#include <memory>
#include <vector>

#include "core/log.h"
#include "hw/timebase.h"
#include "input/input.h"
#include "input/wiimote.h"
#include "ios/ios.h"
#include "os/interrupts.h"
#include "os/title_symbols.h"

namespace wrc::ios {
namespace {
using Bytes = std::vector<uint8_t>;

// Addresses on the wire are little-endian (LSB first).
const uint8_t kHostAddr[6] = {0x66, 0x55, 0x44, 0x33, 0x22, 0x11};
const uint8_t kRemoteAddr[6] = {0x4A, 0x43, 0x52, 0x32, 0x1F, 0x00};  // 00:1F:32:52:43:4A
// Link key of the virtual remote's pairing (any value: both ends are ours).
const uint8_t kLinkKey[16] = {0x57, 0x52, 0x43, 0x2D, 0x76, 0x69, 0x72, 0x74,
                              0x75, 0x61, 0x6C, 0x2D, 0x52, 0x56, 0x4C, 0x01};
constexpr uint16_t kHandle = 0x0001;
constexpr uint16_t kAclMtu = 339;  // Read Buffer Size: ACL data packet length (typical Broadcom)
constexpr uint16_t kAclCount = 10;

void put16(Bytes& b, uint16_t v) { b.push_back(uint8_t(v)); b.push_back(uint8_t(v >> 8)); }

// WRC_BT_TRACE=1: every HCI event and ACL frame in hex.
bool trace_on() {
  static bool on = [] {
    char* v = nullptr;
    size_t n = 0;
    bool r = _dupenv_s(&v, &n, "WRC_BT_TRACE") == 0 && v && v[0] == '1';
    free(v);
    return r;
  }();
  return on;
}
void trace(const char* what, const uint8_t* p, size_t n) {
  if (!trace_on()) return;
  std::string h;
  char b[4];
  for (size_t i = 0; i < n && i < 48; ++i) {
    std::snprintf(b, sizeof b, "%02X ", p[i]);
    h += b;
  }
  log_write(LogLevel::Info, "BT %s (%zu): %s%s", what, n, h.c_str(), n > 48 ? "..." : "");
}

struct Pending {
  uint32_t phys, buf, len;
};

class Adapter {
 public:
  std::deque<Bytes> events, acl_in;
  std::deque<Pending> ev_wait, acl_wait;
  bool page_scan = false, connected = false, connecting = false;
  int connect_delay = 0;
  bool dropped = false;      // the host closed the link: the next button press pages it again
  bool button_was = false;
  int l2cap_delay = 0;  // ticks until the remote opens HID control after Connection Complete
  std::unique_ptr<input::Wiimote> remote;
  // L2CAP channels: local (remote-side) CID -> {PSM, peer CID}
  struct Chan {
    uint16_t psm, peer;
    bool cfg_in = false, cfg_out = false;
  };
  std::map<uint16_t, Chan> chans;
  uint16_t next_cid = 0x40;
  uint8_t next_ident = 1;
  Bytes acl_frag;

  // ---- HCI events ----
  void event(uint8_t code, const Bytes& params) {
    Bytes e = {code, uint8_t(params.size())};
    e.insert(e.end(), params.begin(), params.end());
    trace("event", e.data(), e.size());
    events.push_back(std::move(e));
  }
  void cmd_complete(uint16_t op, Bytes ret) {
    Bytes p = {1};
    put16(p, op);
    p.insert(p.end(), ret.begin(), ret.end());
    event(0x0E, p);
  }
  void cmd_status(uint16_t op, uint8_t status = 0) {
    Bytes p = {status, 1};
    put16(p, op);
    event(0x0F, p);
  }

  // ---- ACL / L2CAP to the host ----
  void l2cap_send(uint16_t cid, const Bytes& payload) {
    Bytes f;
    put16(f, uint16_t(payload.size()));
    put16(f, cid);
    f.insert(f.end(), payload.begin(), payload.end());
    Bytes a;
    put16(a, uint16_t(kHandle | (2 << 12)));  // PB = 2: first fragment of an L2CAP frame
    put16(a, uint16_t(f.size()));
    a.insert(a.end(), f.begin(), f.end());
    trace("acl->host", a.data(), a.size());
    acl_in.push_back(std::move(a));
  }
  void signal(uint8_t code, uint8_t ident, const Bytes& data) {
    Bytes s = {code, ident};
    put16(s, uint16_t(data.size()));
    s.insert(s.end(), data.begin(), data.end());
    l2cap_send(0x0001, s);
  }
  uint16_t find_by_psm(uint16_t psm) {
    for (auto& [cid, ch] : chans)
      if (ch.psm == psm) return cid;
    return 0;
  }
  void open_channel(uint16_t psm) {  // the remote connects a HID channel to the host
    uint16_t cid = next_cid++;
    chans[cid] = {psm, 0};
    Bytes d;
    put16(d, psm);
    put16(d, cid);
    signal(0x02, next_ident++, d);
    log_write(LogLevel::Info, "BT: remote opens L2CAP PSM 0x%02X (cid 0x%04X)", psm, cid);
  }
  void configure(uint16_t cid) {
    Bytes d;
    put16(d, chans[cid].peer);
    put16(d, 0);  // flags
    d.push_back(0x01);  // option MTU
    d.push_back(2);
    put16(d, 185);
    signal(0x04, next_ident++, d);
  }
  void hid_input(const Bytes& report) {
    uint16_t cid = find_by_psm(0x13);
    if (cid && chans[cid].cfg_in && chans[cid].cfg_out) l2cap_send(chans[cid].peer, report);
  }

  // ---- host -> remote ----
  void l2cap_frame(uint16_t cid, const uint8_t* p, size_t n) {
    if (cid == 0x0001) return l2cap_signal(p, n);
    auto it = chans.find(cid);
    if (it == chans.end()) {
      log_write(LogLevel::Warn, "BT: L2CAP data for unknown cid 0x%04X", cid);
      return;
    }
    if (it->second.psm == 0x13 || it->second.psm == 0x11) {
      if (n >= 1 && (p[0] == 0xA2 || p[0] == 0x52)) {  // HID DATA output / SET_REPORT output
        if (remote) remote->output_report(p + 1, n - 1);
        if (p[0] == 0x52) l2cap_send(it->second.peer, Bytes{0x00});  // handshake: successful
      } else {
        log_once(0xB71D0000ull | (n ? p[0] : 0), LogLevel::Warn, "BT: HID transaction 0x%02X on PSM 0x%02X not handled",
                 n ? p[0] : 0, it->second.psm);
      }
      return;
    }
    log_once(0xB75D0000ull | it->second.psm, LogLevel::Warn, "BT: data on PSM 0x%02X (%zu bytes) not handled (SDP?)",
             it->second.psm, n);
  }

  void l2cap_signal(const uint8_t* p, size_t n) {
    while (n >= 4) {
      uint8_t code = p[0], ident = p[1];
      uint16_t len = uint16_t(p[2] | (p[3] << 8));
      const uint8_t* d = p + 4;
      auto u16 = [&](int o) { return uint16_t(d[o] | (d[o + 1] << 8)); };
      switch (code) {
        case 0x02: {  // Connection Request (host opens a channel to the remote)
          uint16_t psm = u16(0), scid = u16(2), cid = next_cid++;
          chans[cid] = {psm, scid};
          Bytes r;
          put16(r, cid);
          put16(r, scid);
          put16(r, 0);  // result: success
          put16(r, 0);
          signal(0x03, ident, r);
          log_write(LogLevel::Info, "BT: host opens L2CAP PSM 0x%02X -> cid 0x%04X", psm, cid);
          configure(cid);
          break;
        }
        case 0x03: {  // Connection Response to the remote's request
          uint16_t dcid = u16(0), scid = u16(2), result = u16(4);
          if (chans.count(scid) && result == 0) {
            chans[scid].peer = dcid;
            configure(scid);
          } else if (result != 1) {
            log_write(LogLevel::Warn, "BT: L2CAP connection refused (cid 0x%04X result %u)", scid, result);
          }
          break;
        }
        case 0x04: {  // Configure Request from the host
          uint16_t dcid = u16(0);
          Bytes r;
          put16(r, chans.count(dcid) ? chans[dcid].peer : 0);
          put16(r, 0);
          put16(r, 0);  // success
          signal(0x05, ident, r);
          if (chans.count(dcid)) chans[dcid].cfg_in = true;
          channel_ready(dcid);
          break;
        }
        case 0x05: {  // Configure Response
          uint16_t scid = u16(0);
          if (chans.count(scid)) chans[scid].cfg_out = true;
          channel_ready(scid);
          break;
        }
        case 0x06: {  // Disconnection Request
          uint16_t dcid = u16(0), scid = u16(2);
          Bytes r;
          put16(r, dcid);
          put16(r, scid);
          signal(0x07, ident, r);
          chans.erase(dcid);
          log_write(LogLevel::Info, "BT: host closed cid 0x%04X", dcid);
          break;
        }
        case 0x07: break;  // Disconnection Response
        case 0x0A: {       // Information Request: not supported
          Bytes r;
          put16(r, u16(0));
          put16(r, 1);
          signal(0x0B, ident, r);
          break;
        }
        default:
          log_write(LogLevel::Warn, "BT: L2CAP signal 0x%02X not handled", code);
      }
      p += 4 + len;
      n -= std::min<size_t>(n, 4 + len);
    }
  }

  void channel_ready(uint16_t cid) {
    auto& ch = chans[cid];
    if (!(ch.cfg_in && ch.cfg_out)) return;
    log_write(LogLevel::Info, "BT: L2CAP PSM 0x%02X configured", ch.psm);
    if (ch.psm == 0x11 && !find_by_psm(0x13)) open_channel(0x13);  // then the interrupt channel
  }

  void acl_out(const uint8_t* p, size_t n) {
    trace("acl<-host", p, n);
    if (n < 4) return;
    uint16_t hf = uint16_t(p[0] | (p[1] << 8)), len = uint16_t(p[2] | (p[3] << 8));
    uint8_t pb = (hf >> 12) & 3;
    if (pb != 1) acl_frag.clear();  // start of a new L2CAP frame
    acl_frag.insert(acl_frag.end(), p + 4, p + 4 + std::min<size_t>(len, n - 4));
    Bytes done;  // Number Of Completed Packets: one handle, one packet
    done.push_back(1);
    put16(done, kHandle);
    put16(done, 1);
    event(0x13, done);
    if (acl_frag.size() >= 4) {
      uint16_t flen = uint16_t(acl_frag[0] | (acl_frag[1] << 8)), cid = uint16_t(acl_frag[2] | (acl_frag[3] << 8));
      if (acl_frag.size() >= size_t(flen) + 4) {
        l2cap_frame(cid, acl_frag.data() + 4, flen);
        acl_frag.clear();
      }
    }
  }

  // WPAD disconnects a remote whose data has not changed for 5 minutes (it saves the batteries of a
  // real one): after a long pause the game took no input any more (live run visspec1, 2026-12-25). A
  // mouse and keyboard at rest send exactly the same report each time. 0 is WPAD's own "never".
  // WRC_REMOTE_SLEEP=<minutes> sets another time (dev: checks the reconnection).
  void no_auto_sleep() {
    const char* e = std::getenv("WRC_REMOTE_SLEEP");
    const uint8_t want = e ? uint8_t(std::atoi(e)) : 0;
    uint8_t* minutes = host(sym::WPADAutoSleepMinutes);
    if (*minutes == 5) {
      *minutes = want;
      log_write(LogLevel::Info, "BT: WPAD auto sleep time 5 -> %u minutes (0: never)", want);
    } else if (*minutes != want) {
      log_write(LogLevel::Warn, "BT: WPAD auto sleep time is %u, expected 5: left alone", *minutes);
    }
  }

  // ---- HCI commands ----
  void command(const uint8_t* p, size_t n) {
    trace("cmd", p, n);
    if (n < 3) return;
    uint16_t op = uint16_t(p[0] | (p[1] << 8));
    const uint8_t* a = p + 3;
    switch (op) {
      case 0x0C03:  // Reset
        connected = connecting = false;
        chans.clear();
        cmd_complete(op, {0});
        break;
      case 0x1009: {  // Read BD_ADDR
        Bytes r = {0};
        r.insert(r.end(), kHostAddr, kHostAddr + 6);
        cmd_complete(op, r);
        break;
      }
      case 0x1005: {  // Read Buffer Size
        Bytes r = {0};
        put16(r, kAclMtu);
        r.push_back(64);  // SCO length
        put16(r, kAclCount);
        put16(r, 0);
        cmd_complete(op, r);
        break;
      }
      case 0x1001:  // Read Local Version Information: HCI 2.0, manufacturer Broadcom (0x000F)
        cmd_complete(op, {0, 3, 0x00, 0x00, 3, 0x0F, 0x00, 0x00, 0x00});
        break;
      case 0x1003:  // Read Local Supported Features
        cmd_complete(op, {0, 0xFF, 0xFF, 0x8F, 0xFE, 0x9B, 0xF9, 0x00, 0x80});
        break;
      case 0x0C1A:  // Write Scan Enable
        page_scan = a[0] & 2;
        cmd_complete(op, {0});
        if (page_scan && !connected && !connecting) connect_delay = 20;  // remote pages us shortly
        break;
      case 0x0C0D: {  // Read Stored Link Key
        // The Wii's controller keeps the link keys of paired remotes; the host reads them at init
        // and refuses a remote's L2CAP request with "security block" (result 3) when it has none
        // (boot bt9). One Return Link Keys event (0x15) per key, then the completion.
        Bytes k = {1};
        k.insert(k.end(), kRemoteAddr, kRemoteAddr + 6);
        k.insert(k.end(), kLinkKey, kLinkKey + 16);
        event(0x15, k);
        Bytes r = {0};
        put16(r, 16);  // max keys
        put16(r, 1);   // keys read
        cmd_complete(op, r);
        break;
      }
      case 0x0413: {  // Set Connection Encryption -> Encryption Change (0x08)
        cmd_status(op);
        Bytes r = {0};
        put16(r, kHandle);
        r.push_back(a[2]);
        event(0x08, r);
        break;
      }
      case 0x0C14: {  // Read Local Name
        Bytes r = {0};
        const char* nm = "Wii";
        for (int i = 0; i < 248; ++i) r.push_back(i < 3 ? uint8_t(nm[i]) : 0);
        cmd_complete(op, r);
        break;
      }
      case 0x0409: {  // Accept Connection Request
        cmd_status(op);
        if (a[6] == 0) {  // role 0: the host becomes master -> Role Change before Connection Complete
          Bytes rc = {0};  // (Bluetooth core spec, HCI Accept_Connection_Request; Dolphin's emulated
          rc.insert(rc.end(), kRemoteAddr, kRemoteAddr + 6);  // adapter sends it too)
          rc.push_back(0);  // new role: master
          event(0x12, rc);
        }
        Bytes c = {0};
        put16(c, kHandle);
        c.insert(c.end(), kRemoteAddr, kRemoteAddr + 6);
        c.push_back(1);  // ACL
        c.push_back(0);  // no encryption
        event(0x03, c);  // Connection Complete
        connected = true;
        connecting = dropped = false;
        no_auto_sleep();
        log_write(LogLevel::Info, "BT: host accepted the Wii Remote: handle 0x%04X", kHandle);
        remote = std::make_unique<input::Wiimote>([this](const Bytes& r) { hid_input(r); });
        // A reconnecting remote opens HID control, then interrupt, right after the link is up:
        // BTE drops an ACL link that has no L2CAP channel (disconnect 0x13 a few ms after the
        // link setup, boot bt7). But not before the host has taken Connection Complete: events
        // (EP 0x81) and ACL (EP 0x82) arrive on separate requests and ACL for a handle the host
        // has not seen is dropped. pump() opens the channel once the event queue is empty.
        l2cap_delay = 1;
        break;
      }
      case 0x040F: {  // Change Connection Packet Type -> Connection Packet Type Changed (0x1D)
        cmd_status(op);
        Bytes r = {0};
        put16(r, kHandle);
        r.push_back(a[2]);
        r.push_back(a[3]);
        event(0x1D, r);
        break;
      }
      case 0x040A:  // Reject Connection Request
        cmd_status(op);
        connecting = false;
        log_write(LogLevel::Warn, "BT: host rejected the Wii Remote (reason 0x%02X)", a[6]);
        break;
      case 0x0406: {  // Disconnect
        cmd_status(op);
        Bytes d = {0};
        put16(d, kHandle);
        d.push_back(0x16);  // connection terminated by local host
        event(0x05, d);
        log_write(LogLevel::Info, "BT: host disconnected the Wii Remote (reason 0x%02X); a button press reconnects it", a[2]);
        dropped = true;
        button_was = true;  // a button held now must be released first
        connected = false;
        chans.clear();
        remote.reset();
        break;
      }
      case 0x0419: {  // Remote Name Request
        cmd_status(op);
        Bytes r = {0};
        r.insert(r.end(), kRemoteAddr, kRemoteAddr + 6);
        const char* nm = "Nintendo RVL-CNT-01";
        for (size_t i = 0; i < 248; ++i) r.push_back(i < std::strlen(nm) ? uint8_t(nm[i]) : 0);
        event(0x07, r);
        break;
      }
      case 0x041B: {  // Read Remote Supported Features
        cmd_status(op);
        Bytes r = {0};
        put16(r, kHandle);
        const uint8_t f[8] = {0xBC, 0x02, 0x04, 0x38, 0x08, 0x00, 0x00, 0x00};
        r.insert(r.end(), f, f + 8);
        event(0x0B, r);
        break;
      }
      case 0x041D: {  // Read Remote Version Information
        cmd_status(op);
        Bytes r = {0};
        put16(r, kHandle);
        r.push_back(2);  // LMP 1.2
        put16(r, 0x000F);
        put16(r, 0x0229);
        event(0x0C, r);
        break;
      }
      case 0x041F: {  // Read Clock Offset
        cmd_status(op);
        Bytes r = {0};
        put16(r, kHandle);
        put16(r, 0x3818);
        event(0x1C, r);
        break;
      }
      case 0x0803: case 0x0804: {  // Sniff Mode / Exit Sniff Mode
        cmd_status(op);
        Bytes r = {0};
        put16(r, kHandle);
        r.push_back(op == 0x0803 ? 2 : 0);
        put16(r, op == 0x0803 ? uint16_t(a[4] | (a[5] << 8)) : 0);
        event(0x14, r);
        break;
      }
      case 0x0411: {  // Authentication Requested: completes at once
        cmd_status(op);
        Bytes r = {0};
        put16(r, kHandle);
        event(0x06, r);
        break;
      }
      case 0x080D: {  // Write Link Policy Settings
        Bytes r = {0};
        put16(r, kHandle);
        cmd_complete(op, r);
        break;
      }
      default:
        if ((op >> 10) == 0x3F) {  // vendor-specific (Broadcom): accept
          log_once(0xB7C00000ull | op, LogLevel::Info, "BT: vendor command 0x%04X (%u bytes) -> success", op, p[2]);
          cmd_complete(op, {0});
        } else if ((op >> 10) == 0x03 || (op >> 10) == 0x04 || (op >> 10) == 0x02) {
          log_once(0xB7C00000ull | op, LogLevel::Info, "BT: HCI command 0x%04X (%u bytes) -> success", op, p[2]);
          cmd_complete(op, {0});
        } else {
          log_once(0xB7C00000ull | op, LogLevel::Warn, "BT: HCI command 0x%04X (%u bytes) not handled -> status only", op,
                   p[2]);
          cmd_status(op);
        }
    }
  }

  // Remote side: page the host when it scans for pages; data reports at 100 Hz.
  void tick() {
    // The remote's own tick polls the devices. Without a link they are polled here, so that a button
    // press can page the host, as on a real remote.
    if (dropped && !remote) {
      auto& st = input::remote_state();
      input::input_poll(st);
      const bool button = st.buttons || st.c || st.z;
      if (button && !button_was && page_scan && !connecting && !connect_delay) connect_delay = 1;
      button_was = button;
    }
    if (connect_delay && --connect_delay == 0 && page_scan && !connected) {
      Bytes r(kRemoteAddr, kRemoteAddr + 6);
      r.push_back(0x04);  // class of device 0x002504 (WiiBrew SDP table), little-endian
      r.push_back(0x25);
      r.push_back(0x00);
      r.push_back(1);  // ACL
      event(0x04, r);  // Connection Request
      connecting = true;
      log_write(LogLevel::Info, "BT: virtual Wii Remote pages the host (Connection Request)");
    }
    if (remote) remote->tick();
  }

  void pump(CPU& c) {
    auto drain = [&](std::deque<Bytes>& q, std::deque<Pending>& w) {
      while (!q.empty() && !w.empty()) {
        Pending pw = w.front();
        w.pop_front();
        Bytes& b = q.front();
        uint32_t n = uint32_t(std::min<size_t>(b.size(), pw.len));
        for (uint32_t i = 0; i < n; ++i) wr8(c, pw.buf + i, b[i]);
        q.pop_front();
        complete(c, pw.phys, int32_t(n));
      }
    };
    drain(events, ev_wait);
    if (l2cap_delay && events.empty() && connected) {
      l2cap_delay = 0;
      open_channel(0x11);
    }
    drain(acl_in, acl_wait);
  }
};

Adapter* g_bt = nullptr;

class UsbBt : public Handle {
 public:
  int32_t ioctlv(CPU& c, uint32_t cmd, const std::vector<Vec>& in, const std::vector<Vec>& io) override {
    if (cmd == 0 && in.size() >= 2 && trace_on()) {  // HCI command: who sent it (back chain)
      std::string bt;
      uint32_t sp = c.r[1];
      char buf[24];
      std::snprintf(buf, sizeof buf, "lr %08X", c.lr);
      bt = buf;
      for (int i = 0; i < 14 && sp >= 0x80000000u && sp < 0x94000000u; ++i) {
        uint32_t next = rd32(c, sp);
        if (next < 0x80000000u || next >= 0x94000000u) break;
        std::snprintf(buf, sizeof buf, " <- %08X", rd32(c, next + 4));
        bt += buf;
        sp = next;
      }
      log_write(LogLevel::Info, "BT cmd from %s", bt.c_str());
    }
    uint32_t n = cmd & 0xFF;
    if (n == 0x30 || n == 0) {  // control message: HCI command in the payload
      if (io.empty()) return kEInval;
      std::vector<uint8_t> b(io[0].len);
      for (uint32_t i = 0; i < io[0].len; ++i) b[i] = rd8(c, io[0].addr + i);
      g_bt->command(b.data(), b.size());
      g_bt->pump(c);
      return int32_t(io[0].len);
    }
    if (n == 0x31 || n == 0x32 || n == 1 || n == 2) {  // bulk / interrupt
      uint8_t ep = rd8(c, in[0].addr);
      uint32_t len = rd16(c, in[1].addr);
      if (ep & 0x80) {  // device -> host: wait for data
        if (trace_on()) log_write(LogLevel::Info, "BT read EP 0x%02X len %u (queued %zu)", ep, len,
                                  ep == 0x81 ? g_bt->events.size() : g_bt->acl_in.size());
        Pending p{current_request(), io[0].addr, len};
        (ep == 0x81 ? g_bt->ev_wait : g_bt->acl_wait).push_back(p);
        g_bt->pump(c);
        return kPending;
      }
      std::vector<uint8_t> b(len);
      for (uint32_t i = 0; i < len; ++i) b[i] = rd8(c, io[0].addr + i);
      g_bt->acl_out(b.data(), b.size());
      g_bt->pump(c);
      return int32_t(len);
    }
    return Handle::ioctlv(c, cmd, in, io);
  }
};
}  // namespace

void register_bluetooth() {
  g_bt = new Adapter;
  register_device({"/dev/usb/oh1/57e/305", true, [](CPU&, const std::string&, uint32_t, int32_t*) -> std::unique_ptr<Handle> {
                     return std::make_unique<UsbBt>();
                   }});
  os::register_tick(hw::kTimebaseHz / 100, [](CPU& c) {
    g_bt->tick();
    g_bt->pump(c);
  });
}

}  // namespace wrc::ios
