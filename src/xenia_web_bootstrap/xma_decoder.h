#pragma once

#include <cstdint>

// Audio of the browser core: the XMA hardware decoder (Xenia apu/xma_context)
// and the sound the title submits (Xenia apu/audio_driver), which the page
// plays (render360-audio.mjs).
namespace render360::xenia_web {

constexpr uint32_t kXmaContextCount = 320;
constexpr uint32_t kXmaContextBytes = 64;

// Does the work the title kicked context `index` for: decodes from its input
// buffers into its output ring until one of them runs out. `context` is the
// guest address of its XMA_CONTEXT_DATA.
void XmaDecodeContext(uint32_t index, uint32_t context);
// Forgets the stream a context was playing (new sound, cleared, released).
void XmaResetContext(uint32_t index);
void XmaResetAll();

// XAudioSubmitRenderDriverFrame: 256 samples of six planar big-endian float
// channels at 48 kHz (front left, front right, center, low frequency, back
// left, back right), mixed to stereo.
void AudioSubmitFrame(uint32_t client, uint32_t samples);
void AudioRemoveClient(uint32_t client);
void AudioOutputReset();

}  // namespace render360::xenia_web
