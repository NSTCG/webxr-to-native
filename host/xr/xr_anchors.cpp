#include "xr/xr_anchors.h"
#include "core/log.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <random>

namespace host {
namespace {

template <class T> void pfn(XrInstance inst, const char* name, T& out) { xrGetInstanceProcAddr(inst, name, (PFN_xrVoidFunction*)&out); }

// What a headset advertises to the room: this tag, then the 16 bytes of the shared space's group UUID.
constexpr uint8_t kAdvertTag[4] = {'W', '2', 'N', 'S'};
constexpr uint32_t kAdvertSize = 4 + XR_UUID_SIZE;
constexpr double kDiscoverMs = 2500;    // how long a headset listens for a space before it founds one (the browser: "a couple of seconds")
constexpr double kCandidateMs = 10000;  // how long a discovered space has to load and be located here
constexpr double kBlockMs = 30000;      // a space that could not be: passed over for this long
constexpr double kRetryMs = 5000;       // between attempts to share, advertise or discover after a refusal

bool sameUuid(const XrUuid& a, const XrUuid& b) { return !memcmp(a.data, b.data, XR_UUID_SIZE); }
bool located(const XrSpaceLocation& loc) { return (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) && (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT); }

}  // namespace

void XrAnchors::init(XrInstance inst, XrSession sess, const AnchorExtensions& ext) {
  inst_ = inst; sess_ = sess; ext_ = ext;
  if (ext_.spatialEntity) {
    pfn(inst, "xrCreateSpatialAnchorFB", pfnCreate_); pfn(inst, "xrGetSpaceComponentStatusFB", pfnGetStatus_);
    pfn(inst, "xrSetSpaceComponentStatusFB", pfnSetStatus_); pfn(inst, "xrEnumerateSpaceSupportedComponentsFB", pfnEnumComponents_);
  }
  if (ext_.query) { pfn(inst, "xrQuerySpacesFB", pfnQuery_); pfn(inst, "xrRetrieveSpaceQueryResultsFB", pfnRetrieve_); }
  if (ext_.storage) { pfn(inst, "xrSaveSpaceFB", pfnSave_); pfn(inst, "xrEraseSpaceFB", pfnErase_); }
  if (ext_.sharing) pfn(inst, "xrShareSpacesMETA", pfnShare_);
  if (ext_.colocation) {
    pfn(inst, "xrStartColocationDiscoveryMETA", pfnStartDiscovery_); pfn(inst, "xrStopColocationDiscoveryMETA", pfnStopDiscovery_);
    pfn(inst, "xrStartColocationAdvertisementMETA", pfnStartAdvert_); pfn(inst, "xrStopColocationAdvertisementMETA", pfnStopAdvert_);
  }
  if (!pfnCreate_ || !pfnGetStatus_ || !pfnSetStatus_ || !pfnEnumComponents_) ext_.spatialEntity = false;
  if (!pfnQuery_ || !pfnRetrieve_) ext_.query = false;
  if (!pfnSave_ || !pfnErase_) ext_.storage = false;
  if (!pfnShare_) ext_.sharing = ext_.groupSharing = false;
  if (!pfnStartDiscovery_ || !pfnStopDiscovery_ || !pfnStartAdvert_ || !pfnStopAdvert_) ext_.colocation = false;
  HOST_LOGI("anchors: %s, persistent: %s, shared space: %s", supported() ? "yes" : "no", persistenceSupported() ? "yes" : "no", sharedSupported() ? "yes" : "no");
}

void XrAnchors::destroy() { endSession(); pending_.clear(); }

// --- the list of saved anchors ----------------------------------------------------

void XrAnchors::setIndexPath(const std::string& path) { if (path == indexPath_) return; indexPath_ = path; loadIndex(); }

void XrAnchors::loadIndex() {
  index_.clear();
  std::ifstream in(indexPath_); std::string line; uint8_t b[16];
  while (std::getline(in, line)) { std::string id = line.substr(0, line.find(' ')); if (anchorUuidParse(id, b)) index_.push_back(anchorUuidString(b)); }
  if (!index_.empty()) HOST_LOGI("anchors: %zu saved", index_.size());
}

void XrAnchors::saveIndex() {
  if (indexPath_.empty()) return;
  std::ofstream out(indexPath_, std::ios::trunc);
  for (auto& id : index_) out << id << '\n';
  if (!out) HOST_LOGW("anchors: the list of saved anchors could not be written (%s)", indexPath_.c_str());
}

void XrAnchors::unlist(const std::string& uuid) {
  auto it = std::find(index_.begin(), index_.end(), uuid);
  if (it != index_.end()) { index_.erase(it); saveIndex(); }
}

// --- slots ----------------------------------------------------------------------------

int XrAnchors::freeSlot() const { for (int i = 0; i < kMaxAnchors; ++i) if (!anchors_[i].used) return i; return -1; }
int XrAnchors::slotOf(XrSpace space) const { for (int i = 0; i < kMaxAnchors; ++i) if (anchors_[i].used && anchors_[i].space == space) return i; return -1; }
int XrAnchors::slotOfUuid(const std::string& uuid) const { for (int i = 0; i < kMaxAnchors; ++i) if (anchors_[i].used && anchors_[i].id == uuid) return i; return -1; }
std::string XrAnchors::uuidOf(int slot) const { return slot >= 0 && slot < kMaxAnchors && anchors_[slot].used ? anchors_[slot].id : std::string(); }

void XrAnchors::clearSlot(int slot) {
  anchors_[slot] = Anchor{};
  memset(poses_ + slot * kPoseStride, 0, kPoseStride * sizeof(float));
}

void XrAnchors::release(int slot) {
  if (slot < 0 || slot >= kMaxAnchors || !anchors_[slot].used) return;
  Anchor& a = anchors_[slot];
  if (a.readyOp) finish(a.readyOp, -1, false);
  if (a.space) xrDestroySpace(a.space);
  clearSlot(slot);
}

bool XrAnchors::componentEnabled(XrSpace space, XrSpaceComponentTypeFB type) {
  XrSpaceComponentStatusFB st{XR_TYPE_SPACE_COMPONENT_STATUS_FB};
  return XR_SUCCEEDED(pfnGetStatus_(space, type, &st)) && st.enabled && !st.changePending;
}

XrResult XrAnchors::enableComponent(XrSpace space, XrSpaceComponentTypeFB type, XrAsyncRequestIdFB* id) {
  XrSpaceComponentStatusSetInfoFB si{XR_TYPE_SPACE_COMPONENT_STATUS_SET_INFO_FB}; si.componentType = type; si.enabled = XR_TRUE; si.timeout = 0;
  return pfnSetStatus_(space, &si, id);
}

// --- anchors ----------------------------------------------------------------------------

uint32_t XrAnchors::create(XrSpace base, XrTime time, const float pos[3], const float quat[4]) {
  if (!supported() || freeSlot() < 0) return 0;
  XrSpatialAnchorCreateInfoFB ci{XR_TYPE_SPATIAL_ANCHOR_CREATE_INFO_FB}; ci.space = base; ci.time = time;
  ci.poseInSpace.position = {pos[0], pos[1], pos[2]}; ci.poseInSpace.orientation = {quat[0], quat[1], quat[2], quat[3]};
  XrAsyncRequestIdFB id = 0; XrResult r = pfnCreate_(sess_, &ci, &id);
  if (XR_FAILED(r)) { HOST_LOGW("xrCreateSpatialAnchorFB failed: %d", (int)r); return 0; }
  const uint32_t op = nextOp_++; pending_[id] = Pending{Req::Create, op};
  return op;
}

bool XrAnchors::saveSpace(int slot, uint32_t op) {
  Anchor& a = anchors_[slot];
  if (!componentEnabled(a.space, XR_SPACE_COMPONENT_TYPE_STORABLE_FB)) {
    XrAsyncRequestIdFB id = 0; XrResult r = enableComponent(a.space, XR_SPACE_COMPONENT_TYPE_STORABLE_FB, &id);
    if (XR_SUCCEEDED(r)) { pending_[id] = Pending{Req::StorableThenSave, op, slot, a.id}; return true; }
    if (r != XR_ERROR_SPACE_COMPONENT_STATUS_ALREADY_SET_FB) { HOST_LOGW("anchor %s cannot be stored: %d", a.id.c_str(), (int)r); return false; }
  }
  XrSpaceSaveInfoFB si{XR_TYPE_SPACE_SAVE_INFO_FB}; si.space = a.space; si.location = XR_SPACE_STORAGE_LOCATION_LOCAL_FB; si.persistenceMode = XR_SPACE_PERSISTENCE_MODE_INDEFINITE_FB;
  XrAsyncRequestIdFB id = 0; XrResult r = pfnSave_(sess_, &si, &id);
  if (XR_FAILED(r)) { HOST_LOGW("xrSaveSpaceFB failed: %d", (int)r); return false; }
  pending_[id] = Pending{Req::Save, op, slot, a.id};
  return true;
}

uint32_t XrAnchors::persist(int slot) {
  if (!persistenceSupported() || slot < 0 || slot >= kMaxAnchors || !anchors_[slot].used) return 0;
  const uint32_t op = nextOp_++;
  if (std::find(index_.begin(), index_.end(), anchors_[slot].id) != index_.end()) finish(op, slot, true);
  else if (!saveSpace(slot, op)) finish(op, slot, false);
  return op;
}

bool XrAnchors::queryUuid(const std::string& uuid, Req kind, uint32_t op) {
  XrUuidEXT u{}; if (!anchorUuidParse(uuid, u.data)) return false;
  XrSpaceStorageLocationFilterInfoFB loc{XR_TYPE_SPACE_STORAGE_LOCATION_FILTER_INFO_FB}; loc.location = XR_SPACE_STORAGE_LOCATION_LOCAL_FB;
  XrSpaceUuidFilterInfoFB f{XR_TYPE_SPACE_UUID_FILTER_INFO_FB}; f.next = &loc; f.uuidCount = 1; f.uuids = &u;
  XrSpaceQueryInfoFB qi{XR_TYPE_SPACE_QUERY_INFO_FB}; qi.queryAction = XR_SPACE_QUERY_ACTION_LOAD_FB; qi.maxResultCount = 1; qi.timeout = 0;
  qi.filter = (const XrSpaceFilterInfoBaseHeaderFB*)&f; qi.excludeFilter = nullptr;
  XrAsyncRequestIdFB id = 0; XrResult r = pfnQuery_(sess_, (const XrSpaceQueryInfoBaseHeaderFB*)&qi, &id);
  if (XR_FAILED(r)) { HOST_LOGW("anchor %s: xrQuerySpacesFB failed: %d", uuid.c_str(), (int)r); return false; }
  pending_[id] = Pending{kind, op, -1, uuid};
  return true;
}

uint32_t XrAnchors::restore(const std::string& uuid) {
  uint8_t b[16]; if (!persistenceSupported() || !anchorUuidParse(uuid, b)) return 0;
  const std::string id = anchorUuidString(b);
  const uint32_t op = nextOp_++;
  const int loaded = slotOfUuid(id);
  if (loaded >= 0) { if (anchors_[loaded].locatable) finish(op, loaded, true); else finish(op, -1, false); }  // still loading for another request
  else if (freeSlot() < 0 || !queryUuid(id, Req::QueryRestore, op)) finish(op, -1, false);
  return op;
}

bool XrAnchors::eraseSpace(XrSpace space, uint32_t op, const std::string& uuid, bool temporary) {
  const XrSpace mine = temporary ? space : XR_NULL_HANDLE;
  if (!componentEnabled(space, XR_SPACE_COMPONENT_TYPE_STORABLE_FB)) {
    XrAsyncRequestIdFB id = 0; XrResult r = enableComponent(space, XR_SPACE_COMPONENT_TYPE_STORABLE_FB, &id);
    if (XR_SUCCEEDED(r)) { pending_[id] = Pending{Req::StorableThenErase, op, -1, uuid, false, mine}; return true; }
    if (r != XR_ERROR_SPACE_COMPONENT_STATUS_ALREADY_SET_FB) { HOST_LOGW("anchor %s cannot be erased: %d", uuid.c_str(), (int)r); return false; }
  }
  XrSpaceEraseInfoFB ei{XR_TYPE_SPACE_ERASE_INFO_FB}; ei.space = space; ei.location = XR_SPACE_STORAGE_LOCATION_LOCAL_FB;
  XrAsyncRequestIdFB id = 0; XrResult r = pfnErase_(sess_, &ei, &id);
  if (XR_FAILED(r)) { HOST_LOGW("xrEraseSpaceFB failed: %d", (int)r); return false; }
  pending_[id] = Pending{Req::Erase, op, -1, uuid, false, mine};
  return true;
}

uint32_t XrAnchors::erase(const std::string& uuid) {
  uint8_t b[16]; if (!persistenceSupported() || !anchorUuidParse(uuid, b)) return 0;
  const std::string id = anchorUuidString(b);
  const uint32_t op = nextOp_++;
  const int loaded = slotOfUuid(id);
  if (loaded >= 0) { if (!eraseSpace(anchors_[loaded].space, op, id, false)) finish(op, -1, false); }
  else if (!queryUuid(id, Req::QueryErase, op)) finish(op, -1, false);
  return op;
}

void XrAnchors::endSession() {
  for (int i = 0; i < kMaxAnchors; ++i) if (anchors_[i].used) { if (anchors_[i].space) xrDestroySpace(anchors_[i].space); clearSlot(i); }
  done_.clear();
  // Answers still on their way belong to no page any more: what they bring is let go when it arrives.
  for (auto& kv : pending_) { kv.second.orphan = true; kv.second.op = 0; kv.second.slot = -1; }
  stopShared();
}

// --- events ---------------------------------------------------------------------------------

void XrAnchors::retrieve(XrAsyncRequestIdFB id, Pending& p) {
  XrSpaceQueryResultsFB res{XR_TYPE_SPACE_QUERY_RESULTS_FB};
  if (XR_FAILED(pfnRetrieve_(sess_, id, &res)) || !res.resultCountOutput) return;
  std::vector<XrSpaceQueryResultFB> items(res.resultCountOutput);
  res.resultCapacityInput = (uint32_t)items.size(); res.results = items.data();
  if (XR_FAILED(pfnRetrieve_(sess_, id, &res))) return;
  for (uint32_t i = 0; i < res.resultCountOutput; ++i) {
    const XrSpace space = items[i].space;
    if (p.found || p.orphan) { xrDestroySpace(space); continue; }  // one anchor per request
    p.found = true;
    if (p.kind == Req::QueryRestore) {
      const int s = freeSlot();
      if (s < 0) { xrDestroySpace(space); finish(p.op, -1, false); continue; }
      Anchor& a = anchors_[s]; a.used = true; a.space = space; a.uuid = items[i].uuid; a.id = anchorUuidString(a.uuid.data);
      XrAsyncRequestIdFB rid = 0;
      if (!componentEnabled(space, XR_SPACE_COMPONENT_TYPE_STORABLE_FB)) enableComponent(space, XR_SPACE_COMPONENT_TYPE_STORABLE_FB, &rid);
      a.locatable = componentEnabled(space, XR_SPACE_COMPONENT_TYPE_LOCATABLE_FB);
      if (a.locatable) { finish(p.op, s, true); continue; }
      XrResult r = enableComponent(space, XR_SPACE_COMPONENT_TYPE_LOCATABLE_FB, &rid);
      if (XR_SUCCEEDED(r)) a.readyOp = p.op;
      else if (r == XR_ERROR_SPACE_COMPONENT_STATUS_ALREADY_SET_FB) { a.locatable = true; finish(p.op, s, true); }
      else { HOST_LOGW("anchor %s cannot be located: %d", a.id.c_str(), (int)r); xrDestroySpace(space); clearSlot(s); finish(p.op, -1, false); }
    } else if (p.kind == Req::QueryErase) {
      if (!eraseSpace(space, p.op, p.uuid, true)) { xrDestroySpace(space); finish(p.op, -1, false); }
    } else if (p.kind == Req::SharedQuery) {
      if (!candActive_ || candSpace_) { xrDestroySpace(space); continue; }
      candSpace_ = space; candLocatable_ = componentEnabled(space, XR_SPACE_COMPONENT_TYPE_LOCATABLE_FB);
      if (!candLocatable_) { XrAsyncRequestIdFB rid = 0; XrResult r = enableComponent(space, XR_SPACE_COMPONENT_TYPE_LOCATABLE_FB, &rid); if (r == XR_ERROR_SPACE_COMPONENT_STATUS_ALREADY_SET_FB) candLocatable_ = true; else if (XR_FAILED(r)) sharedCandidateFailed(); }
    } else xrDestroySpace(space);
  }
}

bool XrAnchors::handleEvent(const XrEventDataBuffer& ev) {
  switch (ev.type) {
    case XR_TYPE_EVENT_DATA_SPATIAL_ANCHOR_CREATE_COMPLETE_FB: {
      auto* e = (const XrEventDataSpatialAnchorCreateCompleteFB*)&ev;
      auto it = pending_.find(e->requestId); if (it == pending_.end()) return false;
      const Pending p = it->second; pending_.erase(it);
      const bool ok = XR_SUCCEEDED(e->result) && e->space != XR_NULL_HANDLE;
      if (p.kind == Req::SharedCreate) {
        if (shared_ != Shared::Creating) { if (ok) xrDestroySpace(e->space); return true; }  // the session ended, or another headset's space won
        if (!ok) { HOST_LOGW("shared space: its anchor could not be created: %d", (int)e->result); shared_ = Shared::Discovering; sharedDeadline_ = now_ + kRetryMs; return true; }
        foundSpace_ = e->space; shared_ = Shared::Sharing; sharePending_ = false; shareRetryAt_ = 0;
        XrAsyncRequestIdFB rid = 0; enableComponent(foundSpace_, XR_SPACE_COMPONENT_TYPE_STORABLE_FB, &rid);
        sharedShare();
        return true;
      }
      if (!ok) { HOST_LOGW("anchor: creation failed: %d", (int)e->result); finish(p.op, -1, false); return true; }
      const int s = p.orphan ? -1 : freeSlot();
      if (s < 0) { xrDestroySpace(e->space); finish(p.op, -1, false); return true; }
      Anchor& a = anchors_[s]; a.used = true; a.space = e->space; a.uuid = e->uuid; a.id = anchorUuidString(a.uuid.data);
      a.locatable = componentEnabled(a.space, XR_SPACE_COMPONENT_TYPE_LOCATABLE_FB);
      if (a.locatable) { finish(p.op, s, true); return true; }
      XrAsyncRequestIdFB rid = 0; XrResult r = enableComponent(a.space, XR_SPACE_COMPONENT_TYPE_LOCATABLE_FB, &rid);
      if (XR_SUCCEEDED(r)) a.readyOp = p.op;
      else if (r == XR_ERROR_SPACE_COMPONENT_STATUS_ALREADY_SET_FB) { a.locatable = true; finish(p.op, s, true); }
      else { xrDestroySpace(a.space); clearSlot(s); finish(p.op, -1, false); }
      return true; }
    case XR_TYPE_EVENT_DATA_SPACE_SET_STATUS_COMPLETE_FB: {
      auto* e = (const XrEventDataSpaceSetStatusCompleteFB*)&ev;
      const bool ok = XR_SUCCEEDED(e->result) && e->enabled;
      auto it = pending_.find(e->requestId);
      if (it != pending_.end()) {
        const Pending p = it->second; pending_.erase(it);
        if (p.kind == Req::StorableThenSave) { if (p.orphan || !ok || p.slot < 0 || !anchors_[p.slot].used || anchors_[p.slot].id != p.uuid || !saveSpace(p.slot, p.op)) finish(p.op, p.slot, false); }
        else if (p.kind == Req::StorableThenErase) { if (!ok || !eraseSpace(e->space, p.op, p.uuid, p.space != XR_NULL_HANDLE)) { if (p.space) xrDestroySpace(p.space); finish(p.op, -1, false); } }
        else if (p.kind == Req::SharedSharable) { sharePending_ = false; if (shared_ == Shared::Sharing && e->space == foundSpace_) { if (ok) sharedShare(); else { HOST_LOGW("shared space: its anchor cannot be shared: %d", (int)e->result); shareRetryAt_ = now_ + kRetryMs; } } }
        return true;
      }
      const int s = slotOf(e->space);
      if (s >= 0) {
        Anchor& a = anchors_[s];
        if (e->componentType == XR_SPACE_COMPONENT_TYPE_LOCATABLE_FB) {
          a.locatable = ok;
          if (a.readyOp) { const uint32_t op = a.readyOp; a.readyOp = 0; if (ok) finish(op, s, true); else { finish(op, -1, false); release(s); } }
        }
        return true;
      }
      if (e->space != XR_NULL_HANDLE && e->space == candSpace_) { if (e->componentType == XR_SPACE_COMPONENT_TYPE_LOCATABLE_FB) { candLocatable_ = ok; if (!ok) sharedCandidateFailed(); } return true; }
      if (e->space != XR_NULL_HANDLE && (e->space == sharedSpace_ || e->space == foundSpace_)) return true;
      return false; }
    case XR_TYPE_EVENT_DATA_SPACE_SAVE_COMPLETE_FB: {
      auto* e = (const XrEventDataSpaceSaveCompleteFB*)&ev;
      auto it = pending_.find(e->requestId); if (it == pending_.end()) return false;
      const Pending p = it->second; pending_.erase(it);
      const bool ok = XR_SUCCEEDED(e->result);
      if (ok) { const std::string id = anchorUuidString(e->uuid.data); if (std::find(index_.begin(), index_.end(), id) == index_.end()) { index_.push_back(id); saveIndex(); } }
      else HOST_LOGW("anchor %s: saving failed: %d", p.uuid.c_str(), (int)e->result);
      finish(p.op, p.slot, ok);
      return true; }
    case XR_TYPE_EVENT_DATA_SPACE_ERASE_COMPLETE_FB: {
      auto* e = (const XrEventDataSpaceEraseCompleteFB*)&ev;
      auto it = pending_.find(e->requestId); if (it == pending_.end()) return false;
      const Pending p = it->second; pending_.erase(it);
      const bool ok = XR_SUCCEEDED(e->result);
      if (ok) unlist(p.uuid); else HOST_LOGW("anchor %s: erasing failed: %d", p.uuid.c_str(), (int)e->result);
      if (p.space) xrDestroySpace(p.space);
      finish(p.op, -1, ok);
      return true; }
    case XR_TYPE_EVENT_DATA_SPACE_QUERY_RESULTS_AVAILABLE_FB: {
      auto* e = (const XrEventDataSpaceQueryResultsAvailableFB*)&ev;
      auto it = pending_.find(e->requestId); if (it == pending_.end()) return false;
      retrieve(e->requestId, it->second);
      return true; }
    case XR_TYPE_EVENT_DATA_SPACE_QUERY_COMPLETE_FB: {
      auto* e = (const XrEventDataSpaceQueryCompleteFB*)&ev;
      auto it = pending_.find(e->requestId); if (it == pending_.end()) return false;
      const Pending p = it->second; pending_.erase(it);
      if (p.found) return true;
      // Nothing by that UUID in this headset's storage (the room's map was cleared, or the anchor erased elsewhere).
      if (p.kind == Req::QueryRestore) finish(p.op, -1, false);
      else if (p.kind == Req::QueryErase) { if (XR_SUCCEEDED(e->result)) unlist(p.uuid); finish(p.op, -1, XR_SUCCEEDED(e->result)); }
      else if (p.kind == Req::SharedQuery && candActive_ && !candSpace_) { HOST_LOGW("shared space %s: no anchor shared to it could be loaded (%d)", anchorUuidString(candGroup_.data).c_str(), (int)e->result); sharedCandidateFailed(); }
      return true; }
    case XR_TYPE_EVENT_DATA_SHARE_SPACES_COMPLETE_META: {
      auto* e = (const XrEventDataShareSpacesCompleteMETA*)&ev;
      auto it = pending_.find(e->requestId); if (it == pending_.end()) return false;
      pending_.erase(it); sharePending_ = false;
      if (shared_ != Shared::Sharing || !foundSpace_) return true;
      if (XR_FAILED(e->result)) { HOST_LOGW("shared space: sharing its anchor failed: %d; trying again", (int)e->result); shareRetryAt_ = now_ + kRetryMs; return true; }
      const XrSpace space = foundSpace_; foundSpace_ = XR_NULL_HANDLE;
      sharedSettle(space, sharedGroup_, false);
      return true; }
    case XR_TYPE_EVENT_DATA_START_COLOCATION_DISCOVERY_COMPLETE_META: {
      auto* e = (const XrEventDataStartColocationDiscoveryCompleteMETA*)&ev;
      if (XR_FAILED(e->result)) { HOST_LOGW("shared space: discovery did not start: %d", (int)e->result); discovering_ = false; discoverRetryAt_ = now_ + kRetryMs; }
      return true; }
    case XR_TYPE_EVENT_DATA_COLOCATION_DISCOVERY_RESULT_META: {
      auto* e = (const XrEventDataColocationDiscoveryResultMETA*)&ev;
      if (shared_ == Shared::Off || candActive_ || e->bufferSize < kAdvertSize || memcmp(e->buffer, kAdvertTag, sizeof kAdvertTag)) return true;
      XrUuid group{}; memcpy(group.data, e->buffer + sizeof kAdvertTag, XR_UUID_SIZE);
      if (sharedBlocked(group)) return true;
      // A headset still listening takes the space it hears of; one that has (or is making) a space gives way to a
      // lower UUID, so two that founded at once end up in one.
      const bool mine = shared_ == Shared::Creating || shared_ == Shared::Sharing || shared_ == Shared::Settled;
      if (shared_ == Shared::Discovering || (mine && memcmp(group.data, sharedGroup_.data, XR_UUID_SIZE) < 0)) sharedAdopt(group);
      return true; }
    case XR_TYPE_EVENT_DATA_COLOCATION_DISCOVERY_COMPLETE_META: {  // the runtime ended it: started again on the next frame, after a pause when it failed
      auto* e = (const XrEventDataColocationDiscoveryCompleteMETA*)&ev;
      discovering_ = false; if (XR_FAILED(e->result)) { HOST_LOGW("shared space: discovery ended: %d", (int)e->result); discoverRetryAt_ = now_ + kRetryMs; }
      return true; }
    case XR_TYPE_EVENT_DATA_STOP_COLOCATION_DISCOVERY_COMPLETE_META: return true;
    case XR_TYPE_EVENT_DATA_START_COLOCATION_ADVERTISEMENT_COMPLETE_META: {
      auto* e = (const XrEventDataStartColocationAdvertisementCompleteMETA*)&ev;
      if (XR_FAILED(e->result)) { HOST_LOGW("shared space: advertising did not start: %d", (int)e->result); advertising_ = false; advertRetryAt_ = now_ + kRetryMs; }
      return true; }
    case XR_TYPE_EVENT_DATA_COLOCATION_ADVERTISEMENT_COMPLETE_META: {
      auto* e = (const XrEventDataColocationAdvertisementCompleteMETA*)&ev;
      advertising_ = false; if (XR_FAILED(e->result)) { HOST_LOGW("shared space: advertising ended: %d", (int)e->result); advertRetryAt_ = now_ + kRetryMs; }
      return true; }
    case XR_TYPE_EVENT_DATA_STOP_COLOCATION_ADVERTISEMENT_COMPLETE_META: return true;
    default: return false;
  }
}

// --- the frame ----------------------------------------------------------------------------------

void XrAnchors::locate(XrSpace base, XrTime time, double nowMs) {
  now_ = nowMs;
  for (int i = 0; i < kMaxAnchors; ++i) {
    const Anchor& a = anchors_[i]; if (!a.used) continue;
    float* o = poses_ + i * kPoseStride; o[0] = 0;
    if (!a.locatable) continue;
    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
    if (XR_FAILED(xrLocateSpace(a.space, base, time, &loc)) || !located(loc)) continue;
    o[0] = 1; o[1] = loc.pose.position.x; o[2] = loc.pose.position.y; o[3] = loc.pose.position.z;
    o[4] = loc.pose.orientation.x; o[5] = loc.pose.orientation.y; o[6] = loc.pose.orientation.z; o[7] = loc.pose.orientation.w;
  }
  if (shared_ == Shared::Off) return;
  sharedTick(base, time);
  float* o = poses_ + kSharedSlot * kPoseStride; o[0] = 0;
  if (shared_ != Shared::Settled || !sharedSpace_) return;
  XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
  if (XR_FAILED(xrLocateSpace(sharedSpace_, base, time, &loc)) || !located(loc)) return;
  // Levelled: the anchor's position and its heading about the vertical, so no headset's floor tilts.
  const XrQuaternionf& q = loc.pose.orientation;
  const float yaw = std::atan2(2 * (q.x * q.z + q.w * q.y), 1 - 2 * (q.x * q.x + q.y * q.y));
  o[0] = 1; o[1] = loc.pose.position.x; o[2] = loc.pose.position.y; o[3] = loc.pose.position.z;
  o[4] = 0; o[5] = std::sin(yaw / 2); o[6] = 0; o[7] = std::cos(yaw / 2);
}

// --- the shared space -------------------------------------------------------------------------------

bool XrAnchors::startShared(const float pos[3], const float quat[4], double nowMs) {
  if (!sharedSupported()) return false;
  if (shared_ != Shared::Off) return true;
  now_ = nowMs;
  for (int i = 0; i < 3; ++i) sharedOrigin_[i] = pos[i];
  for (int i = 0; i < 4; ++i) sharedOrigin_[3 + i] = quat[i];
  shared_ = Shared::Discovering; sharedDeadline_ = nowMs + kDiscoverMs; sharedId_.clear(); sharedChanged_ = false; blocked_.clear();
  discoverRetryAt_ = advertRetryAt_ = shareRetryAt_ = 0;
  HOST_LOGI("shared space: listening for one in the room");
  sharedDiscover();
  return true;
}

void XrAnchors::stopShared() {
  if (shared_ == Shared::Off) return;
  XrAsyncRequestIdFB id = 0;
  if (discovering_) { XrColocationDiscoveryStopInfoMETA si{XR_TYPE_COLOCATION_DISCOVERY_STOP_INFO_META}; pfnStopDiscovery_(sess_, &si, &id); }
  if (advertising_) { XrColocationAdvertisementStopInfoMETA si{XR_TYPE_COLOCATION_ADVERTISEMENT_STOP_INFO_META}; pfnStopAdvert_(sess_, &si, &id); }
  for (XrSpace* s : {&sharedSpace_, &candSpace_, &foundSpace_}) { if (*s) xrDestroySpace(*s); *s = XR_NULL_HANDLE; }
  shared_ = Shared::Off; sharedId_.clear(); sharedChanged_ = false; sharedLocatable_ = false;
  candActive_ = candLocatable_ = sharePending_ = discovering_ = advertising_ = false;
  memset(poses_ + kSharedSlot * kPoseStride, 0, kPoseStride * sizeof(float));
  HOST_LOGI("shared space: left");
}

bool XrAnchors::sharedBlocked(const XrUuid& group) const {
  for (auto& b : blocked_) if (sameUuid(b.first, group) && now_ < b.second) return true;
  return false;
}

void XrAnchors::sharedDiscover() {
  if (discovering_ || now_ < discoverRetryAt_) return;
  XrColocationDiscoveryStartInfoMETA si{XR_TYPE_COLOCATION_DISCOVERY_START_INFO_META}; XrAsyncRequestIdFB id = 0;
  XrResult r = pfnStartDiscovery_(sess_, &si, &id);
  discovering_ = XR_SUCCEEDED(r);
  if (!discovering_) { HOST_LOGW("shared space: xrStartColocationDiscoveryMETA failed: %d", (int)r); discoverRetryAt_ = now_ + kRetryMs; }
}

void XrAnchors::sharedAdvertise() {
  if (advertising_ || now_ < advertRetryAt_) return;
  uint8_t payload[kAdvertSize]; memcpy(payload, kAdvertTag, sizeof kAdvertTag); memcpy(payload + sizeof kAdvertTag, sharedGroup_.data, XR_UUID_SIZE);
  XrColocationAdvertisementStartInfoMETA ai{XR_TYPE_COLOCATION_ADVERTISEMENT_START_INFO_META}; ai.bufferSize = kAdvertSize; ai.buffer = payload;
  XrAsyncRequestIdFB id = 0; XrResult r = pfnStartAdvert_(sess_, &ai, &id);
  advertising_ = XR_SUCCEEDED(r); advertised_ = sharedGroup_;
  if (!advertising_) { HOST_LOGW("shared space: xrStartColocationAdvertisementMETA failed: %d", (int)r); advertRetryAt_ = now_ + kRetryMs; }
}

// A space another headset advertises: its anchor is asked for by the group UUID; the space becomes this headset's
// once that anchor has been located here (sharedTick), and stays what it was until then.
void XrAnchors::sharedAdopt(const XrUuid& group) {
  candGroup_ = group; candActive_ = true; candSpace_ = XR_NULL_HANDLE; candLocatable_ = false; candDeadline_ = now_ + kCandidateMs;
  if (shared_ == Shared::Discovering) shared_ = Shared::Loading;
  HOST_LOGI("shared space: found %s, loading its anchor", anchorUuidString(group.data).c_str());
  XrSpaceGroupUuidFilterInfoMETA f{XR_TYPE_SPACE_GROUP_UUID_FILTER_INFO_META}; f.groupUuid = group;
  XrSpaceQueryInfoFB qi{XR_TYPE_SPACE_QUERY_INFO_FB}; qi.queryAction = XR_SPACE_QUERY_ACTION_LOAD_FB; qi.maxResultCount = 4; qi.timeout = 0;
  qi.filter = (const XrSpaceFilterInfoBaseHeaderFB*)&f; qi.excludeFilter = nullptr;
  XrAsyncRequestIdFB id = 0; XrResult r = pfnQuery_(sess_, (const XrSpaceQueryInfoBaseHeaderFB*)&qi, &id);
  if (XR_FAILED(r)) { HOST_LOGW("shared space: xrQuerySpacesFB by group failed: %d", (int)r); sharedCandidateFailed(); return; }
  pending_[id] = Pending{Req::SharedQuery};
}

void XrAnchors::sharedCandidateFailed() {
  if (!candActive_) return;
  blocked_.push_back({candGroup_, now_ + kBlockMs});
  if (candSpace_) { xrDestroySpace(candSpace_); candSpace_ = XR_NULL_HANDLE; }
  candActive_ = candLocatable_ = false;
  // With no space of its own yet the headset goes back to listening, and founds one if nothing else turns up.
  if (shared_ == Shared::Loading) { shared_ = Shared::Discovering; sharedDeadline_ = now_ + kDiscoverMs; }
}

// No space was heard of: this headset founds one, at its own local-floor origin, under a UUID it makes up.
void XrAnchors::sharedFound(XrSpace base, XrTime time) {
  std::random_device rd; for (int i = 0; i < XR_UUID_SIZE; ++i) sharedGroup_.data[i] = (uint8_t)rd();
  sharedGroup_.data[6] = (uint8_t)((sharedGroup_.data[6] & 0x0f) | 0x40); sharedGroup_.data[8] = (uint8_t)((sharedGroup_.data[8] & 0x3f) | 0x80);  // a version 4 UUID
  XrSpatialAnchorCreateInfoFB ci{XR_TYPE_SPATIAL_ANCHOR_CREATE_INFO_FB}; ci.space = base; ci.time = time;
  ci.poseInSpace.position = {sharedOrigin_[0], sharedOrigin_[1], sharedOrigin_[2]}; ci.poseInSpace.orientation = {sharedOrigin_[3], sharedOrigin_[4], sharedOrigin_[5], sharedOrigin_[6]};
  XrAsyncRequestIdFB id = 0; XrResult r = pfnCreate_(sess_, &ci, &id);
  if (XR_FAILED(r)) { HOST_LOGW("shared space: xrCreateSpatialAnchorFB failed: %d", (int)r); sharedDeadline_ = now_ + kRetryMs; return; }
  shared_ = Shared::Creating; pending_[id] = Pending{Req::SharedCreate};
  HOST_LOGI("shared space: none in the room, founding %s", anchorUuidString(sharedGroup_.data).c_str());
}

void XrAnchors::sharedShare() {
  if (sharePending_ || !foundSpace_) return;
  XrAsyncRequestIdFB id = 0;
  if (!componentEnabled(foundSpace_, XR_SPACE_COMPONENT_TYPE_SHARABLE_FB)) {
    XrResult r = enableComponent(foundSpace_, XR_SPACE_COMPONENT_TYPE_SHARABLE_FB, &id);
    if (XR_SUCCEEDED(r)) { pending_[id] = Pending{Req::SharedSharable}; sharePending_ = true; return; }
    if (r != XR_ERROR_SPACE_COMPONENT_STATUS_ALREADY_SET_FB) { HOST_LOGW("shared space: its anchor cannot be made sharable: %d", (int)r); shareRetryAt_ = now_ + kRetryMs; return; }
  }
  XrShareSpacesRecipientGroupsMETA groups{XR_TYPE_SHARE_SPACES_RECIPIENT_GROUPS_META}; groups.groupCount = 1; groups.groups = &sharedGroup_;
  XrShareSpacesInfoMETA si{XR_TYPE_SHARE_SPACES_INFO_META}; si.spaceCount = 1; si.spaces = &foundSpace_; si.recipientInfo = (const XrShareSpacesRecipientBaseHeaderMETA*)&groups;
  XrResult r = pfnShare_(sess_, &si, &id);
  if (XR_FAILED(r)) { HOST_LOGW("shared space: xrShareSpacesMETA failed: %d", (int)r); shareRetryAt_ = now_ + kRetryMs; return; }
  pending_[id] = Pending{Req::SharedShare}; sharePending_ = true;
}

void XrAnchors::sharedSettle(XrSpace space, const XrUuid& group, bool moved) {
  for (XrSpace* s : {&sharedSpace_, &foundSpace_}) { if (*s && *s != space) xrDestroySpace(*s); *s = XR_NULL_HANDLE; }
  sharedSpace_ = space; sharedLocatable_ = true; sharedGroup_ = group; sharedId_ = anchorUuidString(group.data);
  shared_ = Shared::Settled; sharedChanged_ = true; sharedMoved_ = moved; sharePending_ = false;
  HOST_LOGI("shared space: %s (%s)", sharedId_.c_str(), moved ? "joined" : "founded");
  // Every headset in the space advertises it, so it outlives the one that founded it.
  if (advertising_ && !sameUuid(advertised_, group)) {
    XrColocationAdvertisementStopInfoMETA si{XR_TYPE_COLOCATION_ADVERTISEMENT_STOP_INFO_META}; XrAsyncRequestIdFB id = 0; pfnStopAdvert_(sess_, &si, &id);
    advertising_ = false; advertRetryAt_ = now_ + 500;  // the old advertisement has to end before the new one starts
  }
  sharedAdvertise();
}

void XrAnchors::sharedTick(XrSpace base, XrTime time) {
  sharedDiscover();
  if (candActive_) {
    if (candSpace_ && candLocatable_) {
      XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
      if (XR_SUCCEEDED(xrLocateSpace(candSpace_, base, time, &loc)) && located(loc)) {
        const XrSpace space = candSpace_; candSpace_ = XR_NULL_HANDLE; candActive_ = candLocatable_ = false;
        sharedSettle(space, candGroup_, true);
      }
    }
    if (candActive_ && now_ >= candDeadline_) { HOST_LOGW("shared space %s: its anchor could not be located here", anchorUuidString(candGroup_.data).c_str()); sharedCandidateFailed(); }
  }
  if (shared_ == Shared::Discovering && now_ >= sharedDeadline_) sharedFound(base, time);
  if (shared_ == Shared::Sharing && !sharePending_ && now_ >= shareRetryAt_) sharedShare();
  if (shared_ == Shared::Settled) sharedAdvertise();
}

}  // namespace host
