#include "xma_decoder.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <deque>
#include <memory>

#include "sparse_guest_memory.h"
#include "xma_ffmpeg.h"

#if defined(__wasm__)
#define R360_AUDIO_EXPORT(name) __attribute__((used, export_name(name)))
#else
#define R360_AUDIO_EXPORT(name) __attribute__((used))
#endif

extern "C" uint32_t r360_kernel_gpu_address_to_virtual(uint32_t address);

namespace render360::xenia_web {
namespace {

constexpr uint32_t kPacketBytes = 2048, kPacketBits = kPacketBytes * 8, kPacketHeaderBits = 32;
constexpr uint32_t kFrameSamples = 512, kSubframeSamples = 128, kSubframes = 4;
constexpr uint32_t kBlockBytes = 256;  // one subframe of one channel
constexpr uint32_t kMaxFrameBits = 0x7FFF, kLengthBits = 15;

// XMA_CONTEXT_DATA (Xenia apu/xma_context.h): 16 big-endian dwords, fields
// numbered from the least significant bit.
struct ContextData {
  uint32_t dword[16];

  uint32_t Get(uint32_t index, uint32_t shift, uint32_t bits) const {
    return (dword[index] >> shift) & ((1u << bits) - 1u);
  }
  void Set(uint32_t index, uint32_t shift, uint32_t bits, uint32_t value) {
    const uint32_t mask = ((1u << bits) - 1u) << shift;
    dword[index] = (dword[index] & ~mask) | ((value << shift) & mask);
  }
  uint32_t input_packets(uint32_t buffer) const { return Get(buffer, 0, 12); }
  uint32_t input_pointer(uint32_t buffer) const { return dword[5 + buffer]; }
  bool input_valid(uint32_t buffer) const { return Get(0, 20 + buffer, 1); }
  void set_input_valid(uint32_t buffer, bool v) { Set(0, 20 + buffer, 1, v); }
  uint32_t loop_count() const { return Get(0, 12, 8); }
  void set_loop_count(uint32_t v) { Set(0, 12, 8, v); }
  uint32_t output_blocks() const { return Get(0, 22, 5); }
  uint32_t output_write() const { return Get(0, 27, 5); }
  void set_output_write(uint32_t v) { Set(0, 27, 5, v); }
  uint32_t loop_subframe_end() const { return Get(1, 14, 3); }
  uint32_t loop_subframe_skip() const { return Get(1, 17, 3); }
  uint32_t sample_rate() const {
    constexpr uint32_t kRates[4] = {24000, 32000, 44100, 48000};
    return kRates[Get(1, 27, 2)];
  }
  bool stereo() const { return Get(1, 29, 1); }
  bool output_valid() const { return Get(1, 31, 1); }
  void set_output_valid(bool v) { Set(1, 31, 1, v); }
  uint32_t read_offset() const { return Get(2, 0, 26); }
  void set_read_offset(uint32_t v) { Set(2, 0, 26, v); }
  uint32_t loop_start() const { return Get(3, 0, 26); }
  uint32_t loop_end() const { return Get(4, 0, 26); }
  uint32_t current_buffer() const { return Get(4, 31, 1); }
  void set_current_buffer(uint32_t v) { Set(4, 31, 1, v); }
  uint32_t output_pointer() const { return dword[7]; }
  uint32_t output_read() const { return Get(9, 0, 5); }
};

// Context pointers are physical addresses; a title that passed a virtual one
// (which the hardware could not read) gets that memory.
uint32_t BufferAddress(uint32_t address) {
  return address < 0x20000000u ? r360_kernel_gpu_address_to_virtual(address) : address;
}
bool ReadPhysical(uint32_t address, void* out, uint32_t size) {
  return ReadSparseGuestMemory(BufferAddress(address), out, size);
}
bool WritePhysical(uint32_t address, const void* data, uint32_t size) {
  return WriteSparseGuestMemory(BufferAddress(address), data, size);
}
uint32_t Swap32(uint32_t v) { return __builtin_bswap32(v); }

// Appends `count` bits of `from` (starting at bit `at`) to `to` at `*have`.
void AppendBits(uint8_t* to, uint32_t* have, const uint8_t* from, uint32_t at, uint32_t count) {
  while (count) {
    const uint32_t to_shift = *have & 7u, from_shift = at & 7u;
    const uint32_t n = std::min({8u - to_shift, 8u - from_shift, count});
    const uint32_t bits = (uint32_t(from[at >> 3]) >> (8u - from_shift - n)) & ((1u << n) - 1u);
    to[*have >> 3] |= uint8_t(bits << (8u - to_shift - n));
    *have += n;
    at += n;
    count -= n;
  }
}

uint32_t g_xma_frames = 0, g_xma_errors = 0, g_xma_last_error = 0;

class XmaStream {
 public:
  ~XmaStream() { r360xma_close(decoder_); }

  void Decode(ContextData& data) {
    const uint32_t channels = data.stereo() ? 2u : 1u;
    if (data.read_offset() != stored_offset_ || data.current_buffer() != stored_buffer_ ||
        pcm_channels_ != channels) {
      // The title moved the context to other data since the last kick.
      DropSplit();
      subframe_ = subframe_end_ = skip_subframes_ = 0;
      if (decoder_) r360xma_flush(decoder_);
    }
    if (data.output_valid() && !data.input_valid(0) && !data.input_valid(1) && subframe_ >= subframe_end_) {
      data.set_output_valid(false);
      return;
    }
    const uint32_t blocks = data.output_blocks();
    if (!data.output_valid() || !blocks) return;
    uint32_t write = data.output_write() % blocks;
    const uint32_t read = data.output_read() % blocks;
    // Equal offsets are an empty ring: a full one is marked not valid.
    uint32_t room = write == read ? blocks : (read + blocks - write) % blocks;
    bool wrote = false;
    while (true) {
      if (subframe_ < subframe_end_) {
        if (room < channels) break;
        for (uint32_t c = 0; c < channels; ++c) {
          WritePhysical(data.output_pointer() + write * kBlockBytes,
                        pcm_.data() + (subframe_ * channels + c) * kSubframeSamples, kBlockBytes);
          write = (write + 1u) % blocks;
        }
        room -= channels;
        ++subframe_;
        wrote = true;
        continue;
      }
      if (!DecodeFrame(data, channels)) break;
    }
    data.set_output_write(write);
    // Full. (Only then: the title reads the offsets as an empty ring else.)
    if (wrote && write == read) data.set_output_valid(false);
    stored_offset_ = data.read_offset();
    stored_buffer_ = data.current_buffer();
  }

 private:
  void DropSplit() {
    split_ = false;
    have_bits_ = need_bits_ = skip_packets_ = 0;
  }

  bool LoadPacket(const ContextData& data, uint32_t packet) {
    const uint32_t address = data.input_pointer(data.current_buffer()) + packet * kPacketBytes;
    return ReadPhysical(address, packet_.data(), kPacketBytes);
  }
  // Where the first frame that begins in the loaded packet is (at or beyond
  // the packet's end: none does).
  uint32_t FirstFrame() const {
    return ((uint32_t(packet_[0] & 3u) << 13) | (uint32_t(packet_[1]) << 5) | (packet_[2] >> 3)) +
           kPacketHeaderBits;
  }

  void BeginFrame() {
    std::fill(frame_.begin(), frame_.end(), uint8_t(0));
    have_bits_ = need_bits_ = 0;
  }
  void Take(uint32_t at, uint32_t available) {
    if (!need_bits_) {
      const uint32_t missing = have_bits_ < kLengthBits ? kLengthBits - have_bits_ : 0u;
      const uint32_t n = std::min(missing, available);
      AppendBits(frame_.data() + 1, &have_bits_, packet_.data(), at, n);
      at += n;
      available -= n;
      if (have_bits_ < kLengthBits) return;
      need_bits_ = std::max((uint32_t(frame_[1]) << 7) | (frame_[2] >> 1), kLengthBits);
    }
    const uint32_t n = std::min(need_bits_ - have_bits_, available);
    AppendBits(frame_.data() + 1, &have_bits_, packet_.data(), at, n);
  }

  bool Loop(ContextData& data, bool at_buffer_end) {
    if (!data.loop_count() || data.loop_start() >= data.loop_end() ||
        (!at_buffer_end && data.read_offset() < data.loop_end())) {
      return false;
    }
    data.set_read_offset(data.loop_start());
    if (data.loop_count() < 255u) data.set_loop_count(data.loop_count() - 1u);
    DropSplit();
    skip_subframes_ = std::min(data.loop_subframe_skip(), kSubframes - 1u);
    return true;
  }

  // Continues with the stream's packet after `packet`, whose header says how
  // many packets of other streams lie between. False when that is in a buffer
  // the title has not provided yet.
  bool NextPacket(ContextData& data, uint32_t packet, uint32_t skip) {
    uint32_t next = packet + 1u + skip;
    const uint32_t count = data.input_packets(data.current_buffer());
    if (next < count) {
      data.set_read_offset(next * kPacketBits);
      return true;
    }
    if (!split_ && Loop(data, true)) return true;
    skip_packets_ = next - count;
    data.set_input_valid(data.current_buffer(), false);
    data.set_current_buffer(data.current_buffer() ^ 1u);
    data.set_read_offset(0);
    return data.input_valid(data.current_buffer());
  }

  // Decodes the next frame into pcm_. False when the input has run out.
  bool DecodeFrame(ContextData& data, uint32_t channels) {
    for (uint32_t guard = 0; guard < 0x4000u; ++guard) {
      if (!data.input_valid(data.current_buffer())) {
        if (!data.input_valid(data.current_buffer() ^ 1u)) return false;
        data.set_current_buffer(data.current_buffer() ^ 1u);
      }
      const uint32_t count = data.input_packets(data.current_buffer());
      uint32_t play_subframes = kSubframes;
      if (split_) play_subframes = split_subframes_;
      if (!split_ && !skip_packets_ && data.loop_count() && data.loop_start() < data.loop_end() &&
          data.read_offset() >= data.loop_end()) {
        // The loop ends some subframes into the frame at loop_end.
        const uint32_t tail = std::min(data.loop_subframe_end(), kSubframes);
        if (data.read_offset() != data.loop_end() || !tail) {
          Loop(data, false);
          continue;
        }
        play_subframes = tail;
      }
      if (skip_packets_) {
        const uint32_t skip = skip_packets_ - 1u;
        skip_packets_ = 0;
        const uint32_t before = data.read_offset() / kPacketBits;
        if (!NextPacket(data, before, skip)) return false;
        continue;
      }
      const uint32_t packet = data.read_offset() / kPacketBits;
      uint32_t at = data.read_offset() % kPacketBits;
      if (packet >= count || !LoadPacket(data, packet)) {
        if (!NextPacket(data, std::max(packet, count ? count - 1u : 0u), 0)) return false;
        continue;
      }
      const uint32_t first = FirstFrame(), skip = packet_[3];
      bool more = false;
      if (split_) {
        // The rest of a frame that began in an earlier packet.
        const uint32_t end = std::min(first, kPacketBits);
        Take(kPacketHeaderBits, end - kPacketHeaderBits);
        if (!need_bits_ || have_bits_ < need_bits_) {
          if (first < kPacketBits) {
            // This packet does not continue it: start over at its first frame.
            DropSplit();
            data.set_read_offset(packet * kPacketBits + first);
            continue;
          }
          if (!NextPacket(data, packet, skip)) return false;
          continue;
        }
        split_ = false;
        at = first;
        more = first < kPacketBits;
      } else {
        if (at < kPacketHeaderBits) {
          if (first >= kPacketBits) {
            if (!NextPacket(data, packet, skip)) return false;
          } else {
            data.set_read_offset(packet * kPacketBits + first);
          }
          continue;
        }
        BeginFrame();
        Take(at, kPacketBits - at);
        if (need_bits_ == kMaxFrameBits || need_bits_ == kLengthBits) {
          // Padding after the packet's last frame.
          have_bits_ = need_bits_ = 0;
          if (!NextPacket(data, packet, skip)) return false;
          continue;
        }
        if (!need_bits_ || have_bits_ < need_bits_) {
          split_ = true;
          split_subframes_ = play_subframes;
          if (!NextPacket(data, packet, skip)) return false;
          continue;
        }
        // A frame's last bit says whether another one begins in this packet.
        const uint32_t last = need_bits_ - 1u;
        more = (frame_[1 + (last >> 3)] >> (7u - (last & 7u))) & 1u;
        at += need_bits_;
        more = more && at < kPacketBits;
      }
      const bool ok = Synthesize(data, channels);
      have_bits_ = need_bits_ = 0;
      subframe_ = std::min(skip_subframes_, play_subframes);
      subframe_end_ = ok ? play_subframes : 0u;
      skip_subframes_ = 0;
      if (play_subframes < kSubframes) {
        Loop(data, true);
      } else if (more) {
        data.set_read_offset(packet * kPacketBits + at);
      } else {
        NextPacket(data, packet, skip);
      }
      return true;
    }
    return false;
  }

  bool Synthesize(const ContextData& data, uint32_t channels) {
    if (!decoder_ || rate_ != data.sample_rate() || decoder_channels_ != channels) {
      r360xma_close(decoder_);
      rate_ = data.sample_rate();
      decoder_channels_ = channels;
      decoder_ = r360xma_open(int(rate_), int(channels));
      if (!decoder_) return false;
    }
    // One byte of padding information, then the frame's bits.
    const uint32_t bytes = 1u + (need_bits_ + 7u) / 8u;
    const uint32_t padding = (bytes - 1u) * 8u - need_bits_;
    frame_[0] = uint8_t(padding << 2);
    float* planes[2] = {samples_[0].data(), samples_[1].data()};
    const int result = r360xma_decode(decoder_, frame_.data(), int(bytes), planes);
    ++g_xma_frames;
    if (result < 0) {
      ++g_xma_errors;
      g_xma_last_error = uint32_t(result);
      return false;
    }
    pcm_channels_ = channels;
    for (uint32_t c = 0; c < channels; ++c) {
      for (uint32_t i = 0; i < kFrameSamples; ++i) {
        const float v = std::clamp(samples_[c][i], -1.0f, 1.0f) * 32767.0f;
        pcm_[i * channels + c] = __builtin_bswap16(uint16_t(int16_t(std::lrintf(v))));
      }
    }
    return true;
  }

  R360XmaDecoder* decoder_ = nullptr;
  uint32_t rate_ = 0, decoder_channels_ = 0;
  std::array<uint8_t, kPacketBytes> packet_{};
  // Padding byte, frame bits and the zeroes the bit reader may look at.
  std::array<uint8_t, 1 + (kMaxFrameBits + 7) / 8 + 64> frame_{};
  uint32_t have_bits_ = 0, need_bits_ = 0;
  bool split_ = false;
  uint32_t split_subframes_ = kSubframes, skip_packets_ = 0, stored_offset_ = 0, stored_buffer_ = 0;
  std::array<std::array<float, kFrameSamples>, 2> samples_{};
  // The decoded frame, interleaved and big-endian, and what is left to write.
  std::array<uint16_t, kFrameSamples * 2> pcm_{};
  uint32_t pcm_channels_ = 0, subframe_ = 0, subframe_end_ = 0, skip_subframes_ = 0;
};

std::array<std::unique_ptr<XmaStream>, kXmaContextCount> g_streams;

// Stereo output ring the page reads (r360_audio_*): 48 kHz, interleaved.
constexpr uint32_t kFrameChannelSamples = 256, kInputChannels = 6;
constexpr uint32_t kRingFrames = 16384, kMaxClients = 8, kMaxWaitingFrames = 8;
using StereoFrame = std::array<float, kFrameChannelSamples * 2>;
std::array<float, kRingFrames * 2> g_ring{};
uint32_t g_ring_written = 0;  // sample pairs, wrapping at 2^32
float g_peak = 0.0f;
// Frames of clients other than the first, waiting for its next one.
std::array<std::deque<StereoFrame>, kMaxClients> g_waiting;
uint32_t g_clients = 0;  // bit per client that submits

}  // namespace

void XmaDecodeContext(uint32_t index, uint32_t context) {
  if (index >= kXmaContextCount) return;
  ContextData data;
  if (!ReadSparseGuestMemory(context, data.dword, sizeof(data.dword))) return;
  for (uint32_t& word : data.dword) word = Swap32(word);
  auto& stream = g_streams[index];
  if (!stream) stream = std::make_unique<XmaStream>();
  stream->Decode(data);
  for (uint32_t& word : data.dword) word = Swap32(word);
  WriteSparseGuestMemory(context, data.dword, sizeof(data.dword));
}

void XmaResetContext(uint32_t index) {
  if (index < kXmaContextCount) g_streams[index].reset();
}

void XmaResetAll() {
  for (auto& stream : g_streams) stream.reset();
  g_xma_frames = g_xma_errors = g_xma_last_error = 0;
}

void AudioSubmitFrame(uint32_t client, uint32_t samples) {
  if (client >= kMaxClients) return;
  uint32_t planar[kInputChannels * kFrameChannelSamples];
  if (!samples || !ReadSparseGuestMemory(samples, planar, sizeof(planar))) return;
  StereoFrame mixed;
  auto sample = [&](uint32_t channel, uint32_t i) {
    const uint32_t bits = Swap32(planar[channel * kFrameChannelSamples + i]);
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return std::isfinite(value) ? value : 0.0f;
  };
  // Center and surround at -3 dB on both sides.
  constexpr float kSide = 0.70710678f;
  for (uint32_t i = 0; i < kFrameChannelSamples; ++i) {
    const float center = sample(2, i) * kSide;
    mixed[i * 2] = sample(0, i) + center + sample(4, i) * kSide;
    mixed[i * 2 + 1] = sample(1, i) + center + sample(5, i) * kSide;
  }
  g_clients |= 1u << client;
  if (client != uint32_t(__builtin_ctz(g_clients))) {
    auto& waiting = g_waiting[client];
    waiting.push_back(mixed);
    if (waiting.size() > kMaxWaitingFrames) waiting.pop_front();
    return;
  }
  for (auto& waiting : g_waiting) {
    if (waiting.empty()) continue;
    for (uint32_t i = 0; i < mixed.size(); ++i) mixed[i] += waiting.front()[i];
    waiting.pop_front();
  }
  for (float value : mixed) g_peak = std::max(g_peak, std::fabs(value));
  std::copy(mixed.begin(), mixed.end(), g_ring.begin() + (g_ring_written % kRingFrames) * 2);
  g_ring_written += kFrameChannelSamples;
}

void AudioRemoveClient(uint32_t client) {
  if (client >= kMaxClients) return;
  g_clients &= ~(1u << client);
  g_waiting[client].clear();
}

void AudioOutputReset() {
  g_clients = 0;
  for (auto& waiting : g_waiting) waiting.clear();
  g_ring.fill(0.0f);
  g_ring_written = 0;
  g_peak = 0.0f;
}

}  // namespace render360::xenia_web

namespace r360a = render360::xenia_web;
extern "C" {
// Interleaved stereo float samples at 48 kHz; the newest
// r360_audio_ring_frames() sample pairs are kept, at (index % ring frames).
R360_AUDIO_EXPORT("r360_audio_ring")
const float* r360_audio_ring() { return r360a::g_ring.data(); }
R360_AUDIO_EXPORT("r360_audio_ring_frames")
uint32_t r360_audio_ring_frames() { return r360a::kRingFrames; }
// Sample pairs written so far, modulo 2^32.
R360_AUDIO_EXPORT("r360_audio_written")
uint32_t r360_audio_written() { return r360a::g_ring_written; }
// Loudest sample since the last call, in thousandths.
R360_AUDIO_EXPORT("r360_audio_take_peak")
uint32_t r360_audio_take_peak() {
  const uint32_t peak = uint32_t(std::min(r360a::g_peak, 1000.0f) * 1000.0f);
  r360a::g_peak = 0.0f;
  return peak;
}
// 0 XMA frames decoded, 1 frames in error, 2 last FFmpeg error.
R360_AUDIO_EXPORT("r360_xma_stat")
uint32_t r360_xma_stat(uint32_t index) {
  return index == 0 ? r360a::g_xma_frames : index == 1 ? r360a::g_xma_errors : r360a::g_xma_last_error;
}
}
