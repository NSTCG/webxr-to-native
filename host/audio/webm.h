#pragma once
// WebM / Matroska demuxing: audio tracks for decodeAudioData and video tracks for <video> playback. The file's
// first audio and/or video track, its codec setup and its packets in file order. Segments and clusters of unknown
// size (MediaRecorder's live WebM) are read through to the end of the file. Pointers alias the caller's bytes.
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace host {
namespace audio {

struct Packet { const uint8_t* data; uint32_t len; int64_t discardNs; };

struct WebmAudio {
  std::string codec;                  // the track's CodecID: "A_OPUS", "A_VORBIS", ...
  const uint8_t* priv = nullptr;      // CodecPrivate (OpusHead; Vorbis's three headers, Xiph-laced)
  size_t privLen = 0;
  double rate = 0;                    // Audio/SamplingFrequency
  int channels = 0;                   // Audio/Channels
  uint64_t codecDelayNs = 0;          // TrackEntry/CodecDelay
  std::vector<Packet> packets;
};

struct WebmVideo {
  std::string codec;                  // "V_VP9", "V_VP8", ...
  uint32_t width = 0;
  uint32_t height = 0;
  const uint8_t* priv = nullptr;
  size_t privLen = 0;
  double defaultDurationNs = 0;       // TrackEntry/DefaultDuration (ns per frame, 0 if absent)
  std::vector<Packet> packets;
  // Block timestamps relative to cluster, in nanoseconds; parallel to packets.
  std::vector<int64_t> timestampsNs;
};

// Demux a WebM/Matroska file. Either output pointer may be null to skip that track type.
// Returns false with *err set when the requested track(s) are absent or malformed.
bool demuxWebm(const uint8_t* bytes, size_t len, WebmAudio* audio, WebmVideo* video, std::string* err);

// Legacy audio-only overload (backward compatibility with decodeAudio).
inline bool demuxWebm(const uint8_t* bytes, size_t len, WebmAudio* out, std::string* err) {
  return demuxWebm(bytes, len, out, nullptr, err);
}

}  // namespace audio
}  // namespace host
