// Virtual Wii Remote + Nunchuk behind the emulated Bluetooth adapter (docs/BOOT_RCJP8P.md).
// Protocol facts: WiiBrew "Wiimote", "Wiimote/Extension Controllers", ".../Nunchuck".
#pragma once
#include <cstdint>
#include <functional>
#include <vector>

namespace wrc::input {

// What the PC input layer feeds in (Phase 7); neutral by default.
struct RemoteState {
  uint16_t buttons = 0;          // core button bits as in the report (byte0 << 8 | byte1)
  float pointer_x = 0.5f;        // 0..1 across the screen; IR dots are derived from it
  float pointer_y = 0.5f;
  bool pointer_valid = true;
  uint16_t accel[3] = {0x200, 0x200, 0x268};  // 10-bit, remote at rest (+1 g on Z)
  bool nunchuk = true;
  uint8_t stick_x = 0x80, stick_y = 0x80;
  bool c = false, z = false;
  uint16_t nc_accel[3] = {0x200, 0x200, 0x2CC};
};
RemoteState& remote_state();

class Wiimote {
 public:
  // `send` delivers an input report (with the 0xA1 HID header) on the interrupt channel.
  explicit Wiimote(std::function<void(const std::vector<uint8_t>&)> send);
  // An output report from the host (bytes after the 0xA2 header: report id + payload).
  void output_report(const uint8_t* data, size_t len);
  // 100 Hz: data report in the current mode.
  void tick();

 private:
  void send_report(std::vector<uint8_t> r);
  void status_report();
  void ack(uint8_t report, uint8_t err);
  void read_memory(uint32_t space, uint32_t addr, uint16_t size);
  void write_memory(uint32_t space, uint32_t addr, const uint8_t* d, uint8_t size);
  std::vector<uint8_t> core_buttons() const;
  std::vector<uint8_t> accel_bytes() const;
  std::vector<uint8_t> ir_bytes(int n) const;
  std::vector<uint8_t> ext_bytes(int n);
  bool crypt(uint8_t* p, size_t n, uint32_t off);  // extension encryption with WPAD's tables

  std::function<void(const std::vector<uint8_t>&)> send_;
  uint8_t mode_ = 0x30;
  bool continuous_ = false, rumble_ = false, ir_on_ = false, speaker_on_ = false;
  uint8_t leds_ = 0;
  std::vector<uint8_t> eeprom_ = std::vector<uint8_t>(0x1700, 0);
  std::vector<uint8_t> ir_regs_ = std::vector<uint8_t>(0x40, 0);
  std::vector<uint8_t> ext_regs_ = std::vector<uint8_t>(0x100, 0);
  std::vector<uint8_t> spk_regs_ = std::vector<uint8_t>(0x10, 0);
  bool ext_reported_ = false;
  std::vector<uint8_t> last_report_;  // last data report sent (non-continuous mode: send on change)
};

}  // namespace wrc::input
