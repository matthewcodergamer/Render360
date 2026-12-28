// FFmpeg configuration of the XMA decoder build (../xma_ffmpeg.c): Xenia's
// generated configuration (--disable-everything --enable-decoder=xmaframes)
// with every CPU-specific path turned off, for wasm32 and native builds alike.
#ifndef R360_FFMPEG_CONFIG_H
#define R360_FFMPEG_CONFIG_H
#include "config_android_aarch64.h"
#undef ARCH_AARCH64
#define ARCH_AARCH64 0
#undef HAVE_ARMV8
#define HAVE_ARMV8 0
#undef HAVE_NEON
#define HAVE_NEON 0
#undef HAVE_VFP
#define HAVE_VFP 0
#undef HAVE_ARMV8_EXTERNAL
#define HAVE_ARMV8_EXTERNAL 0
#undef HAVE_NEON_EXTERNAL
#define HAVE_NEON_EXTERNAL 0
#undef HAVE_VFP_EXTERNAL
#define HAVE_VFP_EXTERNAL 0
#undef HAVE_ARMV8_INLINE
#define HAVE_ARMV8_INLINE 0
#undef HAVE_NEON_INLINE
#define HAVE_NEON_INLINE 0
#undef HAVE_VFP_INLINE
#define HAVE_VFP_INLINE 0
#undef HAVE_INLINE_ASM
#define HAVE_INLINE_ASM 0
#undef HAVE_PTHREADS
#define HAVE_PTHREADS 0
#undef HAVE_THREADS
#define HAVE_THREADS 0
#undef HAVE_MALLOC_H
#define HAVE_MALLOC_H 0
#undef HAVE_MEMALIGN
#define HAVE_MEMALIGN 0
#endif
