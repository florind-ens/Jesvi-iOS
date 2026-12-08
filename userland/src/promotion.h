#ifndef REDWOOD_PROMOTION_H
#define REDWOOD_PROMOTION_H
/*
 * The ProMotion switch (2026-12-08): Settings > Display & Brightness > ProMotion (src/promotion_settings.m, the
 * RedwoodProMotion tweak in Preferences) keeps a boolean in com.redwood.display / ProMotion (absent: on) and posts
 * com.redwood.display.promotion. The window server (backboardd) acts on it here, SpringBoard and the apps follow.
 *
 * Off = iOS draws 60 frames a second, everywhere (the window server, every app's display links, UIScreen's maximum).
 * The panel keeps scanning at the boot mode's rate (fb_mode 1/3: 120 Hz; a panel mode change is a boot-time thing,
 * docs/devices/x1slte/display.md), each frame shown for two scans.
 *
 * On = iOS runs the display the way it runs a ProMotion iPhone's (the gate below): up to 120 frames a second, and
 * apps may ask for rates between (80, 48, ...) where before they got 120, 60 or 40.
 *
 * What sets iOS's rate is CoreAnimation's frame clock in the window server, CA_HEARTBEAT_RATE in its environment,
 * which QuartzCore reads once, when it makes the display. So the switch is not live: on a change backboardd exits,
 * launchd starts it and SpringBoard again (a respring), and the new one starts with the saved setting.
 *
 * The ProMotion gate (2026-12-08). QuartzCore 20F66 treats a display as a ProMotion one only where MobileGestalt says
 * so (GdXjx1ixZYvN9Gg8iSf68A, DeviceSupportsAPT; false here, this is an iPhone X to iOS). The answer is asked once
 * (dispatch_once, predicate QC_APT_ONCE), kept in one byte (QC_APT_FLAG) and read by QC_APT_READER and a dozen inline
 * copies of it; the environment's CA_DISABLE_APT=1 clears it. MobileGestalt itself cannot be answered for here (a
 * dyld interpose does not reach calls inside the shared cache), so the byte is written and the once marked done before
 * QuartzCore runs any of it. With the gate the window server's display gets flag 0x10 (+0x220), and a frame there lasts
 * at least two ticks of the frame clock: Apple's ProMotion phones tick 240 times a second. Measured on the phone:
 *   gate, clock 120         everything at 60 (UIScreen.maximumFramesPerSecond 60)
 *   gate, clock 240         120; a client with the gate gets 80 for an 80 ask, 60 for a link asking nothing
 *   no gate, clock 120      120; links get dividers of 120 (80 asks get 60, 48 get 40) -- as before the gate
 * So the gate goes on in backboardd with the clock at 240, and in SpringBoard and the apps, whose own QuartzCore paces
 * their display links from it. A process with the gate is held to 60 unless its Info.plist has
 * CADisableMinimumFrameDurationOnPhone: inject.c's app_fps_unlock() sets that in apps, promotion_client() in
 * SpringBoard (without it SpringBoard's links -- the Show FPS counter's among them -- tick 60 times a second).
 * Off, or a panel mode at 60, or a QuartzCore that is not the 20F66 one: no gate, as before.
 * Also gained: iOS's own Limit Frame Rate (-[CAWindowServerDisplay setAccessibilityFrameRateLimitEnabled:]) acts only
 * on a display with flag 0x10.
 *
 * The includer provides say(), and <CoreFoundation/CoreFoundation.h>, <stdlib.h>.
 */
#include <dispatch/dispatch.h>
#include <mach-o/dyld.h>
#include <notify.h>
#include <objc/runtime.h>
#include <stdint.h>
#include <string.h>
#include <sys/sysctl.h>

#define PROMOTION_DOMAIN        CFSTR("com.redwood.display")
#define PROMOTION_KEY           CFSTR("ProMotion")
#define PROMOTION_CHANGED       "com.redwood.display.promotion"
/* its state: 1 while the running window server has the gate (apps read it: they cannot read the setting) */
#define PROMOTION_GATE_STATE    "com.redwood.display.promotion.gate"

/* QuartzCore 20F66, unslid shared cache addresses */
#define QC_APT_KEY              0x18858f0a7UL   /* "GdXjx1ixZYvN9Gg8iSf68A" in __cstring */
#define QC_APT_READER           0x1884c31a0UL   /* bool (void): runs the once, then flag && DeviceClassNumber == 1 */
#define QC_APT_ONCE             0x1e1f6afc0UL   /* the once's predicate (-1: done) */
#define QC_APT_FLAG             0x1e1f6a1a8UL   /* MobileGestalt's answer */

__attribute__((unused)) static int
promotion_wanted(void)
{
	CFPropertyListRef value;
	int on = 1;

	CFPreferencesAppSynchronize(PROMOTION_DOMAIN);
	if ((value = CFPreferencesCopyAppValue(PROMOTION_KEY, PROMOTION_DOMAIN)) != NULL) {
		if (CFGetTypeID(value) == CFBooleanGetTypeID()) {
			on = CFBooleanGetValue((CFBooleanRef)value);
		}
		CFRelease(value);
	}
	return on;
}

/* the panel scans 120 times a second: boot-arg fb_mode=1 or 3 */
__attribute__((unused)) static int
promotion_panel_120(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	const char *mode;

	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) != 0 || (mode = strstr(arguments, "fb_mode=")) == NULL) {
		return 0;
	}
	return (mode == arguments || mode[-1] == ' ') && (mode[8] == '1' || mode[8] == '3') && (mode[9] == ' ' || mode[9] == 0);
}

/*
 * The gate on in this process, before QuartzCore has asked: 1 done (or on already), 0 not (QuartzCore not loaded, not
 * the 20F66 one, CA_DISABLE_APT set). Only writes; nothing of QuartzCore's runs here (this is called from a library's
 * constructor, before QuartzCore's own initializers). The reader's first eight instructions are compared: they hold
 * the once's predicate and the flag (adrp + ldr / ldrb, the same at any slide).
 */
__attribute__((unused)) static int
promotion_gate(void)
{
	static const uint32_t reader[8] = {
		0xa9bf7bfd, 0x910003fd,         /* stp x29, x30, [sp, #-0x10]!; mov x29, sp */
		0xf02cd528, 0xf947e108,         /* adrp x8, QC_APT_ONCE@page; ldr x8, [x8, #0xfc0] */
		0xb100051f, 0x54000201,         /* cmn x8, #1; b.ne the once */
		0xf02cd528, 0x3946a108,         /* adrp x8, QC_APT_FLAG@page; ldrb w8, [x8, #0x1a8] */
	};
	const char *disable = getenv("CA_DISABLE_APT");
	intptr_t slide = 0;
	int found = 0;
	volatile intptr_t *once;
	volatile uint8_t *flag;

	if (disable != NULL && atoi(disable) != 0) {
		return 0;
	}
	for (uint32_t i = 0; i < _dyld_image_count(); i++) {
		const char *name = _dyld_get_image_name(i);
		size_t n = name != NULL ? strlen(name) : 0;

		if (n >= 32 && strcmp(name + n - 32, "/QuartzCore.framework/QuartzCore") == 0) {
			slide = _dyld_get_image_vmaddr_slide(i);
			found = 1;
			break;
		}
	}
	if (!found || strcmp((const char *)(slide + QC_APT_KEY), "GdXjx1ixZYvN9Gg8iSf68A") != 0 ||
	    memcmp((const void *)(slide + QC_APT_READER), reader, sizeof(reader)) != 0) {
		return 0;
	}
	once = (volatile intptr_t *)(slide + QC_APT_ONCE);
	flag = (volatile uint8_t *)(slide + QC_APT_FLAG);
	if (*once != 0 && *once != -1) {
		return 0;                       /* being run right now: not at a constructor's time */
	}
	*flag = 1;
	__atomic_store_n(once, -1, __ATOMIC_RELEASE);
	return 1;
}

/*
 * backboardd, at its start, before QuartzCore is asked for anything. Off: the frame clock at 60, set here so that
 * nothing after this raises it (inject.c leaves a CA_HEARTBEAT_RATE that is already there alone; the boot-arg
 * caenv=CA_HEARTBEAT_RATE=N still overrides). On, in a 120 Hz panel mode: the gate and the clock at 240. A clock
 * someone else chose is left, and then no gate (with it, 120 would make 60); 120 is libredwood's own from an image
 * without the gate (this file in RedwoodProMotionServer.dylib may load after it), 240 this code's from the other
 * copy. Then the gate's state for the apps, and on a change of the setting, the restart.
 */
__attribute__((unused)) static void
promotion_start(void)
{
	static int token, state, registered;
	int on = promotion_wanted(), gate = 0;
	const char *rate = getenv("CA_HEARTBEAT_RATE");

	if (!on) {
		setenv("CA_HEARTBEAT_RATE", "60", 1);
		say("redwood: ProMotion off (Settings > Display & Brightness): CoreAnimation's frame clock at 60 a second\n");
	} else if (promotion_panel_120() && (rate == NULL || strcmp(rate, "120") == 0 || strcmp(rate, "240") == 0)) {
		if ((gate = promotion_gate()) != 0) {
			setenv("CA_HEARTBEAT_RATE", "240", 1);
			say("redwood: ProMotion: QuartzCore's ProMotion gate on, CoreAnimation's frame clock at 240 a second\n");
		} else {
			say("redwood: ProMotion: QuartzCore's ProMotion gate not set (CA_DISABLE_APT, or not QuartzCore 20F66)\n");
		}
	}
	if (!registered) {
		registered = notify_register_check(PROMOTION_GATE_STATE, &state) == NOTIFY_STATUS_OK;
	}
	if (registered) {
		notify_set_state(state, (uint64_t)gate);
	}
	notify_register_dispatch(PROMOTION_CHANGED, &token, dispatch_queue_create("redwood.promotion", NULL), ^(int unused) {
		(void)unused;
		if (promotion_wanted() != on) {
			say("redwood: ProMotion switched %s: backboardd restarts to change its frame clock\n", on ? "off" : "on");
			exit(0);
		}
	});
}

/*
 * SpringBoard (springboard 1) and the apps, at their start: the gate where the window server has it. SpringBoard reads
 * the setting itself (after a switch it may start before the new backboardd has said anything); apps cannot read it
 * from their sandbox and take the running window server's word (PROMOTION_GATE_STATE). Either way a mismatch costs
 * nothing: a client with the gate and a window server without it gets what it got before. SpringBoard also gets the
 * frame-duration opt-in that libredwood gives the apps (app_fps_unlock()). 1: the gate is on here.
 */
__attribute__((unused)) static int
promotion_client(int springboard)
{
	CFStringRef key = CFSTR("CADisableMinimumFrameDurationOnPhone");
	CFBundleRef bundle;
	CFDictionaryRef info;
	uint64_t value = 0;
	int token, on = 0;

	if (springboard) {
		on = promotion_wanted() && promotion_panel_120();
	} else if (notify_register_check(PROMOTION_GATE_STATE, &token) == NOTIFY_STATUS_OK) {
		on = notify_get_state(token, &value) == NOTIFY_STATUS_OK && value == 1;
		notify_cancel(token);
	}
	if (!on || !promotion_gate()) {
		return 0;
	}
	if (springboard && (bundle = CFBundleGetMainBundle()) != NULL && (info = CFBundleGetInfoDictionary(bundle)) != NULL &&
	    CFDictionaryGetValue(info, key) == NULL) {
		if (strcmp(object_getClassName((id)info), "__NSDictionaryM") == 0) {
			CFDictionarySetValue((CFMutableDictionaryRef)info, key, kCFBooleanTrue);
		} else {
			say("redwood: %s: info dictionary is a %s: its display links stay at 60 with the ProMotion gate\n",
			    getprogname(), object_getClassName((id)info));
		}
	}
	say("redwood: %s: QuartzCore's ProMotion gate on\n", getprogname());
	return 1;
}

#endif
