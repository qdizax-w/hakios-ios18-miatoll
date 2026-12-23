/*
 * libdarwin-coreimage.dylib: Core Image drawing on the processor, in the programs that have nothing else to draw with.
 *
 * There is no Metal device here, and -[CIContext initWithOptions:] of iOS 18 then answers nil ("No supported back-end
 * renderer is usable"). iconservicesagent makes the dark and the tinted icons of the home screen with Core Image: without a
 * context it handed out black squares (18.7.8 on a miatoll). iOS 18 does have a renderer that needs no GPU, all of it
 * compiled code: it is what widget extensions get, which may not use the GPU (a bundle NAME.appex whose Info.plist says
 * com.apple.widgetkit-extension; asked once a program). The answer to that question is made yes here, and every context
 * of the program is one of those.
 *
 * Applications draw with it too, and some do not look at what they got: with AirPods paired, Settings ended at every
 * start (HeadphoneManager's picture of them, a symbol drawn by IconFoundation: "No Metal renderer available", then a
 * nil unwrapped in Swift). So the library is in every application of the system, and waits: the Metal device is asked
 * for when the program makes its first context, not as it starts, and one that makes none pays nothing.
 *
 * Where the answer is kept is read from the code that asks for it: the method's sixth call, whose function is
 *	adrp x8, ONCE@PAGE; ldr x8, [x8, ONCE]; cmn x8, #1; b.ne ...; adrp x8, ANSWER@PAGE; ldrb w0, [x8, ANSWER]; ret
 * Another build whose code does not look like that is left alone, and says so.
 */
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <ptrauth.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

static void
say(const char *text)
{
	write(2, text, strlen(text));
}

/* the address `adrp x8' and the unsigned offset of the load after it name; 0: they are other instructions */
static uint64_t
named(const uint32_t *code, uint32_t load, unsigned shift)
{
	uint64_t page = (uint64_t)(uintptr_t)code & ~0xfffull;
	int64_t pages = (int64_t)((((code[0] >> 5) & 0x7ffff) << 2) | ((code[0] >> 29) & 3));

	if ((code[0] & 0x9f00001f) != 0x90000008 || (code[1] & 0xffc003ff) != load) {
		return 0;
	}
	pages = (pages ^ (1 << 20)) - (1 << 20);
	return page + (uint64_t)(pages * 4096) + ((uint64_t)((code[1] >> 10) & 0xfff) << shift);
}

/* the function that answers "is this a program without a GPU?", found among the first calls of -initWithOptions: */
static const uint32_t *
the_question(const uint32_t *method, uint64_t *answer)
{
	for (unsigned i = 0; i < 64; i++) {
		int64_t words = method[i] & 0x3ffffff;
		const uint32_t *f;

		/* its result is tested as a bool and leads on to the software renderer: tbnz w0, #0 */
		if ((method[i] & 0xfc000000) != 0x94000000 || (method[i + 1] & 0xfff8001f) != 0x37000000) {
			continue;
		}
		words = (words ^ (1 << 25)) - (1 << 25);
		f = method + i + words;
		if (named(f, 0xf9400108, 3) != 0 && f[2] == 0xb100051f && (f[3] & 0xff00001f) == 0x54000001 &&
		    (*answer = named(f + 4, 0x39400100, 0)) != 0 && f[6] == 0xd65f03c0) {
			return f;
		}
	}
	return NULL;
}

static IMP make_context;                /* -[CIContext initWithOptions:], as Core Image has it */

/* the program's first context is asked for: with no Metal device, Core Image is told to draw on the processor */
static void
choose(void)
{
	void *metal = dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_LAZY);
	void *(*device)(void) = metal != NULL ? (void *(*)(void))dlsym(metal, "MTLCreateSystemDefaultDevice") : NULL;
	const uint32_t *question;
	uint64_t answer = 0;

	if (device != NULL && device() != NULL) {
		return;                         /* (a GPU for Metal: Core Image has its own way) */
	}
	question = the_question((const uint32_t *)ptrauth_strip((void *)make_context, ptrauth_key_function_pointer), &answer);
	if (question == NULL) {
		say("darwin: Core Image: this build's choice of a renderer is not the known one: left alone\n");
		return;
	}
	/* (asked first, so that its once is over and the answer stays) */
	((bool (*)(void))ptrauth_sign_unauthenticated((void *)(uintptr_t)question, ptrauth_key_function_pointer, 0))();
	*(volatile uint8_t *)(uintptr_t)answer = 1;
	say("darwin: Core Image draws on the processor here (no Metal device)\n");
}

static id
our_init_with_options(id self, SEL _cmd, id options)
{
	static dispatch_once_t chosen;

	dispatch_once(&chosen, ^{ choose(); });
	return ((id (*)(id, SEL, id))make_context)(self, _cmd, options);
}

__attribute__((constructor)) static void
coreimage_init(void)
{
	Method method;

	(void)dlopen("/System/Library/Frameworks/CoreImage.framework/CoreImage", RTLD_LAZY);
	method = class_getInstanceMethod(objc_getClass("CIContext"), sel_registerName("initWithOptions:"));
	if (method == NULL) {
		say("darwin: Core Image: no -[CIContext initWithOptions:]: left alone\n");
		return;
	}
	make_context = method_getImplementation(method);
	method_setImplementation(method, (IMP)our_init_with_options);
}
