// FFmpeg's XMA (WMA Pro) frame decoder as a single translation unit, so the
// core needs neither libavcodec's registry nor its build system. The sources
// are Xenia's FFmpeg fork (upstream/xenia/third_party/FFmpeg, fetched by
// fetch-xenia.sh), used under the LGPL 2.1 or later; see
// upstream/xenia/third_party/FFmpeg/LICENSE.md.
#include "xma_ffmpeg.h"

#include "libavcodec/bitstream.c"
#include "libavcodec/fft_float.c"
#undef FFT_FLOAT
#undef FFT_FIXED_32
#include "libavcodec/mdct_float.c"
#include "libavcodec/sinewin.c"
// WMA's and WMA Pro's tables share these names.
#define coef0_huffcodes wma_coef0_huffcodes
#define coef0_huffbits wma_coef0_huffbits
#define coef1_huffcodes wma_coef1_huffcodes
#define coef1_huffbits wma_coef1_huffbits
#include "libavcodec/wma.c"
#include "libavcodec/wma_common.c"
#include "libavcodec/wma_freqs.c"
#undef coef0_huffcodes
#undef coef0_huffbits
#undef coef1_huffcodes
#undef coef1_huffbits
#include "libavcodec/wmaprodec.c"
#include "libavutil/float_dsp.c"
#include "libavutil/log2_tab.c"
#include "libavutil/mem.c"
#include "libavutil/reverse.c"

struct R360XmaDecoder {
  AVCodecContext context;
  AVFrame frame;
};

// What the decoder needs from the rest of FFmpeg.
void av_log(void* avcl, int level, const char* fmt, ...) {
  (void)avcl; (void)level; (void)fmt;
}
void avpriv_request_sample(void* avc, const char* msg, ...) {
  (void)avc; (void)msg;
}
// The frame's planes are the caller's (r360xma_decode).
int ff_get_buffer(AVCodecContext* avctx, AVFrame* frame, int flags) {
  (void)avctx; (void)flags;
  return frame->data[0] && frame->nb_samples == kR360XmaSamplesPerFrame ? 0 : AVERROR(EINVAL);
}
// Only the multi-stream container decoders (xma1, xma2), which are not used.
AVFrame* av_frame_alloc(void) { return NULL; }
void av_frame_free(AVFrame** frame) { *frame = NULL; }
void av_frame_unref(AVFrame* frame) { (void)frame; }

R360XmaDecoder* r360xma_open(int sample_rate, int channels) {
  R360XmaDecoder* d = av_mallocz(sizeof(*d));
  if (!d) return NULL;
  d->context.codec_id = AV_CODEC_ID_XMAFRAMES;
  d->context.codec = &ff_xmaframes_decoder;
  d->context.sample_rate = sample_rate;
  d->context.channels = channels;
  d->context.priv_data = av_mallocz(ff_xmaframes_decoder.priv_data_size);
  if (!d->context.priv_data || ff_xmaframes_decoder.init(&d->context) < 0) {
    r360xma_close(d);
    return NULL;
  }
  return d;
}

void r360xma_close(R360XmaDecoder* d) {
  if (!d) return;
  if (d->context.priv_data) ff_xmaframes_decoder.close(&d->context);
  av_freep(&d->context.priv_data);
  av_free(d);
}

void r360xma_flush(R360XmaDecoder* d) { flush(d->context.priv_data); }

int r360xma_decode(R360XmaDecoder* d, uint8_t* packet, int packet_bytes, float* out[2]) {
  AVPacket pkt;
  int got = 0, ret;
  memset(&pkt, 0, sizeof(pkt));
  pkt.data = packet;
  pkt.size = packet_bytes;
  d->frame.data[0] = (uint8_t*)out[0];
  d->frame.data[1] = (uint8_t*)out[1];
  d->frame.extended_data = d->frame.data;
  ret = ff_xmaframes_decoder.decode(&d->context, &d->frame, &got, &pkt);
  if (ret < 0) return ret;
  return got ? 0 : AVERROR_INVALIDDATA;
}
