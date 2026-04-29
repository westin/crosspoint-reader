#pragma once
#include <HalStorage.h>

#include <cstdint>
#include <string>

// PeerStatus
//
// Snapshot of the OTHER paired CrossPoint device's last-read book + progress.
// Persisted to .crosspoint/peer_status.bin so the home strip can render even
// when WiFi is offline.
//
// Layout is deliberately variable-length (writeString-prefixed fields) to keep
// the footprint small and to dodge RISC-V alignment hazards. Never cast a raw
// buffer to PeerStatus - always go through the (de)serialize() helpers below.
struct PeerStatus {
  static constexpr uint32_t MAGIC = 0x53485250;  // "PRHS" little-endian
  static constexpr uint8_t VERSION = 1;

  // Hard caps on text length (bytes) - matches what the relay enforces.
  static constexpr size_t MAX_TITLE_BYTES = 96;
  static constexpr size_t MAX_AUTHOR_BYTES = 64;
  static constexpr size_t MAX_PAIR_CODE_BYTES = 6;
  static constexpr size_t MAX_DEVICE_ID_BYTES = 8;

  // pairCode the file was written under. If this no longer matches the current
  // setting, the cached file is stale and must be discarded.
  std::string pairCode;
  // peer's deviceId (the device we received this from)
  std::string peerDeviceId;
  // Unix epoch (seconds) the peer reported as its last update time.
  uint64_t epoch = 0;
  // 0..100 (clamped on read).
  uint8_t progressPct = 0;
  // Book metadata. May be empty if the peer hasn't pushed yet.
  std::string title;
  std::string author;

  bool isValid() const { return epoch != 0 && !title.empty(); }

  bool sameContentAs(const PeerStatus& o) const {
    return epoch == o.epoch && progressPct == o.progressPct && title == o.title && author == o.author &&
           peerDeviceId == o.peerDeviceId;
  }

  // Returns true on success. Caller is responsible for opening/closing the file.
  bool serialize(FsFile& file) const;
  // Returns true on success. Resets *this on failure.
  bool deserialize(FsFile& file);
};
