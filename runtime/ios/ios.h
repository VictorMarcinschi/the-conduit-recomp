// IOS (Starlet) HLE: the IPC mailbox and the devices the game opens (docs/BOOT_RCJP8P.md).
// Protocol facts: decompiles of the game's IPC library (IPCInterruptHandler 0x8018D504, reply
// handler 0x8018D2AC, __ios_Ipc2 0x8018D7E4) and WiiBrew "Hardware/IPC".
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "cpu/guest.h"

namespace wrc::ios {

std::string ios_debug_state();  // heartbeat line (IPC queues)

// IOS error codes (WiiBrew "IOS" / SDK IPC_E*).
constexpr int32_t kOk = 0, kEAccess = -1, kEExist = -2, kEInval = -4, kENoEnt = -6, kEQueueFull = -8,
                  kENoMem = -22;
// Returned by a handle to keep the request pending (no reply until complete() is called).
constexpr int32_t kPending = INT32_MIN + 1;
// Complete a pending request later (from the guest host thread).
void complete(CPU& c, uint32_t request_phys, int32_t result);
// Physical address of the request being executed (for handles that go pending).
uint32_t current_request();

struct Vec {
  uint32_t addr;  // guest (cached) address
  uint32_t len;
};

// A device instance per open handle.
class Handle {
 public:
  virtual ~Handle() = default;
  virtual int32_t close(CPU&) { return kOk; }
  virtual int32_t read(CPU&, uint32_t buf, uint32_t len);
  virtual int32_t write(CPU&, uint32_t buf, uint32_t len);
  virtual int32_t seek(CPU&, int32_t off, int32_t whence);
  virtual int32_t ioctl(CPU&, uint32_t cmd, uint32_t in, uint32_t in_len, uint32_t out, uint32_t out_len);
  virtual int32_t ioctlv(CPU&, uint32_t cmd, const std::vector<Vec>& in, const std::vector<Vec>& io);
  std::string path;  // as opened, for logs
};

// A device opens handles for paths it owns (exact device path or a prefix like "/dev/net/").
struct Device {
  std::string prefix;
  bool exact;  // path must equal prefix
  std::unique_ptr<Handle> (*open)(CPU& c, const std::string& path, uint32_t mode, int32_t* err);
};
void register_device(const Device& d);

// Mailbox registers + Hollywood interrupt controller; registers the built-in devices.
void ios_init(const std::string& disc_root, const std::string& user_root);

// A save file is open for writing, or was within the last half second (one save writes several files).
bool nand_writing();

// Paths for devices.
const std::string& disc_root();
const std::string& user_root();

}  // namespace wrc::ios
