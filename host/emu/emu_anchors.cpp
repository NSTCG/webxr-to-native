// XrAnchors (xr/xr_anchors.h) for the hosts without a headset. The emulated room never moves, so an anchor is the
// pose it was made at: created at once, held in a slot, and saved with its pose to the list file, from which the
// next launch loads it by UUID. That is enough to exercise a game's anchor code at a desk. No shared space: there
// is no other headset to share one with.
#include "xr/xr_anchors.h"
#include "core/log.h"
#include <algorithm>
#include <cstring>
#include <fstream>
#include <random>
#include <sstream>

namespace host {

void XrAnchors::init(XrInstance, XrSession, const AnchorExtensions& ext) { ext_ = ext; ext_.sharing = ext_.groupSharing = ext_.colocation = false; }
void XrAnchors::destroy() { endSession(); }

void XrAnchors::setIndexPath(const std::string& path) { if (path == indexPath_) return; indexPath_ = path; loadIndex(); }

// One anchor per line: its UUID, then the pose (position xyz, orientation xyzw).
void XrAnchors::loadIndex() {
  index_.clear(); emuSaved_.clear();
  std::ifstream in(indexPath_); std::string line; uint8_t b[16];
  while (std::getline(in, line)) {
    std::istringstream ls(line); std::string id; ls >> id;
    if (!anchorUuidParse(id, b)) continue;
    std::vector<float> pose(7, 0.f); pose[6] = 1; for (float& v : pose) if (!(ls >> v)) break;
    id = anchorUuidString(b); index_.push_back(id); emuSaved_[id] = pose;
  }
}

void XrAnchors::saveIndex() {
  if (indexPath_.empty()) return;
  std::ofstream out(indexPath_, std::ios::trunc);
  for (auto& id : index_) { out << id; for (float v : emuSaved_[id]) out << ' ' << v; out << '\n'; }
}

void XrAnchors::unlist(const std::string& uuid) {
  auto it = std::find(index_.begin(), index_.end(), uuid);
  if (it == index_.end()) return;
  index_.erase(it); emuSaved_.erase(uuid); saveIndex();
}

int XrAnchors::freeSlot() const { for (int i = 0; i < kMaxAnchors; ++i) if (!anchors_[i].used) return i; return -1; }
int XrAnchors::slotOfUuid(const std::string& uuid) const { for (int i = 0; i < kMaxAnchors; ++i) if (anchors_[i].used && anchors_[i].id == uuid) return i; return -1; }
std::string XrAnchors::uuidOf(int slot) const { return slot >= 0 && slot < kMaxAnchors && anchors_[slot].used ? anchors_[slot].id : std::string(); }
void XrAnchors::clearSlot(int slot) { anchors_[slot] = Anchor{}; memset(poses_ + slot * kPoseStride, 0, kPoseStride * sizeof(float)); }

uint32_t XrAnchors::create(XrSpace, XrTime, const float pos[3], const float quat[4]) {
  const int s = supported() ? freeSlot() : -1; if (s < 0) return 0;
  Anchor& a = anchors_[s]; a.used = a.emulated = a.locatable = true;
  std::random_device rd; for (int i = 0; i < XR_UUID_SIZE; ++i) a.uuid.data[i] = (uint8_t)rd();
  a.id = anchorUuidString(a.uuid.data);
  memcpy(a.pos, pos, sizeof a.pos); memcpy(a.quat, quat, sizeof a.quat);
  const uint32_t op = nextOp_++; finish(op, s, true);
  return op;
}

void XrAnchors::release(int slot) { if (slot >= 0 && slot < kMaxAnchors && anchors_[slot].used) clearSlot(slot); }

uint32_t XrAnchors::persist(int slot) {
  if (!persistenceSupported() || slot < 0 || slot >= kMaxAnchors || !anchors_[slot].used) return 0;
  const Anchor& a = anchors_[slot];
  emuSaved_[a.id] = {a.pos[0], a.pos[1], a.pos[2], a.quat[0], a.quat[1], a.quat[2], a.quat[3]};
  if (std::find(index_.begin(), index_.end(), a.id) == index_.end()) index_.push_back(a.id);
  saveIndex();
  const uint32_t op = nextOp_++; finish(op, slot, true);
  return op;
}

uint32_t XrAnchors::restore(const std::string& uuid) {
  uint8_t b[16]; if (!persistenceSupported() || !anchorUuidParse(uuid, b)) return 0;
  const std::string id = anchorUuidString(b);
  const uint32_t op = nextOp_++;
  int s = slotOfUuid(id);
  auto saved = emuSaved_.find(id);
  if (s < 0 && saved != emuSaved_.end() && (s = freeSlot()) >= 0) {
    Anchor& a = anchors_[s]; a.used = a.emulated = a.locatable = true; memcpy(a.uuid.data, b, sizeof b); a.id = id;
    for (int i = 0; i < 3; ++i) a.pos[i] = saved->second[i];
    for (int i = 0; i < 4; ++i) a.quat[i] = saved->second[3 + i];
  }
  finish(op, s, s >= 0);
  return op;
}

uint32_t XrAnchors::erase(const std::string& uuid) {
  uint8_t b[16]; if (!persistenceSupported() || !anchorUuidParse(uuid, b)) return 0;
  unlist(anchorUuidString(b));
  const uint32_t op = nextOp_++; finish(op, -1, true);
  return op;
}

void XrAnchors::endSession() { for (int i = 0; i < kMaxAnchors; ++i) if (anchors_[i].used) clearSlot(i); done_.clear(); }

bool XrAnchors::startShared(const float[3], const float[4], double) { return false; }
void XrAnchors::stopShared() {}
bool XrAnchors::handleEvent(const XrEventDataBuffer&) { return false; }

void XrAnchors::locate(XrSpace, XrTime, double) {
  for (int i = 0; i < kMaxAnchors; ++i) {
    const Anchor& a = anchors_[i]; if (!a.used) continue;
    float* o = poses_ + i * kPoseStride; o[0] = 1;
    for (int k = 0; k < 3; ++k) o[1 + k] = a.pos[k];
    for (int k = 0; k < 4; ++k) o[4 + k] = a.quat[k];
  }
}

}  // namespace host
