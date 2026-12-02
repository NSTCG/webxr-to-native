#include "audio/context.h"
#include <algorithm>
#include <cstring>

namespace host {
namespace audio {

ContextBase::ContextBase(double rate, int outChannels, uint32_t chunkSize, uint32_t msgCapacityPow2, bool realtime)
    : graph_(new Graph(rate, outChannels, chunkSize, msgCapacityPow2)), chunkSize_(chunkSize), realtime_(realtime) {}
ContextBase::~ContextBase() {
  // What the graph gave back and nobody drained (curves, stores, buffers): freed before the graph goes.
  Msg m;
  while (graph_ && graph_->msgs().pop(m)) {
    if (m.type == Msg::ReleaseBuffer && m.ptr) ((AudioBufferData*)m.ptr)->unref();
    else if (m.type == Msg::ReleaseExt && m.ptr) ((Shared*)m.ptr)->unref();
    else if (m.type == Msg::ReleaseEvents) { storeKey_.erase((EventStore*)m.ptr); delete (EventStore*)m.ptr; }
  }
}

void ContextBase::reserveEvents(uint32_t slot, int param) {
  ParamHost& h = params_[paramKey(slot, param)];
  const uint32_t cap = h.store ? h.store->cap : 0;
  const uint64_t count = h.store ? h.store->count.load(std::memory_order_acquire) : 0;
  const uint32_t applied = h.store ? h.store->applied.load(std::memory_order_acquire) : 0;
  // At most two events per command not yet applied (a ramp brings its implicit SetValue), plus this one's.
  const uint64_t bound = count + 2ull * ((h.issued - applied) + 1);
  if (bound > cap && cap < kMaxEvents) {
    uint32_t nc = std::max(kInitialEvents, cap * 2);
    while (nc < bound * 2 && nc < kMaxEvents) nc *= 2;
    auto* s = new EventStore(std::min(nc, kMaxEvents));
    s->count.store((uint32_t)std::min<uint64_t>(bound, s->cap), std::memory_order_relaxed);  // until the render thread copies the timeline in
    Command c; c.op = Op::SetEvents; c.a = slot; c.param = (int16_t)param; c.ptr = s;
    if (issue(c)) { h.store = s; h.issued = 0; storeKey_[s] = paramKey(slot, param); } else delete s;
  }
  h.issued++;
}
void ContextBase::countEvents(uint32_t slot, int param) {
  auto it = params_.find(paramKey(slot, param));
  if (it != params_.end()) it->second.issued++;
}
void ContextBase::dropParams(uint32_t slot) { for (int p = 0; p < MAX_PARAMS; p++) params_.erase(paramKey(slot, p)); }
uint32_t ContextBase::eventCapacity(uint32_t slot, int param) const {
  auto it = params_.find(paramKey(slot, param));
  return it == params_.end() || !it->second.store ? 0 : it->second.store->cap;
}
void ContextBase::scheduleCurve(uint32_t slot, int param, const float* values, uint32_t count, double time, double duration) {
  if (!values || count < 2) return;
  auto* curve = new Curve(count);
  memcpy(curve->v, values, (size_t)count * sizeof(float));
  reserveEvents(slot, param);
  Command c; c.op = Op::ScheduleCurve; c.a = slot; c.param = (int16_t)param; c.ptr = curve; c.t = time; c.v = duration;
  if (!issue(c)) curve->unref();
}

void ContextBase::initDestination() {
  allocSlot();  // slot 0
  Command c; c.op = Op::CreateNode; c.a = 0; c.kind = (uint8_t)Kind::Destination; issue(c);
  kinds_.assign(1, Kind::Destination);
  nextSlot_ = 1;
}

uint32_t ContextBase::allocSlot() {
  if (!free_.empty()) { uint32_t s = free_.back(); free_.pop_back(); return s; }
  if (nextSlot_ >= capacity_) {
    // A new chunk of nodes (and four edges per node), constructed here and handed over.
    Node* nodes = new Node[chunkSize_];
    Command c; c.op = Op::AddNodeChunk; c.ptr = nodes; c.count = chunkSize_;
    if (!issue(c)) { delete[] nodes; return NONE; }
    Edge* edges = new Edge[chunkSize_ * 4];
    Command e; e.op = Op::AddEdgeChunk; e.ptr = edges; e.count = chunkSize_ * 4;
    if (!issue(e)) delete[] edges;
    capacity_ += chunkSize_;
  }
  return nextSlot_++;
}

uint32_t ContextBase::createNode(Kind kind) {
  uint32_t slot = allocSlot();
  if (slot == NONE) return NONE;
  Command c; c.op = Op::CreateNode; c.a = slot; c.kind = (uint8_t)kind;
  if (!issue(c)) { free_.push_back(slot); return NONE; }
  if (slot >= kinds_.size()) kinds_.resize(slot + 1, Kind::None);
  kinds_[slot] = kind;
  return slot;
}

void ContextBase::setProp(uint32_t slot, Prop p, double v) {
  if (p == P_PanningModel && v == 1 && kindOf(slot) == Kind::Panner) {
    if (slot >= hrtf_.size()) hrtf_.resize(slot + 1, 0);
    if (!hrtf_[slot]) { auto* st = new HrtfState(); setExt(slot, st); st->unref(); hrtf_[slot] = 1; }
  }
  Command c; c.op = Op::SetProp; c.a = slot; c.prop = (uint8_t)p; c.v = v; issue(c);
}

void ContextBase::drain(const std::function<void(const Msg&)>& on) {
  Msg m;
  while (graph_->msgs().pop(m)) {
    switch (m.type) {
      case Msg::Ended: on(m); break;
      case Msg::Freed: if (m.slot != 0) { free_.push_back(m.slot); if (m.slot < kinds_.size()) kinds_[m.slot] = Kind::None; if (m.slot < hrtf_.size()) hrtf_[m.slot] = 0; dropParams(m.slot); } on(m); break;
      case Msg::ReleaseBuffer: if (m.ptr) ((AudioBufferData*)m.ptr)->unref(); break;
      case Msg::ReleaseExt: if (m.ptr) ((Shared*)m.ptr)->unref(); break;
      case Msg::ReleaseEvents: {
        // Old after a swap, or the current one of a freed node: no param here points at it any more.
        auto* st = (EventStore*)m.ptr;
        if (auto k = storeKey_.find(st); k != storeKey_.end()) {
          if (auto p = params_.find(k->second); p != params_.end() && p->second.store == st) { p->second.store = nullptr; p->second.issued = 0; }
          storeKey_.erase(k);
        }
        delete st; break;
      }
    }
  }
}

}  // namespace audio
}  // namespace host
