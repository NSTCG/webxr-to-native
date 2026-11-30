#pragma once
// Camera capture for getUserMedia({ video }) (host.json media.camera): the devices, their tracks and the newest
// frame of each open device as top-down RGBA8.
//
// A device opens with its first live track and closes with its last; a later track on an open device shares what
// is open (its size and rate). The source delivers frames on a thread of its own into a FrameStore; the host
// thread copies the newest one out when the page reads it (texImage2D, drawImage, createImageBitmap of a <video>).
// Sources:
//   Android  the NDK camera API with an AImageReader (camera_ndk.cpp): on a Quest the passthrough cameras, which
//            Horizon OS marks with vendor tags
//   any      host.json debug.cameraPattern: a generated test pattern in place of the cameras (PatternSource), the
//            only source on the hosts without a headset
// A device lost while it is open (the system took it, the app was paused) mutes its tracks and is opened again:
// at once on resume, a second later after a failure. It is back, and its tracks unmute, with the first frame it
// delivers, not with the open: an attempt that opens and is closed again before a frame counts as failed like one
// that does not open, and five such in a row end the tracks. So do more than five losses within a minute of a
// camera that does deliver in between.
//
// Closing a camera for good (its last track stopped) is handed to a thread of its own: on a Quest 3 the NDK's close
// takes 8 to 50 ms, at times over 100, which on the host thread is that many of the page's XR frames missed. An
// open of the same device waits for a close of it still under way. Opening stays on the host thread: 10 to 15 ms
// there, about one frame at 72 Hz. Host thread only, except FrameStore, Source::onFrame and those closes.
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace host {
class Loop;
namespace camera {

struct Size { int w = 0, h = 0; };
// facing: "environment" | "user" | "" (unknown). sizes: what the device captures at, smallest first. fpsRanges:
// the frame rate ranges it offers (min, max), where the platform says.
struct DeviceInfo { std::string id, label, facing; std::vector<Size> sizes; int maxFps = 30; std::vector<std::pair<int, int>> fpsRanges; };
struct Format { int width = 0, height = 0, fps = 0; };
struct TrackInfo { uint32_t id = 0; std::string deviceId, label, facing; Format format; bool muted = false; };
struct FrameInfo { uint32_t seq = 0; int width = 0, height = 0; double timeMs = 0; };

// Thins a camera's images to a slower rate by their timestamps. A target time moves on by one frame's interval
// with every image taken, so a rate that does not divide the camera's comes out right over time: 20 from a camera
// at 30 is two images of every three, 24 is four of every five. (Passing over whatever came too soon after the last
// image taken can only halve, third, ... the camera's rate.)
struct RateLimit {
  int64_t intervalNs = 0, nextNs = 0; bool started = false;
  void set(int fps) { intervalNs = fps > 0 ? 1000000000ll / fps : 0; started = false; }  // 0: every image is taken
  bool take(int64_t tsNs) {
    if (intervalNs <= 0) return true;
    if (!started) { started = true; nextNs = tsNs + intervalNs; return true; }
    // An eighth of an interval of slack: timestamps wobble, and an image a hair early is the one that was due.
    if (tsNs + intervalNs / 8 < nextNs) return false;
    nextNs += intervalNs;
    if (nextNs <= tsNs) nextNs = tsNs + intervalNs;  // the camera stalled: no run of images to catch up
    return true;
  }
};

// The newest frame: written by the capture thread (begin, fill, publish), copied out by the host thread.
class FrameStore {
 public:
  uint8_t* begin(int w, int h);          // the back buffer, w * h * 4 bytes
  void publish(double timeMs);           // it becomes the newest frame
  uint32_t seq() const { return seq_.load(std::memory_order_acquire); }  // 0: no frame yet
  // Copies the newest frame into dst when it fits (cap >= width * height * 4). info is filled either way, so a
  // caller whose buffer was too small knows the size to come back with.
  bool copy(uint8_t* dst, size_t cap, FrameInfo* info);
  void reset();
 private:
  std::mutex mu_;
  std::vector<uint8_t> front_, back_;
  int w_ = 0, h_ = 0, bw_ = 0, bh_ = 0; double time_ = 0;
  std::atomic<uint32_t> seq_{0};
};

class Source {
 public:
  virtual ~Source() = default;
  // Starts capturing as near `want` as the device goes; *actual is what it delivers.
  virtual bool open(const DeviceInfo& dev, const Format& want, Format* actual, std::string* err) = 0;
  virtual void close() = 0;              // no onFrame after it returns; may run on another thread than open did
  FrameStore frames;
  std::atomic<bool> failed{false};       // the device went away
  std::atomic<uint32_t> dropped{0};      // frames passed over to hold the asked rate
  std::function<void()> onFrame;         // capture thread, after a publish
  Loop* loop = nullptr;                  // its clock (Loop::now is safe from any thread)
};

// The platform's cameras (camera_ndk.cpp on Android; none elsewhere).
const char* platformName();
std::vector<DeviceInfo> platformDevices();
std::unique_ptr<Source> platformSource();
// Android: the host is a headset's (the default), where a page's cameras are the passthrough cameras and nothing
// else; false on a phone, whose cameras are all listed.
void platformHeadset(bool on);

// The nearest of `sizes` to w x h (the one with the least area difference; an exact match wins).
Size nearestSize(const std::vector<Size>& sizes, int w, int h);

// The test pattern, frame n, into w * h * 4 bytes. Top eighth: n's low 16 bits as 16 blocks, the highest bit
// leftmost, white for 1 and black for 0. Below: eight bars, left to right white, yellow, cyan, green, magenta,
// red, blue, black, and a grey (128) square an eighth of the height tall that moves right 4 pixels a frame along
// the middle row.
void drawPattern(uint8_t* out, int w, int h, uint32_t n);

class Camera {
 public:
  static Camera& get();
  // pattern: host.json debug.cameraPattern.
  void init(Loop* loop, bool pattern) { loop_ = loop; pattern_ = pattern; }
  const char* platform() const { return pattern_ ? "pattern" : platformName(); }
  std::vector<DeviceInfo> devices();
  // A new live track on `deviceId` ("" or "default": the first device). 0 with *err = "NotFoundError: ..." /
  // "NotReadableError: ..." when there is no such device or it cannot open.
  uint32_t open(const std::string& deviceId, const Format& want, TrackInfo* out, std::string* err);
  void stop(uint32_t id);                // ends the track; a device's last live track closes it
  void release(uint32_t id);             // stop + forget the id
  uint32_t seq(uint32_t id);             // the track's device's newest frame; 0: none (or the track ended)
  bool frame(uint32_t id, uint8_t* dst, size_t cap, FrameInfo* info);
  // "frame" events only while the page watches (a <video> plays a camera): one engine entry a frame otherwise.
  void watch(bool on) { watch_.store(on); }
  void pause();                          // the app left the foreground: the devices close, the tracks mute
  void resume();
  // ("ended", id) | ("mute", id) | ("unmute", id) | ("frame", id), on the loop.
  std::function<void(const char* kind, uint32_t id)> onEvent;
  int live() const { return live_; }
  uint32_t opens() const { return opens_; }
  // How a lost device is opened again (the tests shorten the times, and put a source of their own in the
  // platform's place).
  struct Tuning {
    int retries = 5;                  // reopen attempts in a row that deliver no frame before the tracks end
    double retryMs = 1000;            // between attempts
    double firstFrameMs = 3000;       // an attempt that opened has this long to deliver a frame
    int lossesPerWindow = 5; double lossWindowMs = 60000;  // more losses than this within the window end the tracks too
    double tickMs = 250;
  } tuning;
  std::function<std::unique_ptr<Source>()> sourceFactory;
  uint32_t dropped() const;
  void drain();                          // waits for the closes still under way (tests; a host shutting down)

 private:
  struct Dev {
    DeviceInfo info; std::unique_ptr<Source> src; Format want, format;
    int live = 0, retries = 0; bool muted = false, up = false; double retryAt = 0;
    // reopening: opened again after a loss, its first frame still to come (seq0: the frame number at that open).
    bool reopening = false; uint32_t seq0 = 0; double openedAt = 0;
    int losses = 0; double lossWindowStart = 0;  // losses within the current window
    // What the source's frame callback touches, which may outlive this device by the length of its close: one
    // "frame" event in flight at a time, and none once the device is gone.
    struct Notify { std::atomic<bool> pending{false}, gone{false}; };
    std::shared_ptr<Notify> notify = std::make_shared<Notify>();
  };
  struct Track { std::string dev; bool ended = false; };
  bool start(Dev& d, std::string* err);
  bool lost(Dev& d, const char* why);
  void endDevice(const std::string& key, const char* why);
  void fire(const std::string& key, const char* kind);
  void tick();
  void timer(bool on);
  std::unique_ptr<Source> makeSource();
  Loop* loop_ = nullptr; bool pattern_ = false, paused_ = false;
  std::map<std::string, std::unique_ptr<Dev>> open_;
  std::unordered_map<uint32_t, Track> tracks_;
  uint32_t nextId_ = 1, timer_ = 0, opens_ = 0; int live_ = 0;
  std::atomic<bool> watch_{false};
};

}  // namespace camera
}  // namespace host
