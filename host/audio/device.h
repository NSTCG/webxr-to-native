#pragma once
// AudioContext over Oboe/AAudio: the graph lives on the stream's callback
// thread; host edits travel over a lock-free Command ring and are applied at
// quantum boundaries; a ring of rendered frames bridges the 128-frame quantum
// and whatever frame count the device asks for. Android (Oboe), and the
// experimental emulated-headset hosts: CoreAudio (mac: the default output unit,
// ios: remote I/O), WASAPI shared mode (win: an event-driven render thread), the PulseAudio client API (linux:
// a threaded mainloop's write callback; PipeWire serves the same API through pipewire-pulse).
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>
#include "audio/backoff.h"
#include "audio/context.h"

#ifdef __ANDROID__
#include <oboe/Oboe.h>
#endif

namespace host {
namespace audio {

#ifdef __ANDROID__
class RealtimeContext;
// Oboe's callbacks for ONE stream, held by that stream through Oboe's shared_ptr API: the error callback runs on a
// thread of Oboe's own that can outlive the stream's close and the context, so it reaches the context only while
// `owner` is set, under `mu`; the context clears it when it lets the stream go (close, a reopen).
struct OboeCallbacks : oboe::AudioStreamDataCallback, oboe::AudioStreamErrorCallback {
  std::mutex mu;
  std::atomic<RealtimeContext*> owner{nullptr};  // cleared under mu; the data callback reads it without (set before the stream starts, cleared after it closed)
  oboe::DataCallbackResult onAudioReady(oboe::AudioStream* stream, void* audioData, int32_t numFrames) override;
  void onErrorAfterClose(oboe::AudioStream* stream, oboe::Result error) override;
  void detach() { std::lock_guard<std::mutex> l(mu); owner.store(nullptr); }
};
#endif

class RealtimeContext : public ContextBase {
 public:
  // Opens the device stream and starts it. Without a device (open failed, or lost later: a route change, a
  // disconnect) the context still exists and still applies the page's edits on the host thread; tick() reopens
  // the stream with backoff (50 ms doubling to 2 s) until it succeeds or the context closes, and starts it if the
  // page wants it running. Time stands still meanwhile.
  static RealtimeContext* create(uint32_t chunkSize, double preferredRate = 0);
  ~RealtimeContext() override;
  bool issue(const Command& c) override;
  bool resume() override;
  bool suspend() override;
  bool running() const override { return wantRunning_ && !closed_; }  // what the page asked for; the device may be back later
  bool hasDevice() const { return hasDevice_; }
  void tick() override;
  void close();
  uint32_t droppedCommands() const { return dropped_; }
  // iOS: the system stopped every output unit (a call, Siri, an alarm) and the interruption is over: the
  // contexts that were running start again (ios/main.mm, on the host thread); not the paused ones.
  static void resumeAfterInterruption();
  // The platform hides the page (vision: the person left the immersive space): the running contexts' output units
  // stop, their state untouched (the page's AudioContexts still run: their commands apply on the host thread
  // meanwhile, issue()), until resumeOutput(). Both on the host thread.
  static void pauseOutput();
  static void resumeOutput();

#ifdef __ANDROID__
  oboe::DataCallbackResult onAudioReady(void* audioData, int32_t numFrames);  // OboeCallbacks
  void onStreamError(oboe::Result error);
#endif
  // The callback body, device-agnostic (tests may drive it): renders into interleaved stereo.
  void renderInto(float* interleaved, int32_t numFrames);

 private:
  RealtimeContext(double rate, uint32_t chunkSize);
  bool openStream(double preferredRate);
  void dropStream();  // the device went away: let the dead stream go before a reopen
  Ring<Command> cmds_;
  static constexpr uint32_t RING_FRAMES = 4096;  // power of two
  float ring_[RING_FRAMES * MAX_CH]; uint32_t ringR_ = 0, ringW_ = 0;
  std::atomic<bool> running_{false}, needReopen_{false}, paused_{false};
  std::atomic<int> inRender_{0};  // Android: the Oboe callback is inside the graph (pauseOutput waits it out)
  bool hasDevice_ = false, closed_ = false, wantRunning_ = true; uint32_t dropped_ = 0; double preferredRate_ = 0;
  Backoff backoff_; std::chrono::steady_clock::time_point reopenAt_{};
#ifdef __ANDROID__
  std::shared_ptr<oboe::AudioStream> stream_;
  std::shared_ptr<OboeCallbacks> callbacks_;  // the current stream's
#elif defined(__APPLE__)
  void* unit_ = nullptr;  // AudioComponentInstance (the default output unit)
#elif defined(_WIN32)
  void renderThread();
  void closeWasapi();
  void* client_ = nullptr; void* render_ = nullptr; void* event_ = nullptr;  // IAudioClient, IAudioRenderClient, HANDLE
  uint32_t bufferFrames_ = 0;
  std::thread thread_; std::atomic<bool> threadStop_{false};
#elif defined(__linux__)
  void closePulse();
  void corkPulse(bool cork);
  void pulseWrite(size_t bytes);  // the stream's write callback (mainloop thread, its lock held)
  void* paLoop_ = nullptr; void* paCtx_ = nullptr; void* paStream_ = nullptr;  // pa_threaded_mainloop, pa_context, pa_stream
#endif
};

}  // namespace audio
}  // namespace host
