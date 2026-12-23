/*
 * libdarwin-backlight.dylib: inside SpringBoard, a display that says it has changed mode.
 *
 * BacklightServicesHost asks CoreBrightness to take the panel to a display mode (on, dimmed, off:
 * -[BLSHOSDisplayInterface transitionToDisplayMode:withDuration:didChangeAlwaysOnBrightnessCurve:])
 * and waits for -[BLSHOSDisplayInterface didCompleteTransitionToDisplayMode:withError:]. That answer
 * comes from the display driver through CoreBrightness, and this phone's panel has no such driver:
 * the panel is on all the time and nothing ever answers. Darwin 27's backlight watchdog then aborts
 * SpringBoard ("BLS CB_DM watchdog: OSDI:...:LCD transitionToDisplayMode:ActiveOn withDuration:0.167400s"),
 * over and over, and the screen stays black.
 *
 * Here the request still goes where it went, and once its ramp is over the interface is told it is
 * done on SpringBoard's main queue, as the driver would. A transition that a newer one replaces before
 * its ramp is over is told done as the newer one begins: each is told in the order it was asked for, and
 * the mode Darwin hears completed last is the one it asked for last (a short "on" after a long "off"
 * would otherwise be completed first, and the stale "off" after it).
 *
 * iOS 18 has the same request in another class, without the block (-[BLSHBacklightOSInterfaceProvider
 * transitionToDisplayMode:withDuration:]), and ends it itself, by a timer as long as the ramp, where CoreBrightness
 * has no display state client (its _displayStateClientSupported: NO). There only the panel is left to follow; told a
 * second time, its state machine would hear the end of a change it is not in.
 *
 * With display modes that complete, SpringBoard's idle timer does what it does on a phone: the lock
 * screen dims and goes dark some ten seconds after the last touch. On this phone that came seconds after
 * the first frame (the user interface takes minutes to come up), and the panel cannot really dim. Every
 * timeout of -[SBBacklightIdleTimer _effectiveTimeoutForBaseTimeout:] (dim, sleep) is a day longer:
 * the screen stays lit until the side button turns it off. Boot-arg bl_idle=1, for a board whose panel dims and goes
 * dark: the timeouts are Darwin's own (Settings' Auto-Lock), but for those set while the user interface is still coming up,
 * which are five minutes longer.
 *
 * The panel follows the display mode as well, through the kernel's backlight (hw.backlight.power,
 * Documentation/backlight.md): a mode named Off makes the panel dark when its ramp is over, one with Dim in
 * its name dims it, any other lights it at once. The names are Darwin's own (its function that names a mode,
 * the one the watchdog's "ActiveOn" comes from), so no number of Apple's enumeration is assumed; where that
 * function is not found the panel is left as it is. iOS 18's class is asked for CoreBrightness's modes, which that
 * function does not name (its 3 is "AlwaysOnLive", where the class's own log has "ActiveOn"): there the names are the
 * class's, copied (modes_18). Boot-arg bl_trace=1 logs every mode asked for.
 *
 * Methods are found by name and checked by their type encoding; a build where they differ is left
 * alone and says so.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

typedef void (*transition_fn)(id, SEL, long long, double, id);
typedef void (*transition_18_fn)(id, SEL, long long, double);
typedef void (*complete_fn)(id, SEL, long long, id);

typedef double (*timeout_fn)(id, SEL, double);

typedef CFStringRef (*mode_name_fn)(long long);

static IMP original_transition;
static Ivar driver_answers;             /* iOS 18: whether CoreBrightness has a display driver to end a change (BOOL) */
static mode_name_fn mode_name;
static bool trace;
static bool idle_own;                   /* bl_idle=1: the idle timer's own timeouts */
static CFAbsoluteTime started;          /* when this SpringBoard began */
static timeout_fn original_timeout;
static SEL complete_sel;

static void
say(const char *text)
{
	write(2, text, strlen(text));
}

/*
 * a method's type encoding without the offsets ("v40@0:8q16d24@?32" -> "v@:qd@?"); what is checked:
 * (mode, ramp duration, the block told of a new always-on brightness curve) and (mode, error)
 */
static bool
types_of(Method m, char *out, size_t size)
{
	const char *t = method_getTypeEncoding(m);
	size_t n = 0;

	if (t == NULL) {
		return false;
	}
	for (; *t != '\0' && n + 1 < size; t++) {
		if (*t < '0' || *t > '9') {
			out[n++] = *t;
		}
	}
	out[n] = '\0';
	return true;
}

/* the mode: an integer of either width */
static bool
is_integer(char c)
{
	return c == 'q' || c == 'Q' || c == 'i' || c == 'I';
}

/* the kernel's backlight: 0 dark, 1 lit, 2 dimmed (nothing happens where the kernel has none) */
static void
set_power(int power)
{
	sysctlbyname("hw.backlight.power", NULL, NULL, &power, sizeof(power));
}

/* CoreBrightness's display modes, as BLSHBacklightOSInterfaceProvider names them in its log (iOS 18.7.8) */
static const char *const modes_18[] = { "Off", "AlwaysOn", "Suppressed", "ActiveOn", "Dimmed" };

/* what a display mode means for the panel, by Darwin's name for it: -1 when it cannot be told */
static int
power_for(long long mode)
{
	char name[64] = "";
	int power = -1;

	if (driver_answers != NULL) {
		if (mode >= 0 && mode < (long long)(sizeof(modes_18) / sizeof(modes_18[0]))) {
			strlcpy(name, modes_18[mode], sizeof(name));
		}
	} else {
		CFStringRef text = mode_name ? mode_name(mode) : NULL;

		if (text != NULL && CFGetTypeID(text) == CFStringGetTypeID()) {
			CFStringGetCString(text, name, sizeof(name), kCFStringEncodingUTF8);
		}
	}
	if (name[0] != '\0') {
		power = strstr(name, "Off") != NULL ? 0 : strstr(name, "Dim") != NULL ? 2 : 1;
	}
	if (trace) {
		char line[128];

		snprintf(line, sizeof(line), "darwin: SpringBoard: display mode %lld (%s): panel %s\n", mode, name[0] ? name : "?",
		    power == 0 ? "dark" : power == 2 ? "dimmed" : power == 1 ? "lit" : "left alone");
		say(line);
	}
	return power;
}

static bool mode_is_32;                 /* the methods take the mode as a 32-bit integer (their type says i or I) */
static volatile long transitions;       /* how many have begun: a ramp's end acts only if no other began since */

/*
 * The transition whose completion has not been told yet: at most one, the newest; touched on the main queue only.
 * Its interface is kept (retained) until it is told.
 */
static struct {
	id interface;
	long long mode;
	long number;                    /* its place in `transitions`; 0: none */
} pending;
static long begun;                      /* the newest transition the main queue has taken in */

static void
complete(id interface, long long mode)
{
	((complete_fn)objc_msgSend)(interface, complete_sel, mode, nil);
	CFRelease((CFTypeRef)interface);
}

/* (cleared before the interface is told: what it does then may begin the next transition) */
static void
complete_pending(void)
{
	id interface = pending.interface;

	if (pending.number == 0) {
		return;
	}
	pending.number = 0;
	pending.interface = nil;
	complete(interface, pending.mode);
}

/* A change to `mode' begins: its number, and in `power' what it means for the panel (power_for()) */
static long
begin(long long mode, int *power)
{
	long mine;

	*power = power_for(mode);
	mine = __atomic_add_fetch(&transitions, 1, __ATOMIC_SEQ_CST);
	if (*power > 0) {
		set_power(*power);              /* lit or dimmed from the start of the ramp */
	}
	return mine;
}

/*
 * The end of the ramp of an "off": dark -- unless the display was turned on again meanwhile: an "off" whose ramp ends
 * after an "on" would leave the panel dark with Darwin believing it lit
 */
static void
darken(int power, long mine)
{
	if (power == 0 && __atomic_load_n(&transitions, __ATOMIC_SEQ_CST) == mine) {
		set_power(0);
	}
}

/* The change asked for is told complete when its ramp is over, and the panel goes dark then if it was an "off" */
static void
end_after_ramp(id self, long long mode, double duration, int power, long mine)
{
	/* (the object kept until its transition has been told complete: a block of C does not keep it) */
	CFRetain((CFTypeRef)self);
	/*
	 * The one this replaces is told now, ahead of this one: the main queue runs this before the end of this one's
	 * ramp, which is put on it after. One that comes in behind a newer one (begun on another thread) is told at once.
	 */
	dispatch_async(dispatch_get_main_queue(), ^{
		if (mine < begun) {
			complete(self, mode);
			return;
		}
		begun = mine;
		complete_pending();
		pending.interface = self;
		pending.mode = mode;
		pending.number = mine;
	});
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(duration * 1e9)),
	    dispatch_get_main_queue(), ^{
		if (pending.number != mine) {
			return;                 /* replaced, and told so when the next one began */
		}
		darken(power, mine);
		complete_pending();
	});
}

static void
transition(id self, SEL selector, long long mode, double duration, id curve_changed)
{
	int power;
	long mine;

	if (mode_is_32) {
		mode = (int)mode;               /* (the upper half of the register is not the method's to read) */
	}
	mine = begin(mode, &power);
	((transition_fn)original_transition)(self, selector, mode, duration, curve_changed);
	end_after_ramp(self, mode, duration, power, mine);
}

/* iOS 18's: ended by itself where there is no display driver to end it, and only the panel to follow then */
static void
transition_18(id self, SEL selector, long long mode, double duration)
{
	int power;
	long mine;

	if (mode_is_32) {
		mode = (int)mode;
	}
	mine = begin(mode, &power);
	((transition_18_fn)original_transition)(self, selector, mode, duration);
	if (*((const unsigned char *)self + ivar_getOffset(driver_answers)) != 0) {
		end_after_ramp(self, mode, duration, power, mine);
	} else if (power == 0) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(duration * 1e9)), dispatch_get_main_queue(), ^{
			darken(power, mine);
		});
	}
}

/* Darwin's function that names a display mode, by the names it has had */
static void
mode_name_init(void)
{
	static const char *const names[] = {
		"NSStringFromBLSBacklightDisplayMode", "NSStringFromBLSDisplayMode", "NSStringFromBLSHDisplayMode",
		"BLSBacklightDisplayModeDescription",
	};
	char arguments[1024], line[160];
	size_t size = sizeof(arguments);

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
		arguments[sizeof(arguments) - 1] = '\0';
		trace = strstr(arguments, "bl_trace=1") != NULL;
		idle_own = strstr(arguments, "bl_idle=1") != NULL;
	}
	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]) && mode_name == NULL; i++) {
		mode_name = (mode_name_fn)dlsym(RTLD_DEFAULT, names[i]);
		if (mode_name != NULL) {
			snprintf(line, sizeof(line), "darwin: SpringBoard: display modes named by %s: the panel follows them\n", names[i]);
			say(line);
		}
	}
	if (mode_name == NULL) {
		say("darwin: SpringBoard: no function that names a display mode: the panel does not follow them\n");
	}
}

/* how long the user interface may take to come up, and how much longer the timeouts are that are set meanwhile */
#define COMING_UP       180.0
#define COMING_UP_MORE  300.0

static double
timeout(id self, SEL selector, double base)
{
	double t = original_timeout(self, selector, base), more = 24 * 60 * 60;

	if (idle_own) {
		more = CFAbsoluteTimeGetCurrent() - started < COMING_UP ? COMING_UP_MORE : 0;
	}
	return t > 0 ? t + more : t;
}

static void
idle_timer_init(void)
{
	Class timer = objc_getClass("SBBacklightIdleTimer");
	Method m = timer ? class_getInstanceMethod(timer, sel_registerName("_effectiveTimeoutForBaseTimeout:")) : NULL;
	char types[32] = "?", line[160];

	if (m == NULL || !types_of(m, types, sizeof(types)) || strcmp(types, "d@:d") != 0) {
		snprintf(line, sizeof(line), "darwin: SpringBoard: no -[SBBacklightIdleTimer _effectiveTimeoutForBaseTimeout:] (%s); idle timer left alone\n", types);
		say(line);
		return;
	}
	original_timeout = (timeout_fn)method_getImplementation(m);     /* (kept before ours can be called) */
	method_setImplementation(m, (IMP)timeout);
	say(idle_own ? "darwin: SpringBoard: the idle timer dims and sleeps as Settings has it\n" :
	    "darwin: SpringBoard: the idle timer dims and sleeps a day later\n");
}

/* where Darwin asks for a display mode: the class, the request, and its type after the mode's (types_of()) */
static const struct {
	const char *name, *request, *types;
	IMP ours;
	const char *driver;             /* the BOOL that says whether a display driver ends the change; NULL: nothing else does */
} interfaces[] = {
	{ "BLSHOSDisplayInterface", "transitionToDisplayMode:withDuration:didChangeAlwaysOnBrightnessCurve:", "d@?",
	  (IMP)transition, NULL },
	{ "BLSHBacklightOSInterfaceProvider", "transitionToDisplayMode:withDuration:", "d",
	  (IMP)transition_18, "_displayStateClientSupported" },
};

__attribute__((constructor)) static void
backlight_init(void)
{
	Method m = NULL, done = NULL;
	char types[32] = "?", done_types[32] = "?", line[256];
	Class interface = NULL;
	unsigned i;

	started = CFAbsoluteTimeGetCurrent();
	mode_name_init();
	idle_timer_init();
	complete_sel = sel_registerName("didCompleteTransitionToDisplayMode:withError:");
	for (i = 0; i < sizeof(interfaces) / sizeof(interfaces[0]); i++) {
		interface = objc_getClass(interfaces[i].name);
		m = interface ? class_getInstanceMethod(interface, sel_registerName(interfaces[i].request)) : NULL;
		done = interface ? class_getInstanceMethod(interface, complete_sel) : NULL;
		if (m != NULL && done != NULL) {
			break;
		}
	}
	if (m == NULL || done == NULL) {
		say("darwin: SpringBoard: no display mode methods, neither BLSHOSDisplayInterface's nor BLSHBacklightOSInterfaceProvider's; "
		    "backlight left alone\n");
		return;
	}
	if (!types_of(m, types, sizeof(types)) || !types_of(done, done_types, sizeof(done_types)) ||
	    strncmp(types, "v@:", 3) != 0 || !is_integer(types[3]) || strcmp(types + 4, interfaces[i].types) != 0 ||
	    strlen(done_types) != 5 || strncmp(done_types, "v@:", 3) != 0 || !is_integer(done_types[3]) || done_types[4] != '@') {
		snprintf(line, sizeof(line), "darwin: SpringBoard: display mode methods are %s / %s; backlight left alone\n",
		    types, done_types);
		say(line);
		return;
	}
	if (interfaces[i].driver != NULL) {
		const char *type;

		driver_answers = class_getInstanceVariable(interface, interfaces[i].driver);
		type = driver_answers != NULL ? ivar_getTypeEncoding(driver_answers) : NULL;
		if (type == NULL || (strcmp(type, "B") != 0 && strcmp(type, "c") != 0)) {
			snprintf(line, sizeof(line), "darwin: SpringBoard: %s's %s is %s; backlight left alone\n", interfaces[i].name,
			    interfaces[i].driver, type != NULL ? type : "not there");
			say(line);
			return;
		}
	}
	mode_is_32 = types[3] == 'i' || types[3] == 'I';
	original_transition = method_getImplementation(m);              /* (kept before ours can be called) */
	method_setImplementation(m, interfaces[i].ours);
	/* (one that died with the display off left the panel dark: the next begins with it lit) */
	if (mode_name != NULL || driver_answers != NULL) {
		set_power(1);
	}
	snprintf(line, sizeof(line), "darwin: SpringBoard: display mode changes %s (%s, %s)\n",
	    interfaces[i].driver == NULL ? "complete after their ramp" : "are followed by the panel", interfaces[i].name, types);
	say(line);
}
