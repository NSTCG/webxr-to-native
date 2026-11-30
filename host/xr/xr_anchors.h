#pragma once
// Spatial anchors (XR_FB_spatial_entity + _query + _storage) and the room's shared space
// (XR_META_colocation_discovery + XR_META_spatial_entity_sharing + _group_sharing): what the WebXR `anchors`
// feature, Quest Browser's persistent anchors and its experimental `shared` reference space need natively.
//
// Anchors live in slots. Every operation that the runtime answers later returns an operation id (> 0; 0: refused
// at once) and ends in exactly one Done record, which the host hands to JS as an 'anchor' event. Each frame every
// slot is located in the base space into the pose record, as the scene's planes are.
//
// Persistence is Quest Browser's: an anchor saved to the device's storage is known by its UUID, the list of saved
// UUIDs is the app's own (a file: the runtime has no synchronous listing, and a query would also return the room's
// scene anchors), and a saved anchor is loaded again by UUID.
//
// The shared space is one anchor every headset in the room resolves. The first headset creates it at its own
// local-floor origin, shares it to a group UUID it makes up and advertises that UUID to nearby headsets running
// the same app; the others discover the UUID, load the anchor by it and advertise it too, so the space lives while
// any of them stays. The group UUID is the space's id (the page's `UUId`). Two founders at once settle on the
// lower UUID. The pose record's last block carries the space's pose, levelled (position and heading only).
//
// Implemented twice, like OpenXrDevice: xr/xr_anchors.cpp over OpenXR, emu/emu_anchors.cpp for the hosts without
// a headset (an anchor is a fixed pose in the emulated room, saved to the same kind of file; no shared space).
#include <openxr/openxr.h>
#include <cstdint>
#include <deque>
#include <map>
#include <string>
#include <vector>

namespace host {

struct AnchorExtensions { bool spatialEntity = false, query = false, storage = false, sharing = false, groupSharing = false, colocation = false; };

class XrAnchors {
 public:
  static constexpr int kMaxAnchors = 64, kPoseStride = 8;
  static constexpr int kSharedSlot = kMaxAnchors;                       // the shared space's block in the pose record
  static constexpr int kPoseRecordLength = (kMaxAnchors + 1) * kPoseStride;

  void init(XrInstance inst, XrSession sess, const AnchorExtensions& ext);
  void destroy();
  // Where the list of saved UUIDs is kept (the app's files dir); read at once.
  void setIndexPath(const std::string& path);
  bool supported() const { return ext_.spatialEntity; }
  bool persistenceSupported() const { return ext_.spatialEntity && ext_.query && ext_.storage; }
  bool sharedSupported() const { return ext_.spatialEntity && ext_.query && ext_.sharing && ext_.groupSharing && ext_.colocation; }

  // --- anchors ---------------------------------------------------------------
  uint32_t create(XrSpace base, XrTime time, const float pos[3], const float quat[4]);  // Done: its slot
  void release(int slot);                    // the page deleted it (a saved anchor stays saved)
  uint32_t persist(int slot);                // Done: ok once saved; its UUID is then listed
  uint32_t restore(const std::string& uuid); // Done: the slot of the loaded anchor
  uint32_t erase(const std::string& uuid);   // Done: ok once unlisted (and erased, where the runtime still had it)
  std::string uuidOf(int slot) const;
  const std::vector<std::string>& persisted() const { return index_; }
  void endSession();                         // the page's session ended: every slot and the shared space go

  // --- the shared space --------------------------------------------------------
  // `pos` / `quat`: the page's local-floor origin in the base space, where a first headset puts the space.
  bool startShared(const float pos[3], const float quat[4], double nowMs);
  void stopShared();
  bool sharedActive() const { return shared_ != Shared::Off; }
  const std::string& sharedUuid() const { return sharedId_; }  // "" until the space has settled

  // --- the frame -----------------------------------------------------------------
  // True when the event was one of ours.
  bool handleEvent(const XrEventDataBuffer& ev);
  // Locates every slot (and the shared space) in `base` at `time`, and runs the shared space's timers.
  void locate(XrSpace base, XrTime time, double nowMs);
  const float* poseRecord() const { return poses_; }
  struct Done { uint32_t op = 0; int slot = -1; bool ok = false; };
  bool takeDone(Done& out) { if (done_.empty()) return false; out = done_.front(); done_.pop_front(); return true; }
  // Set once each time the shared space settled on an anchor; `moved`: its origin is not where the page's was (a
  // joiner, or a founder that gave way to another group): the page's space gets a `reset`.
  bool takeSharedChange(bool& moved) { if (!sharedChanged_) return false; sharedChanged_ = false; moved = sharedMoved_; return true; }

 private:
  struct Anchor {
    bool used = false; XrSpace space = XR_NULL_HANDLE; XrUuidEXT uuid{}; std::string id;
    bool locatable = false; uint32_t readyOp = 0;   // readyOp: the operation that ends when the anchor can be located
    bool emulated = false; float pos[3] = {0, 0, 0}; float quat[4] = {0, 0, 0, 1};  // emu: its fixed pose
  };
  enum class Req { Create, Save, QueryRestore, QueryErase, Erase, StorableThenSave, StorableThenErase, SharedCreate, SharedQuery, SharedSharable, SharedShare };
  // space: one loaded only for this request (destroyed when it ends). orphan: the session ended before the answer.
  struct Pending { Req kind; uint32_t op = 0; int slot = -1; std::string uuid; bool found = false; XrSpace space = XR_NULL_HANDLE; bool orphan = false; };
  enum class Shared { Off, Discovering, Loading, Creating, Sharing, Settled };

  int freeSlot() const;
  int slotOf(XrSpace space) const;
  int slotOfUuid(const std::string& uuid) const;
  void finish(uint32_t op, int slot, bool ok) { if (op) done_.push_back({op, slot, ok}); }
  void clearSlot(int slot);
  bool componentEnabled(XrSpace space, XrSpaceComponentTypeFB type);
  XrResult enableComponent(XrSpace space, XrSpaceComponentTypeFB type, XrAsyncRequestIdFB* id);
  bool saveSpace(int slot, uint32_t op);                 // enables STORABLE first where it is off
  bool eraseSpace(XrSpace space, uint32_t op, const std::string& uuid, bool temporary);
  bool queryUuid(const std::string& uuid, Req kind, uint32_t op);
  void retrieve(XrAsyncRequestIdFB id, Pending& p);
  void unlist(const std::string& uuid);
  void loadIndex(); void saveIndex();
  // the shared space
  void sharedTick(XrSpace base, XrTime time);
  void sharedFound(XrSpace base, XrTime time);
  void sharedAdopt(const XrUuid& group);
  void sharedShare();
  void sharedSettle(XrSpace space, const XrUuid& group, bool moved);
  void sharedCandidateFailed();
  void sharedAdvertise(); void sharedDiscover();
  bool sharedBlocked(const XrUuid& group) const;

  XrInstance inst_ = XR_NULL_HANDLE; XrSession sess_ = XR_NULL_HANDLE; AnchorExtensions ext_;
  Anchor anchors_[kMaxAnchors];
  float poses_[kPoseRecordLength] = {0};
  std::map<XrAsyncRequestIdFB, Pending> pending_;
  std::deque<Done> done_;
  uint32_t nextOp_ = 1;
  std::string indexPath_; std::vector<std::string> index_;
  // emu: the saved anchors' poses, by UUID (the index file carries them there)
  std::map<std::string, std::vector<float>> emuSaved_;

  Shared shared_ = Shared::Off;
  XrSpace sharedSpace_ = XR_NULL_HANDLE; bool sharedLocatable_ = false; XrUuid sharedGroup_{}; std::string sharedId_;
  XrSpace candSpace_ = XR_NULL_HANDLE; bool candLocatable_ = false, candActive_ = false; XrUuid candGroup_{}; double candDeadline_ = 0;  // a group being loaded
  XrSpace foundSpace_ = XR_NULL_HANDLE; bool sharePending_ = false;  // a first headset's own anchor until it is shared
  float sharedOrigin_[7] = {0, 0, 0, 0, 0, 0, 1};
  double now_ = 0, sharedDeadline_ = 0, shareRetryAt_ = 0, advertRetryAt_ = 0, discoverRetryAt_ = 0;
  bool sharedChanged_ = false, sharedMoved_ = false;
  bool discovering_ = false, advertising_ = false; XrUuid advertised_{};
  std::vector<std::pair<XrUuid, double>> blocked_;  // groups that could not be loaded here, and until when they are passed over

  PFN_xrCreateSpatialAnchorFB pfnCreate_ = nullptr;
  PFN_xrGetSpaceComponentStatusFB pfnGetStatus_ = nullptr; PFN_xrSetSpaceComponentStatusFB pfnSetStatus_ = nullptr;
  PFN_xrEnumerateSpaceSupportedComponentsFB pfnEnumComponents_ = nullptr;
  PFN_xrQuerySpacesFB pfnQuery_ = nullptr; PFN_xrRetrieveSpaceQueryResultsFB pfnRetrieve_ = nullptr;
  PFN_xrSaveSpaceFB pfnSave_ = nullptr; PFN_xrEraseSpaceFB pfnErase_ = nullptr;
  PFN_xrShareSpacesMETA pfnShare_ = nullptr;
  PFN_xrStartColocationDiscoveryMETA pfnStartDiscovery_ = nullptr; PFN_xrStopColocationDiscoveryMETA pfnStopDiscovery_ = nullptr;
  PFN_xrStartColocationAdvertisementMETA pfnStartAdvert_ = nullptr; PFN_xrStopColocationAdvertisementMETA pfnStopAdvert_ = nullptr;
};

// "01234567-89ab-…" for the 16 bytes of an XrUuid / XrUuidEXT, and back (false: not a UUID).
inline std::string anchorUuidString(const uint8_t bytes[16]) {
  static const char* hex = "0123456789abcdef"; std::string s; s.reserve(36);
  for (int i = 0; i < 16; ++i) { if (i == 4 || i == 6 || i == 8 || i == 10) s += '-'; s += hex[bytes[i] >> 4]; s += hex[bytes[i] & 15]; }
  return s;
}
inline bool anchorUuidParse(const std::string& s, uint8_t out[16]) {
  int n = 0, hi = -1;
  for (char c : s) {
    if (c == '-') continue;
    int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    if (v < 0 || n >= 16) return false;
    if (hi < 0) hi = v; else { out[n++] = (uint8_t)(hi << 4 | v); hi = -1; }
  }
  return n == 16 && hi < 0;
}

}  // namespace host
