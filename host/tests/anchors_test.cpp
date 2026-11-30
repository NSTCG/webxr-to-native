// XrAnchors (xr/xr_anchors.cpp) over a fake runtime: the OpenXR entry points are stubbed here, every request gets
// an id, and the test plays the runtime's events back. Checked: an anchor's life (create, locate, release), saving
// and the list of saved UUIDs across instances, loading and erasing by UUID, that another module's query events
// are left alone, and the shared space: a first headset founding one, a second joining it, two founders settling
// on the lower UUID, and a space that cannot be loaded being passed over.
#include "xr/xr_anchors.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace {
using host::XrAnchors;

XrAsyncRequestIdFB g_req = 100;
uintptr_t g_nextSpace = 1000;
std::set<XrSpace> g_live;                                        // spaces handed out and not destroyed
std::map<XrSpace, XrPosef> g_pose;                               // where a space is; absent: cannot be located
std::map<std::pair<XrSpace, int>, bool> g_enabled;               // (space, component) -> enabled
struct Call { std::string what; XrAsyncRequestIdFB id = 0; XrSpace space = XR_NULL_HANDLE; XrUuid uuid{}; int component = -1; std::vector<uint8_t> payload; };
std::vector<Call> g_calls;
std::map<XrAsyncRequestIdFB, std::vector<XrSpaceQueryResultFB>> g_results;

bool on(XrSpace s, XrSpaceComponentTypeFB c) { return g_enabled[{s, (int)c}]; }
XrSpace newSpace() { XrSpace s = (XrSpace)(g_nextSpace++); g_live.insert(s); return s; }
const Call& last(const char* what) { for (auto it = g_calls.rbegin(); it != g_calls.rend(); ++it) if (it->what == what) return *it; fprintf(stderr, "no %s call\n", what); assert(false); return g_calls.back(); }
int count(const char* what) { int n = 0; for (auto& c : g_calls) n += c.what == what; return n; }
XrUuid uuidOf(uint8_t first) { XrUuid u{}; for (int i = 0; i < XR_UUID_SIZE; ++i) u.data[i] = (uint8_t)(first + i); return u; }
XrPosef poseAt(float x, float y, float z) { XrPosef p{}; p.orientation.w = 1; p.position = {x, y, z}; return p; }

XrResult XRAPI_CALL createAnchor(XrSession, const XrSpatialAnchorCreateInfoFB* ci, XrAsyncRequestIdFB* id) { *id = ++g_req; Call c; c.what = "create"; c.id = *id; g_calls.push_back(c); (void)ci; return XR_SUCCESS; }
XrResult XRAPI_CALL getStatus(XrSpace s, XrSpaceComponentTypeFB t, XrSpaceComponentStatusFB* st) { st->enabled = g_enabled[{s, (int)t}]; st->changePending = XR_FALSE; return XR_SUCCESS; }
XrResult XRAPI_CALL setStatus(XrSpace s, const XrSpaceComponentStatusSetInfoFB* si, XrAsyncRequestIdFB* id) {
  if (g_enabled[{s, (int)si->componentType}]) return XR_ERROR_SPACE_COMPONENT_STATUS_ALREADY_SET_FB;
  *id = ++g_req; Call c; c.what = "setStatus"; c.id = *id; c.space = s; c.component = (int)si->componentType; g_calls.push_back(c); return XR_SUCCESS;
}
XrResult XRAPI_CALL enumComponents(XrSpace, uint32_t, uint32_t* n, XrSpaceComponentTypeFB*) { *n = 0; return XR_SUCCESS; }
XrResult XRAPI_CALL querySpaces(XrSession, const XrSpaceQueryInfoBaseHeaderFB* info, XrAsyncRequestIdFB* id) {
  auto* qi = (const XrSpaceQueryInfoFB*)info; *id = ++g_req; Call c; c.id = *id;
  if (qi->filter->type == XR_TYPE_SPACE_UUID_FILTER_INFO_FB) { c.what = "queryUuid"; c.uuid = ((const XrSpaceUuidFilterInfoFB*)qi->filter)->uuids[0]; }
  else if (qi->filter->type == XR_TYPE_SPACE_GROUP_UUID_FILTER_INFO_META) { c.what = "queryGroup"; c.uuid = ((const XrSpaceGroupUuidFilterInfoMETA*)qi->filter)->groupUuid; }
  else assert(false);
  g_calls.push_back(c); return XR_SUCCESS;
}
XrResult XRAPI_CALL retrieveResults(XrSession, XrAsyncRequestIdFB id, XrSpaceQueryResultsFB* res) {
  auto& items = g_results[id]; res->resultCountOutput = (uint32_t)items.size();
  if (res->resultCapacityInput) for (size_t i = 0; i < items.size() && i < res->resultCapacityInput; ++i) res->results[i] = items[i];
  return XR_SUCCESS;
}
XrResult XRAPI_CALL saveSpace(XrSession, const XrSpaceSaveInfoFB* si, XrAsyncRequestIdFB* id) { assert(on(si->space, XR_SPACE_COMPONENT_TYPE_STORABLE_FB)); *id = ++g_req; Call c; c.what = "save"; c.id = *id; c.space = si->space; g_calls.push_back(c); return XR_SUCCESS; }
XrResult XRAPI_CALL eraseSpace(XrSession, const XrSpaceEraseInfoFB* ei, XrAsyncRequestIdFB* id) { assert(on(ei->space, XR_SPACE_COMPONENT_TYPE_STORABLE_FB)); *id = ++g_req; Call c; c.what = "erase"; c.id = *id; c.space = ei->space; g_calls.push_back(c); return XR_SUCCESS; }
XrResult XRAPI_CALL shareSpaces(XrSession, const XrShareSpacesInfoMETA* si, XrAsyncRequestIdFB* id) {
  assert(si->spaceCount == 1 && on(si->spaces[0], XR_SPACE_COMPONENT_TYPE_SHARABLE_FB));
  auto* groups = (const XrShareSpacesRecipientGroupsMETA*)si->recipientInfo; assert(groups->type == XR_TYPE_SHARE_SPACES_RECIPIENT_GROUPS_META && groups->groupCount == 1);
  *id = ++g_req; Call c; c.what = "share"; c.id = *id; c.space = si->spaces[0]; c.uuid = groups->groups[0]; g_calls.push_back(c); return XR_SUCCESS;
}
XrResult XRAPI_CALL startDiscovery(XrSession, const XrColocationDiscoveryStartInfoMETA*, XrAsyncRequestIdFB* id) { *id = ++g_req; Call c; c.what = "startDiscovery"; c.id = *id; g_calls.push_back(c); return XR_SUCCESS; }
XrResult XRAPI_CALL stopDiscovery(XrSession, const XrColocationDiscoveryStopInfoMETA*, XrAsyncRequestIdFB* id) { *id = ++g_req; Call c; c.what = "stopDiscovery"; c.id = *id; g_calls.push_back(c); return XR_SUCCESS; }
XrResult XRAPI_CALL startAdvert(XrSession, const XrColocationAdvertisementStartInfoMETA* ai, XrAsyncRequestIdFB* id) { *id = ++g_req; Call c; c.what = "startAdvert"; c.id = *id; c.payload.assign(ai->buffer, ai->buffer + ai->bufferSize); g_calls.push_back(c); return XR_SUCCESS; }
XrResult XRAPI_CALL stopAdvert(XrSession, const XrColocationAdvertisementStopInfoMETA*, XrAsyncRequestIdFB* id) { *id = ++g_req; Call c; c.what = "stopAdvert"; c.id = *id; g_calls.push_back(c); return XR_SUCCESS; }

// --- the runtime's events ---
template <class T> XrEventDataBuffer event(const T& e) { XrEventDataBuffer b{XR_TYPE_EVENT_DATA_BUFFER}; memcpy(&b, &e, sizeof e); return b; }
XrEventDataBuffer created(XrAsyncRequestIdFB id, XrSpace space, const XrUuid& uuid, XrResult r = XR_SUCCESS) { XrEventDataSpatialAnchorCreateCompleteFB e{XR_TYPE_EVENT_DATA_SPATIAL_ANCHOR_CREATE_COMPLETE_FB}; e.requestId = id; e.result = r; e.space = space; e.uuid = uuid; return event(e); }
XrEventDataBuffer statusSet(const Call& c, bool ok = true) { if (ok) g_enabled[{c.space, c.component}] = true; XrEventDataSpaceSetStatusCompleteFB e{XR_TYPE_EVENT_DATA_SPACE_SET_STATUS_COMPLETE_FB}; e.requestId = c.id; e.result = ok ? XR_SUCCESS : XR_ERROR_RUNTIME_FAILURE; e.space = c.space; e.componentType = (XrSpaceComponentTypeFB)c.component; e.enabled = ok; return event(e); }
XrEventDataBuffer saved(const Call& c, const XrUuid& uuid, bool ok = true) { XrEventDataSpaceSaveCompleteFB e{XR_TYPE_EVENT_DATA_SPACE_SAVE_COMPLETE_FB}; e.requestId = c.id; e.result = ok ? XR_SUCCESS : XR_ERROR_RUNTIME_FAILURE; e.space = c.space; e.uuid = uuid; return event(e); }
XrEventDataBuffer erased(const Call& c, bool ok = true) { XrEventDataSpaceEraseCompleteFB e{XR_TYPE_EVENT_DATA_SPACE_ERASE_COMPLETE_FB}; e.requestId = c.id; e.result = ok ? XR_SUCCESS : XR_ERROR_RUNTIME_FAILURE; e.space = c.space; return event(e); }
XrEventDataBuffer resultsReady(XrAsyncRequestIdFB id) { XrEventDataSpaceQueryResultsAvailableFB e{XR_TYPE_EVENT_DATA_SPACE_QUERY_RESULTS_AVAILABLE_FB}; e.requestId = id; return event(e); }
XrEventDataBuffer queryDone(XrAsyncRequestIdFB id) { XrEventDataSpaceQueryCompleteFB e{XR_TYPE_EVENT_DATA_SPACE_QUERY_COMPLETE_FB}; e.requestId = id; e.result = XR_SUCCESS; return event(e); }
XrEventDataBuffer shared(const Call& c, bool ok = true) { XrEventDataShareSpacesCompleteMETA e{XR_TYPE_EVENT_DATA_SHARE_SPACES_COMPLETE_META}; e.requestId = c.id; e.result = ok ? XR_SUCCESS : XR_ERROR_SPACE_NETWORK_REQUEST_FAILED_FB; return event(e); }
XrEventDataBuffer heard(const XrUuid& group) {
  XrEventDataColocationDiscoveryResultMETA e{XR_TYPE_EVENT_DATA_COLOCATION_DISCOVERY_RESULT_META};
  e.bufferSize = 4 + XR_UUID_SIZE; memcpy(e.buffer, "W2NS", 4); memcpy(e.buffer + 4, group.data, XR_UUID_SIZE); return event(e);
}

const XrSpace kBase = (XrSpace)(uintptr_t)7;
host::AnchorExtensions allExtensions() { host::AnchorExtensions e; e.spatialEntity = e.query = e.storage = e.sharing = e.groupSharing = e.colocation = true; return e; }
XrAnchors::Done done(XrAnchors& a) { XrAnchors::Done d; assert(a.takeDone(d)); return d; }
bool idle(XrAnchors& a) { XrAnchors::Done d; return !a.takeDone(d); }
// one anchor through the runtime's creation, in a slot
int makeAnchor(XrAnchors& a, const XrUuid& uuid, XrSpace* out = nullptr) {
  const float pos[3] = {1, 2, 3}, quat[4] = {0, 0, 0, 1};
  const uint32_t op = a.create(kBase, 0, pos, quat); assert(op);
  XrSpace s = newSpace(); g_enabled[{s, (int)XR_SPACE_COMPONENT_TYPE_LOCATABLE_FB}] = true; g_pose[s] = poseAt(1, 2, 3);
  XrEventDataBuffer ev = created(last("create").id, s, uuid); assert(a.handleEvent(ev));
  XrAnchors::Done d = done(a); assert(d.op == op && d.ok && d.slot >= 0);
  if (out) *out = s;
  return d.slot;
}
}  // namespace

extern "C" {
XRAPI_ATTR XrResult XRAPI_CALL xrGetInstanceProcAddr(XrInstance, const char* name, PFN_xrVoidFunction* fn) {
  struct { const char* n; PFN_xrVoidFunction f; } table[] = {
    {"xrCreateSpatialAnchorFB", (PFN_xrVoidFunction)createAnchor}, {"xrGetSpaceComponentStatusFB", (PFN_xrVoidFunction)getStatus},
    {"xrSetSpaceComponentStatusFB", (PFN_xrVoidFunction)setStatus}, {"xrEnumerateSpaceSupportedComponentsFB", (PFN_xrVoidFunction)enumComponents},
    {"xrQuerySpacesFB", (PFN_xrVoidFunction)querySpaces}, {"xrRetrieveSpaceQueryResultsFB", (PFN_xrVoidFunction)retrieveResults},
    {"xrSaveSpaceFB", (PFN_xrVoidFunction)saveSpace}, {"xrEraseSpaceFB", (PFN_xrVoidFunction)eraseSpace}, {"xrShareSpacesMETA", (PFN_xrVoidFunction)shareSpaces},
    {"xrStartColocationDiscoveryMETA", (PFN_xrVoidFunction)startDiscovery}, {"xrStopColocationDiscoveryMETA", (PFN_xrVoidFunction)stopDiscovery},
    {"xrStartColocationAdvertisementMETA", (PFN_xrVoidFunction)startAdvert}, {"xrStopColocationAdvertisementMETA", (PFN_xrVoidFunction)stopAdvert},
  };
  for (auto& t : table) if (!strcmp(t.n, name)) { *fn = t.f; return XR_SUCCESS; }
  *fn = nullptr; return XR_ERROR_FUNCTION_UNSUPPORTED;
}
XRAPI_ATTR XrResult XRAPI_CALL xrDestroySpace(XrSpace s) { assert(g_live.erase(s) == 1); g_pose.erase(s); return XR_SUCCESS; }
XRAPI_ATTR XrResult XRAPI_CALL xrLocateSpace(XrSpace s, XrSpace base, XrTime, XrSpaceLocation* loc) {
  assert(base == kBase && g_live.count(s));
  auto it = g_pose.find(s); loc->locationFlags = 0;
  if (it != g_pose.end()) { loc->pose = it->second; loc->locationFlags = XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT; }
  return XR_SUCCESS;
}
}

static void testAnchors(const std::string& indexPath) {
  const XrUuid u1 = uuidOf(0x10), u2 = uuidOf(0x40);
  const std::string id1 = host::anchorUuidString(u1.data), id2 = host::anchorUuidString(u2.data);
  uint8_t parsed[16]; assert(host::anchorUuidParse(id1, parsed) && !memcmp(parsed, u1.data, 16) && !host::anchorUuidParse("not-a-uuid", parsed));
  remove(indexPath.c_str());
  {
    XrAnchors a; a.init((XrInstance)(uintptr_t)1, (XrSession)(uintptr_t)2, allExtensions()); a.setIndexPath(indexPath);
    assert(a.supported() && a.persistenceSupported() && a.sharedSupported() && a.persisted().empty());

    // create, locate, lose, release
    XrSpace s1; const int slot = makeAnchor(a, u1, &s1);
    assert(a.uuidOf(slot) == id1);
    a.locate(kBase, 0, 0);
    const float* p = a.poseRecord() + slot * XrAnchors::kPoseStride;
    assert(p[0] == 1 && p[1] == 1 && p[2] == 2 && p[3] == 3 && p[7] == 1);
    g_pose.erase(s1); a.locate(kBase, 0, 16); assert(p[0] == 0);
    g_pose[s1] = poseAt(4, 5, 6); a.locate(kBase, 0, 32); assert(p[0] == 1 && p[1] == 4);

    // a failed creation, and events that are not this module's
    const float pos[3] = {0, 0, 0}, quat[4] = {0, 0, 0, 1};
    const uint32_t bad = a.create(kBase, 0, pos, quat);
    XrEventDataBuffer ev = created(last("create").id, XR_NULL_HANDLE, u2, XR_ERROR_RUNTIME_FAILURE); assert(a.handleEvent(ev));
    XrAnchors::Done d = done(a); assert(d.op == bad && !d.ok);
    ev = resultsReady(9999); assert(!a.handleEvent(ev));       // the scene's query
    ev = queryDone(9999); assert(!a.handleEvent(ev));
    Call foreign; foreign.id = 9998; foreign.space = (XrSpace)(uintptr_t)55; foreign.component = (int)XR_SPACE_COMPONENT_TYPE_LOCATABLE_FB;
    ev = statusSet(foreign); assert(!a.handleEvent(ev));       // a scene entity's component

    // save: STORABLE is switched on first, then the anchor saved and its UUID listed
    const uint32_t save = a.persist(slot); assert(save && idle(a));
    assert(last("setStatus").component == (int)XR_SPACE_COMPONENT_TYPE_STORABLE_FB && count("save") == 0);
    ev = statusSet(last("setStatus")); assert(a.handleEvent(ev));
    assert(count("save") == 1 && last("save").space == s1 && idle(a));
    ev = saved(last("save"), u1); assert(a.handleEvent(ev));
    d = done(a); assert(d.op == save && d.ok && d.slot == slot);
    assert((a.persisted() == std::vector<std::string>{id1}));
    const uint32_t again = a.persist(slot); d = done(a); assert(d.op == again && d.ok && count("save") == 1);  // listed: nothing to do
    // loaded already: the same slot, no query
    const uint32_t same = a.restore(id1); d = done(a); assert(d.op == same && d.ok && d.slot == slot && count("queryUuid") == 0);

    // the session ends: the handle goes, the saved anchor stays listed; an answer that comes late is let go
    const uint32_t late = a.create(kBase, 0, pos, quat); assert(late);
    const XrAsyncRequestIdFB lateId = last("create").id;
    a.endSession();
    assert(!g_live.count(s1) && a.uuidOf(slot).empty() && idle(a));
    XrSpace orphan = newSpace(); ev = created(lateId, orphan, u2); assert(a.handleEvent(ev));
    assert(!g_live.count(orphan) && idle(a));
    a.destroy();
  }
  assert(g_live.empty());
  {
    // the next launch: the list is read back, the anchor loaded by its UUID
    XrAnchors a; a.init((XrInstance)(uintptr_t)1, (XrSession)(uintptr_t)2, allExtensions()); a.setIndexPath(indexPath);
    assert((a.persisted() == std::vector<std::string>{id1}));
    assert(a.restore("nonsense") == 0);
    const uint32_t op = a.restore(id1); assert(op && idle(a));
    const Call q = last("queryUuid"); assert(!memcmp(q.uuid.data, u1.data, 16));
    XrSpace s = newSpace(); g_pose[s] = poseAt(7, 8, 9);
    g_results[q.id] = {XrSpaceQueryResultFB{s, u1}};
    XrEventDataBuffer ev = resultsReady(q.id); assert(a.handleEvent(ev));
    assert(idle(a));                                             // not until it can be located
    ev = queryDone(q.id); assert(a.handleEvent(ev)); assert(idle(a));
    Call locatable; for (auto& c : g_calls) if (c.what == "setStatus" && c.space == s && c.component == (int)XR_SPACE_COMPONENT_TYPE_LOCATABLE_FB) locatable = c;
    assert(locatable.id);
    ev = statusSet(locatable); assert(a.handleEvent(ev));
    XrAnchors::Done d = done(a); assert(d.op == op && d.ok && a.uuidOf(d.slot) == id1);
    a.locate(kBase, 0, 0); assert(a.poseRecord()[d.slot * XrAnchors::kPoseStride + 1] == 7);
    a.release(d.slot); assert(!g_live.count(s));

    // a saved anchor this place does not have: the request fails, the handle stays
    const uint32_t gone = a.restore(id1); const Call q2 = last("queryUuid");
    ev = queryDone(q2.id); assert(a.handleEvent(ev));
    d = done(a); assert(d.op == gone && !d.ok && a.persisted().size() == 1);

    // erased while not loaded: loaded for the purpose, erased, let go, unlisted
    const uint32_t er = a.erase(id1); const Call q3 = last("queryUuid");
    XrSpace t = newSpace(); g_results[q3.id] = {XrSpaceQueryResultFB{t, u1}};
    ev = resultsReady(q3.id); assert(a.handleEvent(ev)); ev = queryDone(q3.id); assert(a.handleEvent(ev));
    assert(count("erase") == 0 && last("setStatus").space == t && last("setStatus").component == (int)XR_SPACE_COMPONENT_TYPE_STORABLE_FB);
    ev = statusSet(last("setStatus")); assert(a.handleEvent(ev));
    assert(count("erase") == 1 && last("erase").space == t && idle(a));
    ev = erased(last("erase")); assert(a.handleEvent(ev));
    d = done(a); assert(d.op == er && d.ok && d.slot == -1 && a.persisted().empty() && !g_live.count(t));
    a.destroy();
  }
  {
    XrAnchors a; a.init((XrInstance)(uintptr_t)1, (XrSession)(uintptr_t)2, allExtensions()); a.setIndexPath(indexPath);
    assert(a.persisted().empty());                               // the erase reached the file
    // without the storage extension an anchor still works, saving is refused
    host::AnchorExtensions bare; bare.spatialEntity = true;
    XrAnchors b; b.init((XrInstance)(uintptr_t)1, (XrSession)(uintptr_t)2, bare);
    assert(b.supported() && !b.persistenceSupported() && !b.sharedSupported());
    const int slot = makeAnchor(b, u2); assert(b.persist(slot) == 0 && b.restore(id2) == 0);
    const float pos[3] = {0, 0, 0}, quat[4] = {0, 0, 0, 1}; assert(!b.startShared(pos, quat, 0));
    b.destroy(); a.destroy();
  }
  assert(g_live.empty());
  remove(indexPath.c_str());
  printf("anchors: ok\n");
}

// A first headset: nothing heard, so it founds the space at its own origin.
static XrSpace found(XrAnchors& a, double& now, XrUuid* group) {
  const float origin[3] = {0.5f, 0, -0.25f}, quat[4] = {0, 0, 0, 1};
  assert(a.startShared(origin, quat, now) && a.sharedActive() && a.sharedUuid().empty());
  assert(count("startDiscovery") >= 1);
  const int creates = count("create");
  a.locate(kBase, 0, now += 1000); assert(count("create") == creates);       // still listening
  a.locate(kBase, 0, now += 2000); assert(count("create") == creates + 1);   // nobody: founds one
  XrSpace s = newSpace(); g_enabled[{s, (int)XR_SPACE_COMPONENT_TYPE_LOCATABLE_FB}] = true; g_pose[s] = poseAt(0.5f, 0, -0.25f);
  XrEventDataBuffer ev = created(last("create").id, s, uuidOf(0x70)); assert(a.handleEvent(ev));
  // STORABLE and SHARABLE are switched on, then the anchor is shared to the group
  assert(count("share") == 0);
  for (int pass = 0; pass < 2; ++pass) for (size_t i = 0; i < g_calls.size(); ++i) { const Call c = g_calls[i]; if (c.what == "setStatus" && c.space == s && !g_enabled[{s, c.component}]) { ev = statusSet(c); assert(a.handleEvent(ev)); } }
  assert(last("share").space == s);
  *group = last("share").uuid;
  bool moved = true; assert(!a.takeSharedChange(moved) && a.sharedUuid().empty());   // not before the share went through
  return s;
}

static void testShared() {
  double now = 0;
  {
    XrAnchors a; a.init((XrInstance)(uintptr_t)1, (XrSession)(uintptr_t)2, allExtensions());
    XrUuid group; XrSpace s = found(a, now, &group);
    // a share that fails is tried again
    XrEventDataBuffer ev = shared(last("share"), false); assert(a.handleEvent(ev));
    assert(a.sharedUuid().empty());
    a.locate(kBase, 0, now += 1000); assert(count("share") == 1);
    a.locate(kBase, 0, now += 5000); assert(count("share") == 2);
    ev = shared(last("share")); assert(a.handleEvent(ev));
    bool moved = true; assert(a.takeSharedChange(moved) && !moved && !a.takeSharedChange(moved));  // founded: the origin stays
    assert(a.sharedUuid() == host::anchorUuidString(group.data));
    const Call ad = last("startAdvert");
    assert(ad.payload.size() == 20 && !memcmp(ad.payload.data(), "W2NS", 4) && !memcmp(ad.payload.data() + 4, group.data, 16));
    // the space's pose: the anchor's position and heading, levelled
    XrPosef tilted = poseAt(0.5f, 0, -0.25f); const float h = 0.70710678f;
    tilted.orientation = {0.1f * h, h, 0, h}; g_pose[s] = tilted;
    a.locate(kBase, 0, now += 16);
    const float* p = a.poseRecord() + XrAnchors::kSharedSlot * XrAnchors::kPoseStride;
    assert(p[0] == 1 && p[1] == 0.5f && p[3] == -0.25f && p[4] == 0 && p[6] == 0 && p[5] > 0.69f && p[5] < 0.72f && p[7] > 0.69f);

    // its own group heard back, and a higher one: nothing changes
    const int queries = count("queryGroup");
    ev = heard(group); assert(a.handleEvent(ev));
    XrUuid higher = group; for (auto& b : higher.data) b = 0xff;
    ev = heard(higher); assert(a.handleEvent(ev));
    assert(count("queryGroup") == queries);

    // a lower one: this headset gives way. Its space stays until the other's anchor is located here.
    XrUuid lower{}; lower.data[15] = 1;
    ev = heard(lower); assert(a.handleEvent(ev));
    const Call q = last("queryGroup"); assert(!memcmp(q.uuid.data, lower.data, 16));
    XrSpace other = newSpace(); g_enabled[{other, (int)XR_SPACE_COMPONENT_TYPE_LOCATABLE_FB}] = true;
    g_results[q.id] = {XrSpaceQueryResultFB{other, uuidOf(0x90)}};
    ev = resultsReady(q.id); assert(a.handleEvent(ev)); ev = queryDone(q.id); assert(a.handleEvent(ev));
    a.locate(kBase, 0, now += 16);
    assert(a.sharedUuid() == host::anchorUuidString(group.data) && !a.takeSharedChange(moved));
    g_pose[other] = poseAt(3, 0, 4);
    a.locate(kBase, 0, now += 16);
    assert(a.takeSharedChange(moved) && moved && a.sharedUuid() == host::anchorUuidString(lower.data));
    assert(!g_live.count(s) && g_live.count(other));
    assert(count("stopAdvert") == 1);
    a.locate(kBase, 0, now += 1000);
    assert(!memcmp(last("startAdvert").payload.data() + 4, lower.data, 16) && p[0] == 1 && p[1] == 3 && p[3] == 4);

    a.endSession();
    assert(!a.sharedActive() && a.sharedUuid().empty() && g_live.empty() && p[0] == 0);
    assert(count("stopDiscovery") == 1 && count("stopAdvert") == 2);
    a.destroy();
  }
  g_calls.clear(); g_results.clear(); g_enabled.clear();
  {
    // a second headset: it hears the space while listening, loads its anchor and joins
    XrAnchors a; a.init((XrInstance)(uintptr_t)1, (XrSession)(uintptr_t)2, allExtensions());
    const float origin[3] = {0, 0, 0}, quat[4] = {0, 0, 0, 1};
    const XrUuid room = uuidOf(0x20);
    assert(a.startShared(origin, quat, now));
    a.locate(kBase, 0, now += 500);
    XrEventDataBuffer ev = heard(room); assert(a.handleEvent(ev));
    const Call q = last("queryGroup");
    a.locate(kBase, 0, now += 5000); assert(count("create") == 0);              // it does not found one while loading
    XrSpace s = newSpace(); g_pose[s] = poseAt(-1, 0, 2);
    g_results[q.id] = {XrSpaceQueryResultFB{s, uuidOf(0x90)}};
    ev = resultsReady(q.id); assert(a.handleEvent(ev)); ev = queryDone(q.id); assert(a.handleEvent(ev));
    a.locate(kBase, 0, now += 16);
    bool moved = false; assert(!a.takeSharedChange(moved));                       // LOCATABLE is still being switched on
    ev = statusSet(last("setStatus")); assert(a.handleEvent(ev));
    a.locate(kBase, 0, now += 16);
    assert(a.takeSharedChange(moved) && moved && a.sharedUuid() == host::anchorUuidString(room.data));
    assert(!memcmp(last("startAdvert").payload.data() + 4, room.data, 16) && count("share") == 0);
    a.stopShared(); assert(g_live.empty());

    // a space whose anchor cannot be loaded here is passed over: the headset founds its own, and does not try
    // that one again for a while
    assert(a.startShared(origin, quat, now));
    a.locate(kBase, 0, now += 100);
    ev = heard(room); assert(a.handleEvent(ev));
    const Call q2 = last("queryGroup");
    ev = queryDone(q2.id); assert(a.handleEvent(ev));                              // nothing shared to it could be loaded
    const int queries = count("queryGroup");
    ev = heard(room); assert(a.handleEvent(ev)); assert(count("queryGroup") == queries);
    a.locate(kBase, 0, now += 3000); assert(count("create") == 1);
    a.endSession(); a.destroy();
  }
  assert(g_live.empty());
  printf("shared space: ok\n");
}

int main(int argc, char** argv) {
  testAnchors(argc > 1 ? argv[1] : "anchors_test_index.txt");
  testShared();
  return 0;
}
