#ifndef REDWOOD_PROMOTION_H
#define REDWOOD_PROMOTION_H
/*
 * The ProMotion switch (2026-12-08): Settings > Display & Brightness > ProMotion (src/promotion_settings.m, the
 * RedwoodProMotion tweak in Preferences) keeps a boolean in com.redwood.display / ProMotion (absent: on) and posts
 * com.redwood.display.promotion. The window server (backboardd) acts on it here.
 *
 * Off = iOS draws 60 frames a second, everywhere (the window server, every app's display links, UIScreen's maximum).
 * The panel keeps scanning at the boot mode's rate (fb_mode 1/3: 120 Hz; a panel mode change is a boot-time thing,
 * docs/devices/x1slte/display.md), each frame shown for two scans.
 *
 * What sets iOS's rate is CoreAnimation's frame clock in the window server, CA_HEARTBEAT_RATE in its environment
 * (inject.c: 120 in the 120 Hz modes), which QuartzCore reads once, when it makes the display. So the switch is not
 * live: on a change backboardd exits, launchd starts it and SpringBoard again (a respring), and the new one starts
 * with the saved setting. Not usable for a live switch (looked at in QuartzCore 20F66):
 * -[CAWindowServerDisplay setAccessibilityFrameRateLimitEnabled:] (iOS's own Limit Frame Rate) only does something
 * on a display with flag 0x10 at +0x220 (Apple's ProMotion panels; this one is an iPhone X's to CoreAnimation), and
 * -setMaximumRefreshRate: and its neighbours are empty.
 *
 * The includer provides say(), and <CoreFoundation/CoreFoundation.h>, <stdlib.h>.
 */
#include <dispatch/dispatch.h>
#include <notify.h>

#define PROMOTION_DOMAIN        CFSTR("com.redwood.display")
#define PROMOTION_KEY           CFSTR("ProMotion")
#define PROMOTION_CHANGED       "com.redwood.display.promotion"

static int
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

/*
 * backboardd, at its start, before QuartzCore is asked for anything: with the switch off the frame clock is 60, set
 * here so that nothing after this raises it (inject.c leaves a CA_HEARTBEAT_RATE that is already there alone; the
 * boot-arg caenv=CA_HEARTBEAT_RATE=N still overrides). Then, on a change of the setting, the restart.
 */
static void
promotion_start(void)
{
	static int token;
	int on = promotion_wanted();

	if (!on) {
		setenv("CA_HEARTBEAT_RATE", "60", 1);
		say("redwood: ProMotion off (Settings > Display & Brightness): CoreAnimation's frame clock at 60 a second\n");
	}
	notify_register_dispatch(PROMOTION_CHANGED, &token, dispatch_queue_create("redwood.promotion", NULL), ^(int unused) {
		(void)unused;
		if (promotion_wanted() != on) {
			say("redwood: ProMotion switched %s: backboardd restarts to change its frame clock\n", on ? "off" : "on");
			exit(0);
		}
	});
}

#endif
