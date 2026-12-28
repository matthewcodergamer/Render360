#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// One XMA stream decoder: FFmpeg's `xmaframes` decoder (Xenia's FFmpeg fork)
// without the rest of libavcodec around it.
typedef struct R360XmaDecoder R360XmaDecoder;

enum { kR360XmaSamplesPerFrame = 512 };

// `channels` is 1 or 2. Null when out of memory.
R360XmaDecoder* r360xma_open(int sample_rate, int channels);
void r360xma_close(R360XmaDecoder* decoder);
// Forgets the previous frame (its second half is mixed into the next one).
void r360xma_flush(R360XmaDecoder* decoder);
// Decodes one frame. `packet` starts with the padding byte xmaframes expects
// and is followed by at least 64 zero bytes. Writes 512 samples per channel
// (about [-1, 1]) and returns 0, or returns a negative FFmpeg error code.
int r360xma_decode(R360XmaDecoder* decoder, uint8_t* packet, int packet_bytes,
                   float* out[2]);

#ifdef __cplusplus
}
#endif
