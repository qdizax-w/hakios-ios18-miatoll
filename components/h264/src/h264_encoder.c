/*
 * h264_encoder.c: libdarwin-h264.dylib: a software H.264 encoder for VideoToolbox ('avc1'), out of OpenH264 (h264_core.c).
 *
 * An iPhone encodes films with its own hardware (AVE), which no phone here has, and iOS 18 has no software H.264 encoder: that
 * codec's VCPAVCRegisterEncoder() is an empty function. The software HEVC one is there (VCPHEVC), and takes seconds of
 * processor time a 1080p picture: right for a photograph, not for a film.
 *
 * A VideoToolbox encoder is a CoreMedia "derived object" of the class VTVideoEncoderGetClassID() names, as VCPHEVC's is
 * laid out in iOS 18.7.8 (HEVCVideoEncoder_CreateInstance): the base class's functions (properties) and four of its own:
 *   StartSession(encoder, session, dimensions, specification)
 *   EncodeFrame(encoder, frame, pixel buffer, presentation time, duration, frame properties, information flags)
 *   CompleteFrames(encoder, until)
 *   CopySupportedPropertyDictionary(encoder, dictionary)
 * What is encoded goes back by VTEncoderSessionEmitEncodedFrame(session, frame, status, flags, sample buffer).
 *
 * The pictures are encoded on a queue of the encoder's own, in their order, at most PENDING of them waiting: a caller faster
 * than the encoder is held up in EncodeFrame, instead of keeping all of its pool's buffers there.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "h264_core.h"

#define EXPORT  __attribute__((visibility("default")))

#define PENDING                 3
#define THREADS                 4

#define ERR_NOT_SUPPORTED       (-12900)        /* kVTPropertyNotSupportedErr */
#define ERR_PARAMETER           (-12902)        /* kVTParameterErr */
#define ERR_ALLOCATION          (-12904)        /* kVTAllocationFailedErr */
#define ERR_MALFUNCTION         (-12911)        /* kVTVideoEncoderMalfunctionErr */
#define ERR_FORMAT              (-12905)        /* kVTPixelTransferNotSupportedErr: a picture of another format than asked for */

#define FLAG_ASYNCHRONOUS       1u
#define FLAG_DROPPED            2u

/* ---- its line in the log ----------------------------------------------------------------------------- */

static void
say(const char *format, ...)
{
	char line[400];
	va_list list;
	int n, console;

	va_start(list, format);
	n = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	console = open("/dev/console", O_WRONLY | O_NONBLOCK | O_NOCTTY);
	if (n > 0) {
		(void)write(console >= 0 ? console : 2, line, (size_t)n);
	}
	if (console >= 0) {
		close(console);
	}
}

/* ---- OpenH264's events (h264_sem.h) ------------------------------------------------------------------- */

struct semaphore_box {
	dispatch_semaphore_t it;
};

void *
darwin_sem_open(__unused const char *name, __unused int flags, ...)
{
	struct semaphore_box *box = malloc(sizeof(*box));

	if (box == NULL || (box->it = dispatch_semaphore_create(0)) == NULL) {
		free(box);
		errno = ENOMEM;
		return (void *)-1;              /* SEM_FAILED */
	}
	return box;
}

int
darwin_sem_close(struct semaphore_box *box)
{
	dispatch_release(box->it);
	free(box);
	return 0;
}

int
darwin_sem_unlink(__unused const char *name)
{
	return 0;
}

int
darwin_sem_wait(struct semaphore_box *box)
{
	return (int)dispatch_semaphore_wait(box->it, DISPATCH_TIME_FOREVER);
}

int
darwin_sem_trywait(struct semaphore_box *box)
{
	if (dispatch_semaphore_wait(box->it, DISPATCH_TIME_NOW) == 0) {
		return 0;
	}
	errno = EAGAIN;
	return -1;
}

int
darwin_sem_post(struct semaphore_box *box)
{
	dispatch_semaphore_signal(box->it);
	return 0;
}

/* ---- what is asked of CoreMedia and VideoToolbox by name --------------------------------------------- */

typedef const struct OpaqueCMBaseObject *CMBaseObjectRef;
typedef void *session_ref;
typedef void *frame_ref;

struct base_class {
	uint64_t        version;
	uint64_t        storage_size;
	Boolean         (*equal)(CMBaseObjectRef, CMBaseObjectRef);
	OSStatus        (*invalidate)(CMBaseObjectRef);
	void            (*finalize)(CMBaseObjectRef);
	CFStringRef     (*copy_description)(CMBaseObjectRef);
	OSStatus        (*copy_property)(CMBaseObjectRef, CFStringRef, CFAllocatorRef, void *);
	OSStatus        (*set_property)(CMBaseObjectRef, CFStringRef, CFTypeRef);
	void *          more[4];
};

struct encoder_class {
	uint64_t        version;                /* 3 */
	OSStatus        (*start)(CMBaseObjectRef, session_ref, CMVideoDimensions, CFDictionaryRef);
	OSStatus        (*encode)(CMBaseObjectRef, frame_ref, CVPixelBufferRef, CMTime, CMTime, CFDictionaryRef, uint32_t *);
	OSStatus        (*complete)(CMBaseObjectRef, CMTime);
	OSStatus        (*copy_supported)(CMBaseObjectRef, CFDictionaryRef *);
	void *          more[12];
};

struct vtable {
	const void *                    none;
	const struct base_class *       base;
	const struct encoder_class *    derived;
};

static OSStatus (*derived_create)(CFAllocatorRef, const struct vtable *, const void *, CMBaseObjectRef *);
static void *(*derived_storage)(CMBaseObjectRef);
static const void *(*encoder_class_id)(void);
static OSStatus (*session_set_attributes)(session_ref, CFDictionaryRef);
static OSStatus (*session_make_format)(session_ref, CMVideoCodecType, int32_t, int32_t, CFDictionaryRef, CMVideoFormatDescriptionRef *);
static OSStatus (*session_emit)(session_ref, frame_ref, OSStatus, uint32_t, CMSampleBufferRef);

struct encoder {
	session_ref                     session;
	int32_t                         width, height;
	CFMutableDictionaryRef          properties;     /* as they were set (lock) */
	pthread_mutex_t                 lock;
	dispatch_queue_t                queue;
	dispatch_semaphore_t            room;
	/* the queue's own: */
	struct h264_core *              core;
	struct h264_setup               setup;
	CMVideoFormatDescriptionRef     format;
	uint64_t                        frames, failed, bytes, spent;
};

/* ---- properties --------------------------------------------------------------------------------------- */

static double
number_of(struct encoder *e, CFStringRef key, double otherwise)
{
	CFTypeRef value;
	double number = otherwise;

	pthread_mutex_lock(&e->lock);
	value = e->properties != NULL ? CFDictionaryGetValue(e->properties, key) : NULL;
	if (value != NULL && CFGetTypeID(value) == CFNumberGetTypeID()) {
		(void)CFNumberGetValue(value, kCFNumberDoubleType, &number);
	}
	pthread_mutex_unlock(&e->lock);
	return number;
}

static OSStatus
copy_property(CMBaseObjectRef o, CFStringRef key, __unused CFAllocatorRef allocator, void *out)
{
	struct encoder *e = derived_storage(o);
	CFTypeRef value = NULL;

	if (key == NULL || out == NULL) {
		return ERR_PARAMETER;
	}
	if (CFEqual(key, CFSTR("NumberOfPendingFrames"))) {
		int none = 0;

		value = CFNumberCreate(NULL, kCFNumberIntType, &none);
	} else if (CFEqual(key, CFSTR("UsingHardwareAcceleratedVideoEncoder")) || CFEqual(key, CFSTR("AllowFrameReordering"))) {
		value = CFRetain(kCFBooleanFalse);
	} else {
		pthread_mutex_lock(&e->lock);
		value = e->properties != NULL ? CFDictionaryGetValue(e->properties, key) : NULL;
		if (value != NULL) {
			CFRetain(value);
		}
		pthread_mutex_unlock(&e->lock);
	}
	*(CFTypeRef *)out = value;
	return value != NULL ? 0 : ERR_NOT_SUPPORTED;
}

/* (all are taken: what this encoder does not follow -- entropy mode, reordering, HDR -- a caller may ask for all the same) */
static OSStatus
set_property(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
	struct encoder *e = derived_storage(o);

	if (key == NULL) {
		return ERR_PARAMETER;
	}
	pthread_mutex_lock(&e->lock);
	if (e->properties != NULL) {
		if (value != NULL) {
			CFDictionarySetValue(e->properties, key, value);
		} else {
			CFDictionaryRemoveValue(e->properties, key);
		}
	}
	pthread_mutex_unlock(&e->lock);
	return 0;
}

static OSStatus
copy_supported(__unused CMBaseObjectRef o, CFDictionaryRef *out)
{
	static CFDictionaryRef made;
	static dispatch_once_t once;

	dispatch_once(&once, ^{
		const CFStringRef names[] = {
			CFSTR("AverageBitRate"), CFSTR("DataRateLimits"), CFSTR("ExpectedFrameRate"), CFSTR("MaxKeyFrameInterval"),
			CFSTR("MaxKeyFrameIntervalDuration"), CFSTR("RealTime"), CFSTR("ProfileLevel"), CFSTR("AllowTemporalCompression"),
			CFSTR("AllowFrameReordering"), CFSTR("H264EntropyMode"), CFSTR("NumberOfPendingFrames"), CFSTR("Quality"),
			CFSTR("ColorPrimaries"), CFSTR("TransferFunction"), CFSTR("YCbCrMatrix"), CFSTR("PixelBufferPoolIsShared"),
			CFSTR("SourceFrameCount"), CFSTR("ExpectedDuration"), CFSTR("MaxFrameDelayCount"),
			CFSTR("PrioritizeEncodingSpeedOverQuality"), CFSTR("CleanAperture"), CFSTR("PixelAspectRatio"),
		};
		CFMutableDictionaryRef all = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		CFDictionaryRef nothing = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

		for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
			CFDictionarySetValue(all, names[i], nothing);
		}
		CFRelease(nothing);
		made = all;
	});
	if (out == NULL) {
		return ERR_PARAMETER;
	}
	*out = CFRetain(made);
	return 0;
}

/* ---- a session ---------------------------------------------------------------------------------------- */

static OSStatus
encoder_start(CMBaseObjectRef o, session_ref session, CMVideoDimensions size, __unused CFDictionaryRef specification)
{
	struct encoder *e = derived_storage(o);
	int32_t formats[] = { kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange };
	CFMutableDictionaryRef wants;
	CFMutableArrayRef list;
	OSStatus status;

	if (size.width < 16 || size.height < 16 || size.width > 4096 || size.height > 4096 || (size.width & 1) || (size.height & 1)) {
		return ERR_PARAMETER;
	}
	e->session = session;
	e->width = size.width;
	e->height = size.height;
	wants = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	list = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
	for (int i = 0; i < 2; i++) {
		CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt32Type, &formats[i]);

		CFArrayAppendValue(list, n);
		CFRelease(n);
	}
	CFDictionarySetValue(wants, kCVPixelBufferPixelFormatTypeKey, list);
	CFRelease(list);
	for (int i = 0; i < 2; i++) {
		CFNumberRef n = CFNumberCreate(NULL, kCFNumberSInt32Type, i == 0 ? &size.width : &size.height);

		CFDictionarySetValue(wants, i == 0 ? kCVPixelBufferWidthKey : kCVPixelBufferHeightKey, n);
		CFRelease(n);
	}
	status = session_set_attributes(session, wants);
	CFRelease(wants);
	return status;
}

static bool
core_ready(struct encoder *e, bool full_range)
{
	double fps = number_of(e, CFSTR("ExpectedFrameRate"), 30);
	double seconds = number_of(e, CFSTR("MaxKeyFrameIntervalDuration"), 0), interval = number_of(e, CFSTR("MaxKeyFrameInterval"), 0);
	double bitrate = number_of(e, CFSTR("AverageBitRate"), 0);

	if (e->core != NULL) {
		return true;
	}
	fps = fps < 1 || fps > 240 ? 30 : fps;
	if (seconds > 0 && (interval <= 0 || seconds * fps < interval)) {
		interval = seconds * fps;
	}
	if (interval < 1 || interval > 600) {
		interval = fps;                 /* (a second: what a player's seeking wants) */
	}
	if (bitrate < 64000) {
		bitrate = (double)e->width * e->height * fps * 0.16;    /* 1080p30: 10 Mbit/s */
	}
	if (bitrate > 40e6) {
		bitrate = 40e6;
	}
	e->setup = (struct h264_setup){ e->width, e->height, (int)bitrate, (float)fps, (int)interval, e->height >= 360 ? THREADS : 1, full_range };
	e->core = h264_core_make(&e->setup);
	say("darwin: h264: %dx%d, %.0f pictures a second, %d kbit/s, a key frame every %d: %s\n", e->width, e->height, fps,
	    e->setup.bitrate / 1000, e->setup.key_interval, e->core != NULL ? "OpenH264 is ready" : "OpenH264 does not take it");
	return e->core != NULL;
}

/* the picture's colours, as they came, for the format description */
static void
colours(CVPixelBufferRef buffer, CFMutableDictionaryRef into)
{
	const CFStringRef names[][2] = {
		{ kCVImageBufferColorPrimariesKey, kCMFormatDescriptionExtension_ColorPrimaries },
		{ kCVImageBufferTransferFunctionKey, kCMFormatDescriptionExtension_TransferFunction },
		{ kCVImageBufferYCbCrMatrixKey, kCMFormatDescriptionExtension_YCbCrMatrix },
	};

	for (int i = 0; i < 3; i++) {
		CFTypeRef value = CVBufferCopyAttachment(buffer, names[i][0], NULL);

		if (value != NULL) {
			CFDictionarySetValue(into, names[i][1], value);
			CFRelease(value);
		}
	}
}

static OSStatus
format_for(struct encoder *e, const struct h264_output *out, CVPixelBufferRef buffer)
{
	CFMutableDictionaryRef extensions = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFMutableDictionaryRef atoms = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFDataRef avcc = CFDataCreate(NULL, out->avcc, (CFIndex)out->avcc_length);
	CMVideoFormatDescriptionRef made = NULL;
	OSStatus status;

	CFDictionarySetValue(atoms, CFSTR("avcC"), avcc);
	CFRelease(avcc);
	CFDictionarySetValue(extensions, kCMFormatDescriptionExtension_SampleDescriptionExtensionAtoms, atoms);
	CFRelease(atoms);
	if (e->setup.full_range) {
		CFDictionarySetValue(extensions, kCMFormatDescriptionExtension_FullRangeVideo, kCFBooleanTrue);
	}
	colours(buffer, extensions);
	status = session_make_format(e->session, kCMVideoCodecType_H264, e->width, e->height, extensions, &made);
	CFRelease(extensions);
	if (status == 0 && made != NULL) {
		if (e->format != NULL) {
			CFRelease(e->format);
		}
		e->format = made;
	}
	return status != 0 ? status : e->format != NULL ? 0 : ERR_MALFUNCTION;
}

static OSStatus
sample_of(struct encoder *e, struct h264_output *out, CMTime pts, CMTime duration, CMSampleBufferRef *sample)
{
	CMBlockBufferRef block = NULL;
	CMSampleTimingInfo timing = { duration, pts, kCMTimeInvalid };
	size_t size = out->length;
	OSStatus status = CMBlockBufferCreateWithMemoryBlock(NULL, out->bytes, size, kCFAllocatorMalloc, NULL, 0, size, 0, &block);

	if (status != 0) {
		return status;
	}
	out->bytes = NULL;                      /* (the block buffer's from here on) */
	status = CMSampleBufferCreate(NULL, block, true, NULL, NULL, e->format, 1, 1, &timing, 1, &size, sample);
	CFRelease(block);
	if (status == 0) {
		CFArrayRef list = CMSampleBufferGetSampleAttachmentsArray(*sample, true);
		CFMutableDictionaryRef first = list != NULL && CFArrayGetCount(list) > 0 ? (CFMutableDictionaryRef)CFArrayGetValueAtIndex(list, 0) : NULL;

		if (first != NULL) {
			CFDictionarySetValue(first, kCMSampleAttachmentKey_DependsOnOthers, out->key ? kCFBooleanFalse : kCFBooleanTrue);
			if (!out->key) {
				CFDictionarySetValue(first, kCMSampleAttachmentKey_NotSync, kCFBooleanTrue);
			}
		}
	}
	return status;
}

static void
encode_one(struct encoder *e, frame_ref frame, CVPixelBufferRef buffer, CMTime pts, CMTime duration, bool force)
{
	OSType type = CVPixelBufferGetPixelFormatType(buffer);
	bool full = type == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange;
	CMSampleBufferRef sample = NULL;
	struct h264_output out = { 0 };
	uint64_t from = mach_absolute_time();
	OSStatus status = 0;
	bool dropped = false;

	if ((!full && type != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) || CVPixelBufferGetWidth(buffer) < (size_t)e->width ||
	    CVPixelBufferGetHeight(buffer) < (size_t)e->height) {
		status = ERR_FORMAT;
	} else if (!core_ready(e, full)) {
		status = ERR_ALLOCATION;
	} else if (CVPixelBufferLockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly) != 0) {
		status = ERR_MALFUNCTION;
	} else {
		struct h264_picture picture = {
			CVPixelBufferGetBaseAddressOfPlane(buffer, 0), CVPixelBufferGetBaseAddressOfPlane(buffer, 1),
			CVPixelBufferGetBytesPerRowOfPlane(buffer, 0), CVPixelBufferGetBytesPerRowOfPlane(buffer, 1)
		};
		CMTime at = CMTimeConvertScale(pts, 1000, kCMTimeRoundingMethod_Default);

		if (picture.y == NULL || picture.cbcr == NULL || !h264_core_encode(e->core, &picture, at.value, force || e->frames == 0, &out)) {
			status = ERR_MALFUNCTION;
		}
		CVPixelBufferUnlockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly);
	}
	if (status == 0 && out.bytes == NULL) {
		dropped = true;
	} else if (status == 0) {
		if (out.avcc_new || e->format == NULL) {
			status = format_for(e, &out, buffer);
		}
		e->bytes += out.length;
		if (status == 0) {
			status = sample_of(e, &out, pts, duration, &sample);
		}
	}
	free(out.bytes);
	if (status != 0 && e->failed++ < 3) {
		say("darwin: h264: picture %llu ('%c%c%c%c', %zux%zu) not encoded: %d\n", e->frames, type >> 24 & 0xff, type >> 16 & 0xff,
		    type >> 8 & 0xff, type & 0xff, CVPixelBufferGetWidth(buffer), CVPixelBufferGetHeight(buffer), (int)status);
	}
	e->spent += mach_absolute_time() - from;
	if (++e->frames % 150 == 0) {
		mach_timebase_info_data_t tb;

		mach_timebase_info(&tb);
		say("darwin: h264: %llu pictures, %llu us each, %llu KB\n", e->frames, e->spent * tb.numer / tb.denom / 1000 / e->frames, e->bytes / 1024);
	}
	(void)session_emit(e->session, frame, status, dropped ? FLAG_DROPPED : 0, sample);
	if (sample != NULL) {
		CFRelease(sample);
	}
}

static OSStatus
encoder_encode(CMBaseObjectRef o, frame_ref frame, CVPixelBufferRef buffer, CMTime pts, CMTime duration, CFDictionaryRef asked, uint32_t *flags)
{
	struct encoder *e = derived_storage(o);
	CFTypeRef key = asked != NULL ? CFDictionaryGetValue(asked, CFSTR("ForceKeyFrame")) : NULL;
	bool force = key != NULL && CFGetTypeID(key) == CFBooleanGetTypeID() && CFBooleanGetValue(key);

	if (buffer == NULL || e->session == NULL) {
		return ERR_PARAMETER;
	}
	if (flags != NULL) {
		*flags |= FLAG_ASYNCHRONOUS;
	}
	CFRetain(o);
	CVPixelBufferRetain(buffer);
	dispatch_semaphore_wait(e->room, DISPATCH_TIME_FOREVER);
	dispatch_async(e->queue, ^{
		encode_one(e, frame, buffer, pts, duration, force);
		CVPixelBufferRelease(buffer);
		dispatch_semaphore_signal(e->room);
		CFRelease(o);
	});
	return 0;
}

static OSStatus
encoder_complete(CMBaseObjectRef o, __unused CMTime until)
{
	struct encoder *e = derived_storage(o);

	dispatch_sync(e->queue, ^{ });
	return 0;
}

static OSStatus
encoder_invalidate(CMBaseObjectRef o)
{
	struct encoder *e = derived_storage(o);

	if (e->queue != NULL) {
		dispatch_sync(e->queue, ^{ });
	}
	return 0;
}

/* (every picture on the queue holds the object: there is none left) */
static void
encoder_finalize(CMBaseObjectRef o)
{
	struct encoder *e = derived_storage(o);

	if (e->frames != 0) {
		mach_timebase_info_data_t tb;

		mach_timebase_info(&tb);
		say("darwin: h264: the end: %llu pictures (%llu failed), %llu us each, %llu KB\n", e->frames, e->failed,
		    e->spent * tb.numer / tb.denom / 1000 / e->frames, e->bytes / 1024);
	}
	h264_core_free(e->core);
	if (e->format != NULL) {
		CFRelease(e->format);
	}
	if (e->properties != NULL) {
		CFRelease(e->properties);
	}
	if (e->queue != NULL) {
		dispatch_release(e->queue);
	}
	if (e->room != NULL) {
		dispatch_release(e->room);
	}
	pthread_mutex_destroy(&e->lock);
}

static CFStringRef
encoder_description(CMBaseObjectRef o)
{
	return CFStringCreateWithFormat(NULL, NULL, CFSTR("<darwin H.264 encoder (OpenH264) %p>"), o);
}

static const struct base_class base = {
	1, sizeof(struct encoder), NULL, encoder_invalidate, encoder_finalize, encoder_description, copy_property, set_property, { NULL }
};
static const struct encoder_class derived = { 3, encoder_start, encoder_encode, encoder_complete, copy_supported, { NULL } };
static const struct vtable table = { NULL, &base, &derived };

static OSStatus
encoder_create(__unused FourCharCode codec, CFAllocatorRef allocator, CMBaseObjectRef *out)
{
	CMBaseObjectRef o = NULL;
	struct encoder *e;
	OSStatus status = derived_create(allocator, &table, encoder_class_id(), &o);

	if (status != 0 || o == NULL) {
		return status != 0 ? status : ERR_ALLOCATION;
	}
	e = derived_storage(o);
	memset(e, 0, sizeof(*e));
	pthread_mutex_init(&e->lock, NULL);
	e->properties = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	e->queue = dispatch_queue_create("darwin.h264", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));
	e->room = dispatch_semaphore_create(0);
	for (int i = 0; e->room != NULL && i < PENDING; i++) {
		dispatch_semaphore_signal(e->room);     /* (made with 0: one given back with less than it was made with is a trap) */
	}
	if (e->properties == NULL || e->queue == NULL || e->room == NULL) {
		CFRelease(o);
		return ERR_ALLOCATION;
	}
	*out = o;
	return 0;
}

/* Registered for 'avc1' in this process, once; 0 when it is. */
EXPORT int
darwin_h264_register(void)
{
	static dispatch_once_t once;
	static int status = -1;

	dispatch_once(&once, ^{
		void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
		int (*enter)(uint32_t, CFDictionaryRef, void *) = vt != NULL ? dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
		CFStringRef *id_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderID") : NULL;
		CFStringRef *name_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderName") : NULL;
		CFStringRef *hardware_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated") : NULL;

		derived_create = dlsym(RTLD_DEFAULT, "CMDerivedObjectCreate");
		derived_storage = dlsym(RTLD_DEFAULT, "CMBaseObjectGetDerivedStorage");
		encoder_class_id = dlsym(RTLD_DEFAULT, "VTVideoEncoderGetClassID");
		session_set_attributes = dlsym(RTLD_DEFAULT, "VTEncoderSessionSetPixelBufferAttributes");
		session_make_format = dlsym(RTLD_DEFAULT, "VTEncoderSessionCreateVideoFormatDescription");
		session_emit = dlsym(RTLD_DEFAULT, "VTEncoderSessionEmitEncodedFrame");
		if (enter == NULL || id_key == NULL || name_key == NULL || hardware_key == NULL || derived_create == NULL || derived_storage == NULL ||
		    encoder_class_id == NULL || session_set_attributes == NULL || session_make_format == NULL || session_emit == NULL) {
			say("darwin: h264: VideoToolbox or CoreMedia has not all that the encoder asks for: not registered\n");
			return;
		}
		const void *keys[] = { *id_key, *name_key, *hardware_key };
		const void *values[] = { CFSTR("com.apple.videotoolbox.videoencoder.h264.openh264"), CFSTR("H.264 (OpenH264, software)"), kCFBooleanFalse };
		CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

		status = enter(kCMVideoCodecType_H264, info, (void *)encoder_create);
		CFRelease(info);
		say("darwin: h264: OpenH264 registered for 'avc1' (%d)\n", status);
	});
	return status;
}
