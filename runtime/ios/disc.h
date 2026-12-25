// The game partition as the DI device sees it, assembled from your own extracted files
// (no decryption): sys/boot.bin, bi2.bin, apploader.img, main.dol, fst.bin at the offsets
// boot.bin gives, and every FST file at its FST offset.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace wrc::ios {

class DiscImage {
 public:
  bool open(const std::string& partition_root, std::string* err);
  // Read decrypted partition data at a byte offset. Gaps between known files read as zero and
  // are logged once. Returns false if the range is beyond the partition.
  bool read(uint64_t offset, void* dst, uint32_t len);
  const std::vector<uint8_t>& header() const { return header_; }  // boot.bin
  const std::vector<uint8_t>& tmd() const { return tmd_; }
  size_t file_count() const { return extents_.size(); }
  // Region from the game ID's 4th letter: RCJE = USA (NTSC), RCJP = Europe (PAL).
  bool usa() const { return header_.size() > 3 && header_[3] == 'E'; }

 private:
  struct Extent {
    uint64_t offset, size;
    std::wstring path;
  };
  std::vector<Extent> extents_;  // sorted by offset
  std::vector<uint8_t> header_, tmd_;
  uint64_t end_ = 0;
};

DiscImage& disc();

}  // namespace wrc::ios
