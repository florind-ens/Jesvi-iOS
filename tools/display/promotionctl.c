/* promotionctl [on|off] | fps [on|off]: the display switches from a shell on the phone (as root or mobile), the
 * same as Settings > Display & Brightness > ProMotion and Settings > Developer > Show FPS: the saved setting in
 * mobile's com.redwood.display, then the notification its reader listens for (ProMotion: the window server,
 * which restarts; Show FPS: SpringBoard). Without on/off: the saved setting. */
#include <CoreFoundation/CoreFoundation.h>
#include <notify.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
	CFStringRef domain = CFSTR("com.redwood.display");
	int fps = argc > 1 && strcmp(argv[1], "fps") == 0;
	const char *set = argc > 1 + fps ? argv[1 + fps] : NULL;
	CFStringRef key = fps ? CFSTR("ShowFPS") : CFSTR("ProMotion");
	CFPropertyListRef value;
	int on = !fps;                  /* absent: ProMotion on, Show FPS off */

	if (getuid() == 0 && (setgid(501) != 0 || setuid(501) != 0)) {  /* the settings are mobile's */
		perror("setuid mobile");
		return 1;
	}
	if (set != NULL) {
		if (strcmp(set, "on") != 0 && strcmp(set, "off") != 0) {
			fprintf(stderr, "usage: promotionctl [on|off] | fps [on|off]\n");
			return 2;
		}
		CFPreferencesSetAppValue(key, strcmp(set, "on") == 0 ? kCFBooleanTrue : kCFBooleanFalse, domain);
		if (!CFPreferencesAppSynchronize(domain)) {
			fprintf(stderr, "promotionctl: the setting could not be saved\n");
			return 1;
		}
		notify_post(fps ? "com.redwood.display.fps" : "com.redwood.display.promotion");
	}
	CFPreferencesAppSynchronize(domain);
	if ((value = CFPreferencesCopyAppValue(key, domain)) != NULL) {
		if (CFGetTypeID(value) == CFBooleanGetTypeID()) {
			on = CFBooleanGetValue((CFBooleanRef)value);
		}
		CFRelease(value);
	}
	if (fps) {
		printf("Show FPS %s\n", on ? "on" : "off");
	} else {
		printf("ProMotion %s (%s frames a second)\n", on ? "on" : "off", on ? "up to 120" : "60");
	}
	return 0;
}
