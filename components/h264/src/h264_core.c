/*
 * h264_core.c: H.264 by Cisco's OpenH264 (BSD-2-Clause; components/h264/tools/build.sh fetches it): constrained baseline, no B
 * frames, a slice a thread, its speed set to the fastest.
 */
#include <stdlib.h>
#include <string.h>
#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#include "codec_api.h"
#include "h264_core.h"

struct h264_core {
	ISVCEncoder *   encoder;
	int             width, height;
	uint8_t *       chroma;                 /* Cb, then Cr */
	uint8_t         avcc[256];
	size_t          avcc_length;
};

void
h264_core_free(struct h264_core *c)
{
	if (c == NULL) {
		return;
	}
	if (c->encoder != NULL) {
		(*c->encoder)->Uninitialize(c->encoder);
		WelsDestroySVCEncoder(c->encoder);
	}
	free(c->chroma);
	free(c);
}

struct h264_core *
h264_core_make(const struct h264_setup *s)
{
	struct h264_core *c;
	SEncParamExt p;
	int format = videoFormatI420, quiet = WELS_LOG_QUIET;

	if (s->width < 16 || s->height < 16 || s->width > 4096 || s->height > 4096 || (s->width & 1) || (s->height & 1)) {
		return NULL;
	}
	c = calloc(1, sizeof(*c));
	if (c == NULL) {
		return NULL;
	}
	c->width = s->width;
	c->height = s->height;
	c->chroma = malloc((size_t)s->width * s->height / 2);
	if (c->chroma == NULL || WelsCreateSVCEncoder(&c->encoder) != 0) {
		c->encoder = NULL;
		h264_core_free(c);
		return NULL;
	}
	(*c->encoder)->SetOption(c->encoder, ENCODER_OPTION_TRACE_LEVEL, &quiet);
	(*c->encoder)->GetDefaultParams(c->encoder, &p);
	p.iUsageType = CAMERA_VIDEO_REAL_TIME;
	p.iPicWidth = s->width;
	p.iPicHeight = s->height;
	p.iTargetBitrate = s->bitrate;
	p.iMaxBitrate = UNSPECIFIED_BIT_RATE;
	p.iRCMode = RC_BITRATE_MODE;
	p.fMaxFrameRate = s->fps;
	p.uiIntraPeriod = (unsigned)(s->key_interval > 0 ? s->key_interval : 30);
	p.iMultipleThreadIdc = (unsigned short)(s->threads > 0 ? s->threads : 1);
	p.iComplexityMode = LOW_COMPLEXITY;
	p.iEntropyCodingModeFlag = 0;
	p.eSpsPpsIdStrategy = CONSTANT_ID;
	p.bEnableFrameSkip = false;             /* (every picture of a film is in it) */
	p.bEnableBackgroundDetection = false;
	p.bEnableSceneChangeDetect = false;
	p.bEnableAdaptiveQuant = false;
	p.iLoopFilterDisableIdc = 2;            /* (each slice's own: the slices are filtered at the same time) */
	p.sSpatialLayers[0].iVideoWidth = s->width;
	p.sSpatialLayers[0].iVideoHeight = s->height;
	p.sSpatialLayers[0].fFrameRate = s->fps;
	p.sSpatialLayers[0].iSpatialBitrate = s->bitrate;
	p.sSpatialLayers[0].iMaxSpatialBitrate = UNSPECIFIED_BIT_RATE;
	p.sSpatialLayers[0].uiProfileIdc = PRO_BASELINE;
	p.sSpatialLayers[0].sSliceArgument.uiSliceMode = SM_FIXEDSLCNUM_SLICE;
	p.sSpatialLayers[0].sSliceArgument.uiSliceNum = p.iMultipleThreadIdc;
	p.sSpatialLayers[0].bVideoSignalTypePresent = true;
	p.sSpatialLayers[0].uiVideoFormat = VF_UNDEF;
	p.sSpatialLayers[0].bFullRange = s->full_range;
	p.sSpatialLayers[0].bColorDescriptionPresent = true;
	p.sSpatialLayers[0].uiColorPrimaries = CP_BT709;
	p.sSpatialLayers[0].uiTransferCharacteristics = TRC_BT709;
	p.sSpatialLayers[0].uiColorMatrix = CM_BT709;
	if ((*c->encoder)->InitializeExt(c->encoder, &p) != 0) {
		h264_core_free(c);
		return NULL;
	}
	(*c->encoder)->SetOption(c->encoder, ENCODER_OPTION_DATAFORMAT, &format);
	return c;
}

static void
split_chroma(struct h264_core *c, const struct h264_picture *in)
{
	int w = c->width / 2, h = c->height / 2;
	uint8_t *u = c->chroma, *v = c->chroma + (size_t)w * h;

	for (int y = 0; y < h; y++, u += w, v += w) {
		const uint8_t *from = in->cbcr + (size_t)y * in->cbcr_stride;
		int x = 0;

#ifdef __ARM_NEON
		for (; x + 16 <= w; x += 16) {
			uint8x16x2_t both = vld2q_u8(from + 2 * x);

			vst1q_u8(u + x, both.val[0]);
			vst1q_u8(v + x, both.val[1]);
		}
#endif
		for (; x < w; x++) {
			u[x] = from[2 * x];
			v[x] = from[2 * x + 1];
		}
	}
}

/* the 'avcC' (ISO/IEC 14496-15) of one SPS and one PPS */
static bool
make_avcc(struct h264_core *c, const uint8_t *sps, size_t sps_n, const uint8_t *pps, size_t pps_n)
{
	uint8_t made[sizeof(c->avcc)];
	size_t n = 0;

	if (sps == NULL || pps == NULL || sps_n < 4 || 11 + sps_n + pps_n > sizeof(made)) {
		return false;
	}
	made[n++] = 1;
	made[n++] = sps[1];
	made[n++] = sps[2];
	made[n++] = sps[3];
	made[n++] = 0xff;                       /* lengths of four bytes */
	made[n++] = 0xe1;                       /* one SPS */
	made[n++] = (uint8_t)(sps_n >> 8);
	made[n++] = (uint8_t)sps_n;
	memcpy(made + n, sps, sps_n);
	n += sps_n;
	made[n++] = 1;
	made[n++] = (uint8_t)(pps_n >> 8);
	made[n++] = (uint8_t)pps_n;
	memcpy(made + n, pps, pps_n);
	n += pps_n;
	if (n == c->avcc_length && memcmp(made, c->avcc, n) == 0) {
		return false;
	}
	memcpy(c->avcc, made, n);
	c->avcc_length = n;
	return true;
}

bool
h264_core_encode(struct h264_core *c, const struct h264_picture *in, int64_t milliseconds, bool force_key, struct h264_output *out)
{
	SSourcePicture picture;
	SFrameBSInfo info;
	const uint8_t *sps = NULL, *pps = NULL;
	size_t sps_n = 0, pps_n = 0, room = 0, n = 0;

	memset(out, 0, sizeof(*out));
	memset(&info, 0, sizeof(info));
	memset(&picture, 0, sizeof(picture));
	split_chroma(c, in);
	picture.iColorFormat = videoFormatI420;
	picture.iPicWidth = c->width;
	picture.iPicHeight = c->height;
	picture.iStride[0] = (int)in->y_stride;
	picture.iStride[1] = picture.iStride[2] = c->width / 2;
	picture.pData[0] = (uint8_t *)(uintptr_t)in->y;
	picture.pData[1] = c->chroma;
	picture.pData[2] = c->chroma + (size_t)c->width * c->height / 4;
	picture.uiTimeStamp = milliseconds;
	if (force_key) {
		(*c->encoder)->ForceIntraFrame(c->encoder, true);
	}
	if ((*c->encoder)->EncodeFrame(c->encoder, &picture, &info) != cmResultSuccess) {
		return false;
	}
	if (info.eFrameType == videoFrameTypeSkip) {
		return true;
	}
	for (int l = 0; l < info.iLayerNum; l++) {
		for (int i = 0; i < info.sLayerInfo[l].iNalCount; i++) {
			room += (size_t)info.sLayerInfo[l].pNalLengthInByte[i] + 4;
		}
	}
	out->bytes = malloc(room != 0 ? room : 1);
	if (out->bytes == NULL) {
		return false;
	}
	for (int l = 0; l < info.iLayerNum; l++) {
		const uint8_t *at = info.sLayerInfo[l].pBsBuf;

		for (int i = 0; i < info.sLayerInfo[l].iNalCount; i++) {
			size_t length = (size_t)info.sLayerInfo[l].pNalLengthInByte[i];
			size_t start = length > 3 && at[2] == 1 ? 3 : 4;        /* 00 00 01 or 00 00 00 01 */
			const uint8_t *nal = at + start;
			size_t nal_n = length > start ? length - start : 0;

			at += length;
			if (nal_n == 0) {
				continue;
			}
			if ((nal[0] & 0x1f) == 7) {
				sps = nal;
				sps_n = nal_n;
			} else if ((nal[0] & 0x1f) == 8) {
				pps = nal;
				pps_n = nal_n;
			} else {
				out->key = out->key || (nal[0] & 0x1f) == 5;
				out->bytes[n++] = (uint8_t)(nal_n >> 24);
				out->bytes[n++] = (uint8_t)(nal_n >> 16);
				out->bytes[n++] = (uint8_t)(nal_n >> 8);
				out->bytes[n++] = (uint8_t)nal_n;
				memcpy(out->bytes + n, nal, nal_n);
				n += nal_n;
			}
		}
	}
	out->length = n;
	out->avcc_new = make_avcc(c, sps, sps_n, pps, pps_n);
	out->avcc = c->avcc_length != 0 ? c->avcc : NULL;
	out->avcc_length = c->avcc_length;
	return true;
}
