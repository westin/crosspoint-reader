#include "PeerStatus.h"

#include <Logging.h>
#include <Serialization.h>

bool PeerStatus::serialize(FsFile& file) const {
  serialization::writePod(file, MAGIC);
  serialization::writePod(file, VERSION);
  serialization::writeString(file, pairCode);
  serialization::writeString(file, peerDeviceId);
  serialization::writePod(file, epoch);
  serialization::writePod(file, progressPct);
  serialization::writeString(file, title);
  serialization::writeString(file, author);
  return true;
}

bool PeerStatus::deserialize(FsFile& file) {
  uint32_t magic = 0;
  serialization::readPod(file, magic);
  if (magic != MAGIC) {
    LOG_ERR("SHRD", "peer_status.bin: bad magic 0x%08x", static_cast<unsigned>(magic));
    *this = {};
    return false;
  }
  uint8_t version = 0;
  serialization::readPod(file, version);
  if (version != VERSION) {
    LOG_ERR("SHRD", "peer_status.bin: unsupported version %u", version);
    *this = {};
    return false;
  }
  serialization::readString(file, pairCode);
  serialization::readString(file, peerDeviceId);
  serialization::readPod(file, epoch);
  serialization::readPod(file, progressPct);
  serialization::readString(file, title);
  serialization::readString(file, author);
  if (progressPct > 100) progressPct = 100;
  if (pairCode.size() > MAX_PAIR_CODE_BYTES || peerDeviceId.size() > MAX_DEVICE_ID_BYTES ||
      title.size() > MAX_TITLE_BYTES || author.size() > MAX_AUTHOR_BYTES) {
    LOG_ERR("SHRD", "peer_status.bin: oversized field, dropping");
    *this = {};
    return false;
  }
  return true;
}
