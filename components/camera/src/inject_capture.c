/*
 * libdarwin-capture.dylib: inside cameracaptured, iOS 27's camera daemon, the flashlight.
 *
 * iOS 27 has no mediaserverd: the capture stack (CMCapture) runs in cameracaptured, and so does the
 * flashlight's server (com.apple.coremedia.flashlight). Control Center's button and AVFlashlight reach
 * it through FigFlashlightRemote; the server makes a FigFlashlightLocal for each client, which asks
 * the capture stack's device vendor (+[BWFigCaptureDeviceVendor sharedCaptureDeviceVendor]) for the
 * back camera's device and stream and sets the stream's "TorchLevel" (0 to 1). There is no camera of
 * Apple's here: no vendor, no device, and the flashlight is never available.
 *
 * Where the kernel has a flashlight (boot-arg torch=3, bsd/dev/board/torch.c: /dev/darwin-torch takes a
 * level of 0 to 1000), each FigFlashlightLocal is given a device and a stream of ours
 * (-_createDeviceAndStream), whose "TorchLevel" goes to the kernel; it says it is available
 * (-isAvailable, and in the "FlashlightAvailable" notification a client is sent as it connects),
 * and the capture stack's thermal monitor does not take the level down
 * (-[FigCaptureThermalMonitor maxTorchLevel] 1, -[FigFlashlightLocal isOverheated] NO): the kernel's
 * driver guards the light itself -- Android's current at most, a time limit, the module's fault and
 * temperature flags, the PMIC's and the battery's temperature. Everything else of FigFlashlightLocal is
 * Apple's: the levels, the notifications its clients get, the power-off.
 *
 * Methods are found by name and checked by their type encoding; a build where they differ is left
 * alone and says so. Where there is no /dev/darwin-torch nothing is changed. Messages the capture stack
 * sends our device or stream that they do not have are answered with 0 and named once in the log.
 *
 * The camera (only where the kernel has one: cam=5, /dev/darwin-camera): the capture stack's device vendor
 * is made with the create function of our capture device (components/camera/src/camera_device.c, its formats N104's
 * with DARWIN_IOS27) in place of the one iOS looks for among the iPhones' ISP drivers in IOKit
 * (FigCaptureGetCaptureDeviceCreateFunction, which finds none here and fails after 8 s): the factory
 * +[BWFigCaptureDeviceVendor sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:] is given it when it
 * is given none. What the capture graph asks of hardware this phone has none of is refused or passed by,
 * as on 16.5 (see each below): video stabilization, the microphone of a capture session, the photograph's
 * SIS bracket and noise reduction -- and on iOS 27 its unified bracketing (NRF), its HDR and its packed 10-bit
 * buffers, which leave the photograph the pipeline 16.5 had; and the software HEVC encoder is registered for HEIC
 * photographs.
 *
 * iOS 18 has cameracaptured too, but its flashlight is still 16.5's C code (FigFlashlightCreate; there is no class
 * FigFlashlightLocal): it asks +[BWFigCaptureDeviceVendor sharedCaptureDeviceVendor] for its device and stream. That
 * code, and only that, known by where it calls from, gets a vendor of ours (flashlight_init_c() below).
 *
 * (iOS 16.5 did all this in mediaserverd, by the addresses of the code it replaced:
 * userland/userland/src/inject_media.c.)
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <CoreMedia/CoreMedia.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <ptrauth.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

static int torch = -1;                  /* /dev/darwin-torch */
static Class device_class, stream_class;
static Ivar device_ivar, stream_ivar;
static unsigned level_said;

static void
say(const char *format, ...) __printflike(1, 2);
static void preview_path(void);

static void
say(const char *format, ...)
{
	char line[256];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = (int)sizeof(line) - 1;
	}
	if (n > 0) {
		write(2, line, (size_t)n);
	}
}

/* a method's type encoding without the offsets ("B16@0:8" -> "B@:") */
static bool
types_are(Method m, const char *want)
{
	const char *t = m ? method_getTypeEncoding(m) : NULL;
	char out[48];
	size_t n = 0;

	if (t == NULL) {
		return false;
	}
	for (; *t != '\0' && n + 2 < sizeof(out); t++) {
		if (*t == '{') {                /* a structure by its braces only: "^{opaqueCMSampleBuffer=}" -> "^{}" */
			int depth = 1;

			out[n++] = '{';
			while (depth > 0 && t[1] != '\0') {
				t++;
				depth += *t == '{' ? 1 : *t == '}' ? -1 : 0;
			}
			out[n++] = '}';
		} else if (*t < '0' || *t > '9') {
			out[n++] = *t;
		}
	}
	out[n] = '\0';
	return strcmp(out, want) == 0;
}

static void
torch_set(uint32_t level)
{
	ssize_t written = write(torch, &level, sizeof(level));

	if (written != (ssize_t)sizeof(level) || level_said < 40) {
		level_said++;
		say("darwin: cameracaptured: the flashlight at %u of 1000%s\n", level,
		    written == (ssize_t)sizeof(level) ? "" : " (NOT TAKEN by /dev/darwin-torch)");
	}
}

/* ---- our device and stream ------------------------------------------------------------------------ */

/* the stream's -supportedProperties: none of the optional ones FigFlashlightLocal sets up */
static id
stream_properties(__unused id self, __unused SEL selector)
{
	static CFDictionaryRef none;

	if (none == NULL) {
		none = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	}
	return (id)none;
}

/* the stream's -setProperty:value: -- "TorchLevel", 0 to 1, as thousandths to the kernel */
static int
stream_set(__unused id self, __unused SEL selector, id key, id value)
{
	float level = 0;

	if (key != NULL && CFGetTypeID((CFTypeRef)key) == CFStringGetTypeID() && CFEqual((CFTypeRef)key, CFSTR("TorchLevel"))) {
		if (value != NULL && CFGetTypeID((CFTypeRef)value) == CFNumberGetTypeID()) {
			CFNumberGetValue((CFNumberRef)value, kCFNumberFloatType, &level);
		}
		level = level < 0 ? 0 : level > 1 ? 1 : level;
		torch_set((uint32_t)(level * 1000 + 0.5f));
	}
	return 0;
}

/* anything else asked of our device or stream: 0, and its name once */
static long
answer_zero(id self, SEL selector)
{
	static char said[16][96];
	static unsigned count;
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	const char *name = sel_getName(selector);
	bool known = false;

	pthread_mutex_lock(&lock);
	for (unsigned i = 0; i < count && !known; i++) {
		known = strncmp(said[i], name, sizeof(said[i]) - 1) == 0;
	}
	if (!known && count < 16) {
		strlcpy(said[count++], name, sizeof(said[0]));
		say("darwin: cameracaptured: the flashlight's %s was asked -%s: answered 0\n", class_getName(object_getClass(self)), name);
	}
	pthread_mutex_unlock(&lock);
	return 0;
}

/* +resolveInstanceMethod: of our classes: every selector they lack answers 0 (answer_zero) */
static BOOL
resolve(Class cls, __unused SEL cmd, SEL selector)
{
	return class_addMethod(cls, selector, (IMP)answer_zero, "q@:");
}

static Class
make_class(const char *name, bool stream)
{
	Class made = objc_allocateClassPair(objc_getClass("NSObject"), name, 0);

	if (made == NULL) {
		return objc_getClass(name);
	}
	if (stream) {
		class_addMethod(made, sel_registerName("supportedProperties"), (IMP)stream_properties, "@@:");
		class_addMethod(made, sel_registerName("setProperty:value:"), (IMP)stream_set, "i@:@@");
	}
	class_addMethod(object_getClass((id)made), sel_registerName("resolveInstanceMethod:"), (IMP)resolve, "B@::");
	objc_registerClassPair(made);
	return made;
}

/* ---- FigFlashlightLocal --------------------------------------------------------------------------- */

typedef int (*int_fn)(id, SEL);
static int_fn original_create;

/* -[FigFlashlightLocal _createDeviceAndStream]: ours, set where Apple's would be */
static int
create_device_and_stream(id self, SEL selector)
{
	id device, stream;

	if (torch < 0) {
		return original_create(self, selector);
	}
	device = class_createInstance(device_class, 0);
	stream = class_createInstance(stream_class, 0);
	/*
	 * Retained there as Apple's own would be: object_setIvar() stores without retaining where the runtime
	 * does not know the ivar to be strong -- it did not here -- and the release below then freed our stream
	 * under FigFlashlightLocal: cameracaptured died in objc_msgSend at its first message to it (far 0x10, the
	 * freed object's class zeroed).
	 */
	object_setIvarWithStrongDefault(self, device_ivar, device);
	object_setIvarWithStrongDefault(self, stream_ivar, stream);
	((void (*)(id, SEL))objc_msgSend)(device, sel_registerName("release"));
	((void (*)(id, SEL))objc_msgSend)(stream, sel_registerName("release"));
	say("darwin: cameracaptured: a flashlight client gets the kernel's flashlight\n");
	return 0;
}

static BOOL
is_available(__unused id self, __unused SEL selector)
{
	return YES;
}

/*
 * What a client is told of the flashlight's availability, as it connects (-[FigFlashlightLocal notifyForCurrentState])
 * and as the capture devices come and go (-_handleDeviceAvailabilityChangedNotification:): not -isAvailable, which
 * answers a client that asks, but -[BWFigCaptureDeviceVendor isActiveDefaultDeviceAvailableToFlashlight:] of the
 * camera's device vendor -- none without the camera (cam=5), and a message to nil is NO. SpringBoard, which takes the
 * flashlight's state from what it is told, was told "not available", and the lock screen's flashlight button stayed
 * off (29.11: "FlashlightAvailable = 0" to SpringBoard while -isAvailable said yes). The flashlight is the kernel's: in
 * that notification it is available, as -isAvailable says; the others go as Apple's code posts them.
 */
typedef void (*post_fn)(id, SEL, CFStringRef, id);
static post_fn original_post;

static void
post_notification(id self, SEL selector, CFStringRef name, id value)
{
	if (name != NULL && CFStringCompare(name, CFSTR("FlashlightAvailable"), 0) == kCFCompareEqualTo) {
		value = (id)kCFBooleanTrue;
	}
	original_post(self, selector, name, value);
}

static BOOL
is_overheated(__unused id self, __unused SEL selector)
{
	return NO;
}

static float
max_torch_level(__unused id self, __unused SEL selector)
{
	return 1.0f;
}

static bool
replace(const char *class_name, const char *selector, const char *types, IMP with, IMP *original)
{
	Class cls = objc_getClass(class_name);
	Method m = cls ? class_getInstanceMethod(cls, sel_registerName(selector)) : NULL;

	if (!types_are(m, types)) {
		say("darwin: cameracaptured: no -[%s %s] of type %s: left alone\n", class_name, selector, types);
		return false;
	}
	if (original != NULL) {
		*original = method_getImplementation(m);
	}
	method_setImplementation(m, with);
	return true;
}

/* ---- iOS 18: the flashlight in C ------------------------------------------------------------------- */

/*
 * The flashlight's functions that ask for the vendor, from FigFlashlightCreate on (22H352: 0x1a6395aec): its own ones
 * after it (state, availability, notifications, the device's set-up at +0xdf8), and the device's giving back, apart
 * (0x1a630b900). A caller anywhere else gets what iOS has. That this is the build they were read from is checked by the
 * two exported functions' distance.
 */
#define C_CREATE        0x1a6395aecUL
#define C_TYPE_ID       0x1a630bf90UL           /* FigFlashlightGetTypeID */
static const struct { uintptr_t from, to; } c_code[] = {
	{ C_CREATE, 0x1a6396bb0UL }, { 0x1a630b900UL, 0x1a630bac4UL },
};
static uintptr_t c_slide;
static id c_vendor;
static id (*original_shared_vendor)(id, SEL);

static id
shared_vendor(id self, SEL selector)
{
	uintptr_t caller = (uintptr_t)__builtin_extract_return_addr(__builtin_return_address(0)) - c_slide;

	for (size_t i = 0; i < sizeof(c_code) / sizeof(c_code[0]); i++) {
		if (caller >= c_code[i].from && caller < c_code[i].to) {
			return c_vendor;
		}
	}
	return original_shared_vendor(self, selector);
}

/* the vendor's: one device, always there for its client */
static int
vendor_register(__unused id self, __unused SEL selector, __unused int pid, __unused id description, __unused int priority,
    __unused BOOL steal, __unused BOOL share, __unused int type, __unused id handler)
{
	return 1;
}

static id
vendor_copy_device(__unused id self, __unused SEL selector, __unused int client, __unused BOOL inform, int *error)
{
	if (error != NULL) {
		*error = 0;
	}
	say("darwin: cameracaptured: a flashlight client gets the kernel's flashlight\n");
	return class_createInstance(device_class, 0);
}

static id
vendor_copy_stream(__unused id self, __unused SEL selector, __unused id device, __unused int position, __unused int type, int *error)
{
	if (error != NULL) {
		*error = 0;
	}
	return class_createInstance(stream_class, 0);
}

static void
vendor_take_back(__unused id self, __unused SEL selector, __unused id device, __unused int client, __unused BOOL inform,
    __unused BOOL at_once)
{
	torch_set(0);
}

/* (the flashlight is available while no other device than its own is in use) */
static BOOL
vendor_active_equals(__unused id self, __unused SEL selector, id device)
{
	return device == NULL || object_getClass(device) == device_class;
}

static void
flashlight_init_c(void)
{
	static const struct { const char *selector, *types; IMP imp; } methods[] = {
		{ "registerClientWithPID:clientDescription:clientPriority:canStealFromClientsWithSamePriority:"
		  "deviceSharingWithOtherClientsAllowed:clientType:deviceAvailabilityChangedHandler:", "i@:i@iBBi@?", (IMP)vendor_register },
		{ "copyDeviceForClient:informClientWhenDeviceAvailableAgain:error:", "@@:iB^i", (IMP)vendor_copy_device },
		{ "copyStreamWithoutControlFromDevice:position:deviceType:error:", "@@:@ii^i", (IMP)vendor_copy_stream },
		{ "takeBackDevice:forClient:informClientWhenDeviceAvailableAgain:prefersDeviceInvalidatedImmediately:", "v@:@iBB",
		  (IMP)vendor_take_back },
		{ "activeDefaultDeviceEquals:", "B@:@", (IMP)vendor_active_equals },
	};
	uintptr_t create = (uintptr_t)dlsym(RTLD_DEFAULT, "FigFlashlightCreate");
	uintptr_t type_id = (uintptr_t)dlsym(RTLD_DEFAULT, "FigFlashlightGetTypeID");
	Class theirs = objc_getClass("BWFigCaptureDeviceVendor"), ours;
	Method shared = class_getClassMethod(theirs, sel_registerName("sharedCaptureDeviceVendor"));

	create = (uintptr_t)ptrauth_strip((void *)create, ptrauth_key_function_pointer);
	type_id = (uintptr_t)ptrauth_strip((void *)type_id, ptrauth_key_function_pointer);
	if (create == 0 || type_id == 0 || create - type_id != C_CREATE - C_TYPE_ID || !types_are(shared, "@@:")) {
		say("darwin: cameracaptured: not the build whose flashlight is known (%#lx, %#lx): it is left alone\n", create, type_id);
		return;
	}
	for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); i++) {
		if (!types_are(class_getInstanceMethod(theirs, sel_registerName(methods[i].selector)), methods[i].types)) {
			say("darwin: cameracaptured: no -[BWFigCaptureDeviceVendor %s] of type %s: the flashlight is left alone\n",
			    methods[i].selector, methods[i].types);
			return;
		}
	}
	device_class = make_class("DarwinFlashlightDevice", false);
	stream_class = make_class("DarwinFlashlightStream", true);
	ours = make_class("DarwinFlashlightVendor", false);
	for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); i++) {
		class_addMethod(ours, sel_registerName(methods[i].selector), methods[i].imp, methods[i].types);
	}
	c_slide = create - C_CREATE;
	c_vendor = class_createInstance(ours, 0);
	original_shared_vendor = (id (*)(id, SEL))method_getImplementation(shared);
	method_setImplementation(shared, (IMP)shared_vendor);
	replace("FigCaptureThermalMonitor", "maxTorchLevel", "f@:", (IMP)max_torch_level, NULL);
	say("darwin: cameracaptured: the flashlight is the kernel's (/dev/darwin-torch), iOS 18's way\n");
}

static void
flashlight_init(void)
{
	Class local = objc_getClass("FigFlashlightLocal");
	IMP was;

	if (local == NULL) {
		flashlight_init_c();
		return;
	}
	device_ivar = local ? class_getInstanceVariable(local, "_device") : NULL;
	stream_ivar = local ? class_getInstanceVariable(local, "_stream") : NULL;
	if (device_ivar == NULL || stream_ivar == NULL) {
		say("darwin: cameracaptured: FigFlashlightLocal has no _device and _stream: the flashlight is left alone\n");
		return;
	}
	device_class = make_class("DarwinFlashlightDevice", false);
	stream_class = make_class("DarwinFlashlightStream", true);
	if (!replace("FigFlashlightLocal", "_createDeviceAndStream", "i@:", (IMP)create_device_and_stream, &was)) {
		return;
	}
	original_create = (int_fn)was;
	replace("FigFlashlightLocal", "isAvailable", "B@:", (IMP)is_available, NULL);
	{
		IMP was = NULL;

		if (replace("FigFlashlightLocal", "_postNotification:withValue:", "v@:^{}@", (IMP)post_notification, &was)) {
			original_post = (post_fn)was;
		}
	}
	replace("FigFlashlightLocal", "isOverheated", "B@:", (IMP)is_overheated, NULL);
	replace("FigCaptureThermalMonitor", "maxTorchLevel", "f@:", (IMP)max_torch_level, NULL);
	say("darwin: cameracaptured: the flashlight is the kernel's (/dev/darwin-torch)\n");
}

/* ---- the camera ----------------------------------------------------------------------------------- */

static bool camera;                     /* /dev/darwin-camera is there */
extern OSStatus darwin_camera_device_create(CFAllocatorRef allocator, CFDictionaryRef options, void **out);

typedef id (*factory_fn)(Class, SEL, void *);
static factory_fn original_factory;

/* +[BWFigCaptureDeviceVendor sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:]: ours where none is given */
static id
vendor_factory(Class self, SEL selector, void *create)
{
	static bool said;

	if (create == NULL && camera) {
		create = (void *)darwin_camera_device_create;
		if (!said) {
			said = true;
			say("darwin: cameracaptured: the camera's device vendor is made with our capture device (camera_device.c)\n");
		}
	}
	return original_factory(self, selector, create);
}

/*
 * Video stabilization, of which this hardware has none: the capture graph's VIS pipeline needs the ISP's
 * processing session, and without it the graph is torn down -- the preview too. 0 is "none", in the
 * method the stack computes it by and in the type the application's configuration brings.
 */
static int
no_stabilization(__unused id self, __unused SEL selector)
{
	return 0;
}

/*
 * The microphone, which the capture stack has none of here: a session's audio source node's start comes
 * back with 'nope' (the HAL's "no such thing"), and the graph took that for the whole session's error.
 * That one error is swallowed: the node gives no sound and the rest -- the preview, the photograph -- runs.
 */
#define ERROR_NO_SUCH_THING     1852797029      /* 'nope' */
#define ERROR_NO_FORMAT         (-10868)        /* kAudioUnitErr_FormatNotSupported: iOS 18, of an input that is not there */

typedef BOOL (*start_fn)(id, SEL, id *);
static start_fn original_audio_start;

static BOOL
audio_source_start(id self, SEL selector, id *error)
{
	BOOL started = original_audio_start(self, selector, error);
	id made = error != NULL ? *error : NULL;
	static bool said;

	long code = started || made == NULL ? 0 : ((long (*)(id, SEL))objc_msgSend)(made, sel_registerName("code"));

	if (code != ERROR_NO_SUCH_THING && code != ERROR_NO_FORMAT) {
		return started;
	}
	*error = NULL;
	if (!said) {
		said = true;
		say("darwin: cameracaptured: no capture audio on this phone: the session's audio source gives nothing\n");
	}
	return YES;
}

#ifdef DARWIN_IOS18
/*
 * ...and a film without it. iOS 18's file coordinator (BWFileCoordinatorNode) begins a film with the first sound that follows
 * the shutter: a source that gives nothing had it wait until the film was stopped ("stopping while still trying to start
 * recording", AVFoundation's -11805, no file). The sound's connections are taken out of the session's configuration as it
 * comes from the app, which leaves a session like that of an app that adds no microphone: the film is silent. A session of
 * nothing but sound is left as it is. (To be taken out when a phone on iOS 18 has a capture microphone.)
 */
#define MEDIA_SOUND             0x736f756e      /* 'soun' */

typedef id (*init_xpc_fn)(id, SEL, id);
static init_xpc_fn original_session_init;

static id
session_init(id self, SEL selector, id encoding)
{
	id made = original_session_init(self, selector, encoding);
	SEL list = sel_registerName("connectionConfigurations"), media = sel_registerName("mediaType");
	static bool said;
	unsigned long count, sounds = 0;
	id all;

	if (made == NULL) {
		return made;
	}
	all = ((id (*)(id, SEL))objc_msgSend)(((id (*)(id, SEL))objc_msgSend)(made, list), sel_registerName("copy"));
	count = all == NULL ? 0 : ((unsigned long (*)(id, SEL))objc_msgSend)(all, sel_registerName("count"));
	for (int pass = 0; pass < 2 && (pass == 0 || (sounds != 0 && sounds != count)); pass++) {
		for (unsigned long i = 0; i < count; i++) {
			id one = ((id (*)(id, SEL, unsigned long))objc_msgSend)(all, sel_registerName("objectAtIndex:"), i);

			if (((unsigned (*)(id, SEL))objc_msgSend)(one, media) != MEDIA_SOUND) {
				continue;
			}
			if (pass == 0) {
				sounds++;
			} else {
				((void (*)(id, SEL, id))objc_msgSend)(made, sel_registerName("removeConnectionConfiguration:"), one);
			}
		}
	}
	if (sounds != 0 && !said) {
		said = true;
		say("darwin: cameracaptured: no capture microphone on this phone: %lu of a session's %lu connections are sound and %s\n",
		    sounds, count, sounds == count ? "stay, there being no other" : "are left out: its films are silent");
	}
	((void (*)(id, SEL))objc_msgSend)(all, sel_registerName("release"));
	return made;
}
#endif

/* A photograph's quality prioritization, "speed" at the most: one frame, no SIS bracket nothing here fuses */
typedef int (*int_getter)(id, SEL);
static int_getter original_quality;

static int
quality_prioritization(id self, SEL selector)
{
	int asked = original_quality(self, selector);

	return asked > 1 ? 1 : asked;
}

/*
 * A photograph's noise reduction and fusion scheme, 2 at the most: N104's plist says 4 (unified bracketing), and
 * the graph had FigCaptureStillImageUnifiedBracketingSinkPipeline make its BWUBNode, whose processor coordinator
 * is NRF's: NRF's DenoiseFusePipeline needs kernels with imageblock inputs (adjustEvmPyramidColor), which a GPU
 * without tile shaders has no way to run, so the coordinator failed when the graph went live, and every
 * photograph with it (-16808, "Processor coordinator setup previously failed"; logs/235342-run.log in
 * hakios-sm7325). Scheme 2 is what iOS 16.5 had for this phone (D22's plist): FigCaptureStillImageSinkPipeline,
 * whose noise reduction is BWGNRNode -- passed by below, as it was there.
 */
static int_getter original_scheme;

static int
fusion_scheme(id self, SEL selector)
{
	int asked = original_scheme(self, selector);
	static bool said;

	if (asked > 2 && !said) {
		said = true;
		say("darwin: cameracaptured: a photograph's noise reduction and fusion scheme %d taken as 2 (GNR, as on 16.5)\n",
		    asked);
	}
	return asked > 2 ? 2 : asked;
}

/*
 * iOS 18 has no method that gives the scheme: it is read straight out of the model's AVCaptureSession.plist, which
 * FigCaptureCFCreatePropertyListForModel() takes in with +dictionaryWithContentsOfURL: or, its own lazy reader,
 * +flatPlistWithContentsOfURL:. That file, as this process reads it, says what there is here: scheme 2 at the most for each camera; no zero shutter lag (a ring of the
 * firmware's stills: the photograph waited 2.1 s for one and then took its own) and no Live Photo (2 s of waiting for
 * a movie that never gets ready). The file itself stays as it is.
 */
typedef id (*from_url_fn)(id, SEL, id);
static from_url_fn original_dictionary_url, original_flat_url;

static void
plist_for_here(CFMutableDictionaryRef device)
{
	static const char *const off[] = { "ZeroShutterLagSupported", "ZeroShutterLagRequiresUserInitiatedCaptureRequestTime",
		"ResponsiveShutterSupported", "IrisSupported", "IrisVideoStabilizationSupported", "SISSupported", "HDRSupported" };
	CFStringRef key = CFSTR("stillImageNoiseReductionAndFusionScheme");
	CFTypeRef scheme = CFDictionaryGetValue(device, key), streams = CFDictionaryGetValue(device, CFSTR("MultiStream"));
	int n = 0;

	if (scheme != NULL && CFGetTypeID(scheme) == CFNumberGetTypeID() && CFNumberGetValue(scheme, kCFNumberIntType, &n) && n > 2) {
		CFNumberRef two;

		n = 2;
		two = CFNumberCreate(NULL, kCFNumberIntType, &n);
		CFDictionarySetValue(device, key, two);
		CFRelease(two);
	}
	CFTypeRef formats = streams != NULL && CFGetTypeID(streams) == CFDictionaryGetTypeID() ?
	    CFDictionaryGetValue(streams, CFSTR("AVCaptureDeviceFormats")) : NULL;
	if (formats == NULL || CFGetTypeID(formats) != CFDictionaryGetTypeID()) {
		return;
	}
	CFIndex count = CFDictionaryGetCount(formats);
	const void **values = calloc((size_t)count + 1, sizeof(void *));
	if (values == NULL) {
		return;
	}
	CFDictionaryGetKeysAndValues(formats, NULL, values);
	for (CFIndex i = 0; i < count; i++) {
		for (size_t k = 0; CFGetTypeID(values[i]) == CFDictionaryGetTypeID() && k < sizeof(off) / sizeof(off[0]); k++) {
			CFStringRef name = CFStringCreateWithCString(NULL, off[k], kCFStringEncodingASCII);

			CFDictionaryRemoveValue((CFMutableDictionaryRef)values[i], name);
			CFRelease(name);
		}
	}
	free(values);
}

/* What of a plist these make: a copy of the session's with that in it, any other as it is (all of them autoreleased) */
static id
plist_adapted(id made, id url)
{
	CFStringRef name = url != nil && CFGetTypeID((CFTypeRef)url) == CFURLGetTypeID() ? CFURLCopyLastPathComponent((CFURLRef)url) : NULL;
	bool ours = made != nil && name != NULL && CFEqual(name, CFSTR("AVCaptureSession.plist"));

	if (name != NULL) {
		CFRelease(name);
	}
	CFTypeRef plist = ours ? CFPropertyListCreateDeepCopy(NULL, (CFTypeRef)made, kCFPropertyListMutableContainers) : NULL;
	if (plist == NULL) {
		return made;
	}
	CFTypeRef devices = CFGetTypeID(plist) == CFDictionaryGetTypeID() ? CFDictionaryGetValue(plist, CFSTR("AVCaptureDevices")) : NULL;
	static bool said;

	for (CFIndex i = 0; devices != NULL && CFGetTypeID(devices) == CFArrayGetTypeID() && i < CFArrayGetCount(devices); i++) {
		CFTypeRef device = CFArrayGetValueAtIndex(devices, i);

		if (CFGetTypeID(device) == CFDictionaryGetTypeID()) {
			plist_for_here((CFMutableDictionaryRef)device);
		}
	}
	if (!said) {
		said = true;
		say("darwin: cameracaptured: AVCaptureSession.plist read with fusion scheme 2, no zero shutter lag, no Live Photo\n");
	}
	return (id)CFAutorelease(plist);
}

static id
dictionary_from_url(id self, SEL selector, id url)
{
	return plist_adapted(original_dictionary_url(self, selector, url), url);
}

static id
flat_from_url(id self, SEL selector, id url)
{
	return plist_adapted(original_flat_url(self, selector, url), url);
}

/*
 * N104's formats give their photographs as packed 10-bit buffers ('pf20', "UsesPacked10BitFirmwareStillImage
 * OutputPixelFormat"), which the camera's ISP here does not write (camera_device.c: 420f, 420v, BGRA): the
 * photograph's buffer stayed empty ("StillImage: 4224x2376 pf20 buffers are not for this ISP"). 8-bit stills.
 */
static BOOL
no_packed_stills(__unused id self, __unused SEL selector)
{
	static bool said;

	if (!said) {
		said = true;
		say("darwin: cameracaptured: a photograph's buffers are 8-bit, not packed 10-bit\n");
	}
	return NO;
}

/*
 * No HDR photographs: with scheme 2 the still image pipeline put a BWHDRNode before the noise reduction wherever
 * the format says HDR (N104's do), and the node's sample buffer processor is the iPhone's, which is not here:
 * -[BWHDRNode _setupSampleBufferProcessor] read through NULL when the graph went live, and cameracaptured died of
 * it at every start of the camera (SIGSEGV, far 8; logs/092322-run.log in hakios-sm7325). A bracket of exposures
 * has nothing to fuse it here anyway. (The pipeline's configuration takes it with a direct setter, -setHdrSupported:,
 * which the runtime does not see: the format's answer is where it comes from.)
 */
static BOOL
no_hdr(__unused id self, __unused SEL selector)
{
	static bool said;

	if (!said) {
		said = true;
		say("darwin: cameracaptured: no HDR photographs (no HDR processor here)\n");
	}
	return NO;
}

/* A photograph's noise reduction (BWGNRNode) is the iPhone's and never hands the picture back: passed by */
static void
gnr_render(id self, __unused SEL selector, void *sample_buffer, __unused id input)
{
	id output = ((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("output"));

	if (output != nil) {
		((void (*)(id, SEL, void *))objc_msgSend)(output, sel_registerName("emitSampleBuffer:"), sample_buffer);
	}
}

/* No sample buffer at all (the silent audio source's) is not passed on: nodes take it into arrays and abort */
typedef void (*emit_fn)(id, SEL, void *);
static emit_fn original_emit;
static void preview_to_its_place(id output, CMSampleBufferRef buffer);

static void
emit_sample_buffer(id self, SEL selector, void *sample_buffer)
{
	if (sample_buffer != NULL) {
		preview_to_its_place(self, (CMSampleBufferRef)sample_buffer);
		original_emit(self, selector, sample_buffer);
	}
}

/* The portrait filters' prewarming: nobody takes a portrait here */
static void
no_prewarm(__unused id self, __unused SEL selector, __unused unsigned version, __unused BOOL styles)
{
}

/*
 * The photograph's encoder: HEIC is HEVC, and VideoToolbox here has only the iPhone's hardware HEVC encoders.
 * Apple's software codec (VCPHEVC.videocodec) has an encoder its own registration leaves out; it is
 * registered here, as the codec registers its decoder.
 */
static void
register_hevc_encoder(void)
{
	void *codec = dlopen("/System/Library/VideoCodecs/VCPHEVC.videocodec", RTLD_NOW | RTLD_LOCAL);
	void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_NOW | RTLD_GLOBAL);
	void *create = codec != NULL ? dlsym(codec, "HEVCVideoEncoder_CreateInstance") : NULL;
	int (*register_encoder)(uint32_t, CFDictionaryRef, void *) = vt != NULL ? dlsym(vt, "VTRegisterVideoEncoderWithInfo") : NULL;
	CFStringRef *id_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderID") : NULL;
	CFStringRef *name_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_EncoderName") : NULL;
	CFStringRef *hardware_key = vt != NULL ? dlsym(vt, "kVTVideoEncoderList_IsHardwareAccelerated") : NULL;

	if (create == NULL || register_encoder == NULL || id_key == NULL || name_key == NULL || hardware_key == NULL) {
		say("darwin: cameracaptured: no software HEVC encoder to register\n");
		return;
	}
	const void *keys[] = { *id_key, *name_key, *hardware_key };
	const void *values[] = { CFSTR("com.apple.videotoolbox.videoencoder.hevc.vcp"), CFSTR("HEVC (VCPHEVC, software)"),
		kCFBooleanFalse };
	CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, 3, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	int status = register_encoder('hvc1', info, create);

	CFRelease(info);
	say("darwin: cameracaptured: the software HEVC encoder registered for 'hvc1' (%d)\n", status);
}

#ifdef DARWIN_IOS18
/*
 * A film's encoder: the software HEVC one takes seconds of processor time a 1080p picture (a film of 7 s was not done after
 * two minutes), and iOS 18 has no software H.264 one. libdarwin-h264.dylib (components/h264: OpenH264) is registered for
 * 'avc1', and a film asked for in HEVC is made in H.264: its settings' codec is changed as the recording begins, and of
 * the compression settings only what both codecs know stays (the bit rate half as much again, as H.264 wants more).
 */
typedef id (*id_getter)(id, SEL);
static id_getter original_video_settings;
static bool h264_ready;

static void
register_h264_encoder(void)
{
	void *library = dlopen("/darwin/lib/libdarwin-h264.dylib", RTLD_NOW | RTLD_LOCAL);
	int (*enter)(void) = library != NULL ? dlsym(library, "darwin_h264_register") : NULL;

	h264_ready = enter != NULL && enter() == 0;
	if (!h264_ready) {
		say("darwin: cameracaptured: no H.264 encoder (%s): films stay HEVC, which is far too slow here\n",
		    library == NULL ? dlerror() : "it did not register");
	}
}

static id
video_settings(id self, SEL selector)
{
	id was = original_video_settings(self, selector);
	CFDictionaryRef settings = (CFDictionaryRef)was, compression;
	CFMutableDictionaryRef made, plain;
	CFTypeRef codec;
	static const CFStringRef kept[] = { CFSTR("ExpectedFrameRate"), CFSTR("ExpectedSourceFrameRate"), CFSTR("MaxKeyFrameInterval"),
		CFSTR("MaxKeyFrameIntervalDuration"), CFSTR("RealTime") };
	static bool said;
	double bitrate = 0;

	if (!h264_ready || settings == NULL || CFGetTypeID(settings) != CFDictionaryGetTypeID()) {
		return was;
	}
	codec = CFDictionaryGetValue(settings, CFSTR("AVVideoCodecKey"));
	if (!said) {
		CFStringRef text = CFStringCreateWithFormat(NULL, NULL, CFSTR("%@"), settings);
		char line[900];

		said = true;
		if (text != NULL && CFStringGetCString(text, line, sizeof(line), kCFStringEncodingUTF8)) {
			for (char *c = line; *c != 0; c++) {
				*c = *c == '\n' ? ' ' : *c;
			}
			say("darwin: cameracaptured: a film's settings as asked for: %s\n", line);
		}
		if (text != NULL) {
			CFRelease(text);
		}
	}
	if (codec == NULL || CFGetTypeID(codec) != CFStringGetTypeID() || !CFEqual(codec, CFSTR("hvc1"))) {
		return was;
	}
	made = CFDictionaryCreateMutableCopy(NULL, 0, settings);
	CFDictionarySetValue(made, CFSTR("AVVideoCodecKey"), CFSTR("avc1"));
	compression = CFDictionaryGetValue(settings, CFSTR("AVVideoCompressionPropertiesKey"));
	plain = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	if (compression != NULL && CFGetTypeID(compression) == CFDictionaryGetTypeID()) {
		CFTypeRef rate = CFDictionaryGetValue(compression, CFSTR("AverageBitRate"));

		for (size_t i = 0; i < sizeof(kept) / sizeof(kept[0]); i++) {
			CFTypeRef value = CFDictionaryGetValue(compression, kept[i]);

			if (value != NULL) {
				CFDictionarySetValue(plain, kept[i], value);
			}
		}
		if (rate != NULL && CFGetTypeID(rate) == CFNumberGetTypeID() && CFNumberGetValue(rate, kCFNumberDoubleType, &bitrate) && bitrate > 0) {
			CFNumberRef more;

			bitrate *= 1.5;
			more = CFNumberCreate(NULL, kCFNumberDoubleType, &bitrate);
			CFDictionarySetValue(plain, CFSTR("AverageBitRate"), more);
			CFRelease(more);
		}
	}
	CFDictionarySetValue(plain, CFSTR("AllowFrameReordering"), kCFBooleanFalse);
	CFDictionarySetValue(plain, CFSTR("ProfileLevel"), CFSTR("H264_Baseline_AutoLevel"));
	CFDictionarySetValue(made, CFSTR("AVVideoCompressionPropertiesKey"), plain);
	CFRelease(plain);
	return ((id (*)(id, SEL))objc_msgSend)((id)made, sel_registerName("autorelease"));
}
#endif

/*
 * iOS 18: the preview's photographic styles and portrait lighting put a "Segmentation Node" before the preview: a
 * mask of the persons, made by the Neural Engine. There is none here: the mask had no format, and the graph's build
 * ended in an exception ("Passthrough outputs are supposed to have a non-nil format"). The preview is made without
 * styles, and the formats say (NaN) that they have no portrait lighting strength of their own.
 */
static BOOL
no_preview_styles(__unused id self, __unused SEL selector)
{
	return NO;
}

static float
no_lighting_strength(__unused id self, __unused SEL selector)
{
	return __builtin_nanf("");
}

static bool
replace_class_method(const char *class_name, const char *selector, const char *types, IMP with, IMP *original)
{
	Class cls = objc_getClass(class_name);
	Method m = cls ? class_getClassMethod(cls, sel_registerName(selector)) : NULL;

	if (!types_are(m, types)) {
		say("darwin: cameracaptured: no +[%s %s] of type %s: left alone\n", class_name, selector, types);
		return false;
	}
	if (original != NULL) {
		*original = method_getImplementation(m);
	}
	method_setImplementation(m, with);
	return true;
}

static void
camera_init(void)
{
	IMP was;

	if (!replace_class_method("BWFigCaptureDeviceVendor", "sharedCaptureDeviceVendorWithDefaultDeviceCreateFunction:",
	    "@@:^?", (IMP)vendor_factory, &was)) {
		say("darwin: cameracaptured: the camera is left alone\n");
		return;
	}
	original_factory = (factory_fn)was;
	replace("FigVideoCaptureConnectionConfiguration", "videoStabilizationMethod", "i@:", (IMP)no_stabilization, NULL);
	replace("FigVideoCaptureConnectionConfiguration", "videoStabilizationType", "i@:", (IMP)no_stabilization, NULL);
	if (replace("BWAudioSourceNode", "start:", "B@:^@", (IMP)audio_source_start, &was)) {
		original_audio_start = (start_fn)was;
	}
#ifdef DARWIN_IOS18
	register_h264_encoder();
	if (replace("FigCaptureMovieFileRecordingSettings", "videoSettings", "@@:", (IMP)video_settings, &was)) {
		original_video_settings = (id_getter)was;
	}
	if (replace("FigCaptureSessionConfiguration", "initWithXPCEncoding:", "@@:@", (IMP)session_init, &was)) {
		original_session_init = (init_xpc_fn)was;
	}
#endif
	if (replace("FigCaptureStillImageSettings", "qualityPrioritization", "i@:", (IMP)quality_prioritization, &was)) {
		original_quality = (int_getter)was;
	}
	if (replace("FigCaptureSourceAttributes", "stillImageNoiseReductionAndFusionScheme", "i@:", (IMP)fusion_scheme, &was)) {
		original_scheme = (int_getter)was;
	}
	if (replace_class_method("NSDictionary", "dictionaryWithContentsOfURL:", "@@:@", (IMP)dictionary_from_url, &was)) {
		original_dictionary_url = (from_url_fn)was;
	}
	if (replace_class_method("FigCaptureFlatPlist", "flatPlistWithContentsOfURL:", "@@:@", (IMP)flat_from_url, &was)) {
		original_flat_url = (from_url_fn)was;
	}
	replace("FigCaptureSourceVideoFormat", "usesPacked10BitFirmwareStillImageOutputPixelFormat", "B@:",
	    (IMP)no_packed_stills, NULL);
	replace("FigCaptureSourceVideoFormat", "isHDRSupported", "B@:", (IMP)no_hdr, NULL);
	replace("FigCaptureVideoPreviewSinkConfiguration", "semanticStyleRenderingEnabled", "B@:",
	    (IMP)no_preview_styles, NULL);
	replace("FigCaptureSourceVideoFormat", "defaultPortraitLightingEffectStrength", "f@:",
	    (IMP)no_lighting_strength, NULL);
	replace("BWGNRNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)gnr_render, NULL);
	/*
	 * The preview stitcher joins the wide camera's preview with the ultra wide's (the frame's outside); there is
	 * one camera here, and its Core Image kernels (BWPreviewStitcherNodeCoreImageArchive's, compiled anew by
	 * our Metal compiler) gave pictures of zeros: the preview's frames were displayed (BWImageQueueSinkNode, about
	 * 8 a second) and every one of them was black, green where the zoom button's glass took its colour. The wide
	 * camera's buffer is passed on as it is; the Preview Scaler after it makes it the preview's size.
	 */
	replace("BWPreviewStitcherNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)gnr_render, NULL);
	if (replace("BWNodeOutput", "emitSampleBuffer:", "v@:^{}", (IMP)emit_sample_buffer, &was)) {
		original_emit = (emit_fn)was;
	}
	replace_class_method("BWCoreImageFilterRenderer", "prewarmPortraitFilterVersion:semanticStyleFilters:", "v@:IB",
	    (IMP)no_prewarm, NULL);
	preview_path();
	register_hevc_encoder();
	say("darwin: cameracaptured: the camera is the kernel's (/dev/darwin-camera)\n");
}

/*
 * The Preview Scaler (a BWPixelTransferNode of the preview sink, crop mode 1) crops each buffer to the rect in its
 * metadata ("FinalCropRect"), which the preview stitcher wrote NaN (its camera information has no base zoom factor
 * here): the transfer from a NaN rect is -21774 and the preview stays dark. In crop mode 0 the node takes the whole
 * buffer: the preview is the camera's picture as it is, its overscan included, but a picture.
 */
typedef void (*crop_mode_fn)(id, SEL, int);
static crop_mode_fn original_set_crop_mode;
static char preview_scaler_key;         /* (on the nodes that are one: preview_proportions()) */

/*
 * The stitcher, passed by (below), also turned the camera's landscape buffer (4032x3024) into the preview's
 * portrait (828x1792), by the rotation the graph gives it (setRotationDegrees:). Passed by, the Preview Scaler
 * scaled the landscape buffer into the portrait one and wrote only bands of it: the rest of each frame stayed the
 * YCbCr black of an unwritten buffer (logs/054046-run.log, fb_yuv's profile). The rotation is handed to the
 * Preview Scaler instead.
 */
typedef void (*rotation_fn)(id, SEL, int);
static rotation_fn original_stitcher_rotation;
static int stitcher_rotation = -1;

static void
stitcher_set_rotation(id self, SEL sel, int degrees)
{
	stitcher_rotation = degrees;
	original_stitcher_rotation(self, sel, degrees);
}

/* ...and its mirroring, of the front camera's preview: a preview turned by 270 degrees and not mirrored stands on its head */
typedef void (*flip_fn)(id, SEL, BOOL);
static flip_fn original_stitcher_flip_h, original_stitcher_flip_v;
static BOOL stitcher_flip_h, stitcher_flip_v;

static void
stitcher_set_flip_h(id self, SEL sel, BOOL flip)
{
	stitcher_flip_h = flip;
	original_stitcher_flip_h(self, sel, flip);
}

static void
stitcher_set_flip_v(id self, SEL sel, BOOL flip)
{
	stitcher_flip_v = flip;
	original_stitcher_flip_v(self, sel, flip);
}

static bool
is_preview_scaler(id node)
{
	SEL name = sel_registerName("name");
	CFTypeRef is = class_respondsToSelector(object_getClass(node), name) ? (CFTypeRef)((id (*)(id, SEL))objc_msgSend)(node, name) : NULL;

	return is == NULL || CFGetTypeID(is) != CFStringGetTypeID() || !CFEqual(is, CFSTR("Movie File Zoomer"));
}

static void
set_crop_mode(id self, SEL sel, int mode)
{
	static int told;

	if (mode == 1 && !told) {
		told = 1;
		say("darwin: cameracaptured: a pixel transfer's crop mode 1 (the buffer's FinalCropRect) taken as 0\n");
	}
	original_set_crop_mode(self, sel, mode == 1 ? 0 : mode);
	/* (the Preview Scaler alone: iOS 18's "Movie File Zoomer" is one of these with that crop mode too, and a film is not turned) */
	if (mode == 1 && is_preview_scaler(self)) {
		objc_setAssociatedObject(self, &preview_scaler_key, (id)kCFBooleanTrue, OBJC_ASSOCIATION_ASSIGN);
		SEL rotate = sel_registerName("setRotationDegrees:");
		int degrees = stitcher_rotation >= 0 ? stitcher_rotation : 90;

		if (class_respondsToSelector(object_getClass(self), rotate)) {
			((void (*)(id, SEL, int))objc_msgSend)(self, rotate, degrees);
			((void (*)(id, SEL, BOOL))objc_msgSend)(self, sel_registerName("setFlipHorizontal:"), stitcher_flip_h);
			((void (*)(id, SEL, BOOL))objc_msgSend)(self, sel_registerName("setFlipVertical:"), stitcher_flip_v);
			say("darwin: cameracaptured: the Preview Scaler turns the camera's buffer by %d degrees (the stitcher's, which is "
			    "passed by%s)%s%s\n", degrees, stitcher_rotation >= 0 ? "" : "; none given yet: 90",
			    stitcher_flip_h ? ", mirrored across" : "", stitcher_flip_v ? ", mirrored down" : "");
		} else {
			say("darwin: cameracaptured: the Preview Scaler has no setRotationDegrees: the preview stays unturned\n");
		}
	}
}

/*
 * The preview's proportions. The stitcher put the camera's 4:3 picture (1104x828) into the middle of a buffer as tall
 * as the iPhone's screen (828x1792), and Camera.app shows the buffer's middle. The Preview Scaler, in crop mode 0 in its
 * place, scales the picture over the whole buffer: 1.62 times as tall as it is (measured on the phone, the preview
 * beside the photograph). Its crop mode 2 draws into the middle "validOutputDimensions" of its output instead: here the
 * picture's, turned, as wide as the output. The node's input format says the stitcher's size, not the camera's
 * (the stitcher being passed by), so it is each buffer's own that is asked, and the live settings that are set.
 * What of the buffer is drawn is its metadata's "ValidBufferRect", without which mode 2 is mode 0.
 */
struct dimensions { int width, height; };
typedef void (*render_fn)(id, SEL, CMSampleBufferRef, id);
static render_fn original_render;

static unsigned long long
number_of(id object, const char *name)
{
	SEL sel = sel_registerName(name);

	return object != NULL && class_respondsToSelector(object_getClass(object), sel) ? ((unsigned long long (*)(id, SEL))objc_msgSend)(object, sel) : 0;
}

static id
object_of(id object, const char *name)
{
	return (id)(uintptr_t)number_of(object, name);
}

static void
preview_proportions(id self, CMSampleBufferRef buffer, CVImageBufferRef picture)
{
	static struct dimensions told;
	Class cls = object_getClass(self);
	Ivar mode = class_getInstanceVariable(cls, "_liveCropMode"), dimensions = class_getInstanceVariable(cls, "_liveValidOutputDimensions");
	id format = object_of(object_of(self, "input"), "format");
	size_t in_w = CVPixelBufferGetWidth(picture), in_h = CVPixelBufferGetHeight(picture);
	size_t out_w = (size_t)number_of(self, "outputWidth"), out_h = (size_t)number_of(self, "outputHeight");

	if (out_w == 0 || out_h == 0) {
		out_w = (size_t)number_of(format, "width"), out_h = (size_t)number_of(format, "height");
	}
	if (mode == NULL || dimensions == NULL || in_h == 0 || in_w <= in_h || out_w == 0 || out_h <= out_w) {
		return;
	}
	size_t tall = (out_w * in_w / in_h + 1) & ~(size_t)1;

	if (tall >= out_h) {
		return;
	}
	struct dimensions valid = { (int)out_w, (int)tall };
	CFMutableDictionaryRef metadata = (CFMutableDictionaryRef)CMGetAttachment(buffer, CFSTR("MetadataDictionary"), NULL);

	if (metadata == NULL || CFGetTypeID(metadata) != CFDictionaryGetTypeID()) {
		return;
	}
	if (!CFDictionaryContainsKey(metadata, CFSTR("ValidBufferRect"))) {
		CFDictionaryRef all = CGRectCreateDictionaryRepresentation(CGRectMake(0, 0, (CGFloat)in_w, (CGFloat)in_h));

		if (all == NULL) {
			return;
		}
		CFDictionarySetValue(metadata, CFSTR("ValidBufferRect"), all);
		CFRelease(all);
	}
	*(struct dimensions *)((char *)self + ivar_getOffset(dimensions)) = valid;
	*(int *)((char *)self + ivar_getOffset(mode)) = 2;
	if (told.width != valid.width || told.height != valid.height) {
		told = valid;
		say("darwin: cameracaptured: the preview: %zux%zu into the middle %dx%d of %zux%zu\n", in_w, in_h, valid.width, valid.height,
		    out_w, out_h);
	}
}

static void
render_preview(id self, SEL sel, CMSampleBufferRef buffer, id input)
{
	CVImageBufferRef picture = buffer != NULL && objc_getAssociatedObject(self, &preview_scaler_key) != NULL ?
	    CMSampleBufferGetImageBuffer(buffer) : NULL;

	if (picture != NULL) {
		preview_proportions(self, buffer, picture);
	}
	original_render(self, sel, buffer, input);
}

/*
 * ...and where in the buffer the picture stands: Camera.app's window is not in the buffer's middle (its photograph's is
 * above it, over the taller controls). It says the middle of the picture as a part of the buffer's height
 * (0.4431 for a photograph, 0.5033 for a film, a few between them as one becomes the other) to the stitcher, which is passed by.
 */
typedef void (*place_fn)(id, SEL, double, CGPoint, double, void *, id);
static place_fn original_place;
static _Atomic double picture_center = 0.5;

static void
stitcher_place(id self, SEL sel, double ratio, CGPoint center, double complete, void *reference, id fence)
{
	if (center.x > 0 && center.x < 1) {
		picture_center = center.x;
	}
	original_place(self, sel, ratio, center, complete, reference, fence);
}

/* rows from..to of a 4:2:0 buffer black */
static void
rows_black(CVPixelBufferRef pb, size_t from, size_t to, bool video_range)
{
	if (to > from) {
		size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), uvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);

		memset((uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 0) + from * ys, video_range ? 16 : 0, (to - from) * ys);
		memset((uint8_t *)CVPixelBufferGetBaseAddressOfPlane(pb, 1) + from / 2 * uvs, 128, (to - from) / 2 * uvs);
	}
}

/* the Preview Scaler's picture, drawn in its buffer's middle, moved to where the application's window is; the rest black */
static void
preview_to_its_place(id output, CMSampleBufferRef buffer)
{
	id node = object_of(output, "node");

	if (node == NULL || objc_getAssociatedObject(node, &preview_scaler_key) == NULL) {
		return;
	}
	Ivar mode = class_getInstanceVariable(object_getClass(node), "_liveCropMode");
	Ivar dimensions = class_getInstanceVariable(object_getClass(node), "_liveValidOutputDimensions");
	CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(buffer);

	if (pb == NULL || mode == NULL || dimensions == NULL || *(int *)((char *)node + ivar_getOffset(mode)) != 2) {
		return;
	}
	uint32_t pf = CVPixelBufferGetPixelFormatType(pb);
	size_t height = CVPixelBufferGetHeight(pb) & ~(size_t)1;
	size_t tall = (size_t)((struct dimensions *)((char *)node + ivar_getOffset(dimensions)))->height;

	if ((pf != '420f' && pf != '420v') || CVPixelBufferGetPlaneCount(pb) != 2 || tall == 0 || (tall & 1) || tall >= height ||
	    CVPixelBufferLockBaseAddress(pb, 0) != kCVReturnSuccess) {
		return;
	}
	uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb, 0), *uv = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
	size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), uvs = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
	size_t from = (height - tall) / 2 & ~(size_t)1;
	double top = picture_center * (double)height - (double)tall / 2;
	size_t to = top <= 0 ? 0 : (size_t)top & ~(size_t)1;

	to = to > height - tall ? height - tall : to;
	if (y != NULL && uv != NULL) {
		if (to != from) {
			memmove(y + to * ys, y + from * ys, tall * ys);
			memmove(uv + to / 2 * uvs, uv + from / 2 * uvs, tall / 2 * uvs);
		}
		rows_black(pb, 0, to, pf == '420v');
		rows_black(pb, to + tall, height, pf == '420v');
	}
	CVPixelBufferUnlockBaseAddress(pb, 0);
}

static void
preview_path(void)
{
	IMP crop, rotation;

	if (replace("BWPreviewStitcherNode", "setRotationDegrees:", "v@:i", (IMP)stitcher_set_rotation, &rotation)) {
		original_stitcher_rotation = (rotation_fn)rotation;
	}

	if (replace("BWPreviewStitcherNode", "setFlipHorizontal:", "v@:B", (IMP)stitcher_set_flip_h, &rotation)) {
		original_stitcher_flip_h = (flip_fn)rotation;
	}
	if (replace("BWPreviewStitcherNode",
	    "setPrimaryCaptureRectAspectRatio:center:trueVideoTransitionPercentComplete:trueVideoTransitionReferenceSampleBuffer:fencePortSendRight:",
	    "v@:d{}d^{}@", (IMP)stitcher_place, &rotation)) {
		original_place = (place_fn)rotation;
	}
	if (replace("BWPreviewStitcherNode", "setFlipVertical:", "v@:B", (IMP)stitcher_set_flip_v, &rotation)) {
		original_stitcher_flip_v = (flip_fn)rotation;
	}
	if (replace("BWPixelTransferNode", "setCropMode:", "v@:i", (IMP)set_crop_mode, &crop)) {
		original_set_crop_mode = (crop_mode_fn)crop;
		if (replace("BWPixelTransferNode", "renderSampleBuffer:forInput:", "v@:^{}@", (IMP)render_preview, &crop)) {
			original_render = (render_fn)crop;
		}
	}
}

/* CMCapture may come after this library: the methods are replaced once its classes are there */
static void
image_added(__unused const struct mach_header *header, __unused intptr_t slide)
{
	static bool done;

	if (done || objc_getClass("BWFigCaptureDeviceVendor") == NULL) {
		return;
	}
	done = true;
	if (torch >= 0) {
		flashlight_init();
	}
	if (camera) {
		camera_init();
	}
}

__attribute__((constructor)) static void
capture_init(void)
{
	torch = open("/dev/darwin-torch", O_WRONLY);
	camera = access("/dev/darwin-camera", F_OK) == 0;
	if (torch < 0 && !camera) {
		return;                 /* neither a flashlight (torch=3) nor a camera (cam=5) in the kernel: Apple's code */
	}
	_dyld_register_func_for_add_image(image_added);
}
