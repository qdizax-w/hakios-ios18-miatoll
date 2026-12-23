/* h264_core.h: OpenH264 behind three functions: NV12 pictures in, length-prefixed NAL units (as in a .mov) out. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct h264_core;

struct h264_setup {
	int             width, height;          /* even */
	int             bitrate;                /* bits a second */
	float           fps;
	int             key_interval;           /* frames */
	int             threads;
	bool            full_range;             /* 420f, not 420v */
};

struct h264_picture {
	const uint8_t * y;
	const uint8_t * cbcr;
	size_t          y_stride, cbcr_stride;
};

struct h264_output {
	uint8_t *       bytes;                  /* malloc()ed, the caller's; NULL: the picture was left out */
	size_t          length;
	bool            key;
	const uint8_t * avcc;                   /* the 'avcC' of the stream (the core's own), once a key frame was made */
	size_t          avcc_length;
	bool            avcc_new;               /* ...and it is another one than before */
};

struct h264_core *      h264_core_make(const struct h264_setup *setup);
bool                    h264_core_encode(struct h264_core *core, const struct h264_picture *picture, int64_t milliseconds, bool force_key,
    struct h264_output *out);
void                    h264_core_free(struct h264_core *core);
