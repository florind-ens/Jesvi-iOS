// airplay_test.dylib: a one-off experiment inside mediaserverd.
// 1. Five seconds after the process starts it calls AirPlaySender's APGetEndpointManager, which on first use creates
//    the AirPlay endpoint manager and registers it with MediaExperience (CMSessionMgrRegisterEndpointManager).
// 2. AirPlay's browser waits for "all networks", which needs [CWF... AWDL].interfaceName to be non-nil. This port has
//    no AWDL interface, so -AWDL is replaced: when the real AWDL interface has no name, the infrastructure
//    interface (self, en0) is returned instead.
// Logs to os_log and /var/tmp/airplay-test.log.
#include <dlfcn.h>
#include <dispatch/dispatch.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <os/log.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
extern const char *getprogname(void);

static void note(const char *what, const char *a, long v) {
	os_log(OS_LOG_DEFAULT, "s20-airplay-test: %{public}s %{public}s %ld", what, a ? a : "", v);
	FILE *f = fopen("/var/tmp/airplay-test.log", "a");
	if (f) { fprintf(f, "%ld %s %s %ld\n", (long)time(NULL), what, a ? a : "", v); fclose(f); }
}

static id (*orig_awdl)(id, SEL);
static id call(id o, const char *s) { return ((id (*)(id, SEL))objc_msgSend)(o, sel_registerName(s)); }
static const char *str(id o) { return o ? ((const char *(*)(id, SEL))objc_msgSend)(call(o, "description"), sel_registerName("UTF8String")) : "(nil)"; }

static id new_awdl(id self, SEL cmd) {
	static int logged;
	id r = orig_awdl(self, cmd);
	id name = r ? call(r, "interfaceName") : nil;
	if (name) return r;
	id mine = call(self, "interfaceName");
	if (logged++ < 5) note("AWDL has no interface; returning the infrastructure interface", str(mine), (long)logged);
	return mine ? self : r;
}

static void hook_awdl(void) {
	if (!dlopen("/System/Library/PrivateFrameworks/CoreWiFi.framework/CoreWiFi", RTLD_NOW)) { note("dlopen CoreWiFi", dlerror(), 0); return; }
	unsigned n = 0;
	const char **names = objc_copyClassNamesForImage(class_getImageName(objc_getClass("CWFInterface")), &n);
	for (unsigned k = 0; k < n; k++) {
		Class c = objc_getClass(names[k]);
		Method m = class_getInstanceMethod(c, sel_registerName("AWDL"));
		if (!m) continue;
		Method super_m = class_getSuperclass(c) ? class_getInstanceMethod(class_getSuperclass(c), sel_registerName("AWDL")) : NULL;
		if (super_m == m) continue; /* inherited, hooked on the class that defines it */
		note("class with -AWDL", names[k], 0);
		if (strcmp(names[k], "CWFInterface") == 0) {
			orig_awdl = (id (*)(id, SEL))method_setImplementation(m, (IMP)new_awdl);
			note("hooked -[CWFInterface AWDL]", "", 0);
		}
	}
	free(names);
}

/* 3. Entering Detailed browse mode asks +[WiFiP2P... currentState].supportsSoloMode. wifip2pd is not on this port, so
 *    currentState is nil and the browser fails with -72202. A blank state object (supportsSoloMode = NO) is returned. */
static id (*orig_state)(id, SEL);
static id new_state(id self, SEL cmd) {
	static int logged;
	id r = orig_state(self, cmd);
	if (r) return r;
	Class S = objc_getClass("WiFiP2PAWDLState");
	id blank = S ? call(call((id)S, "alloc"), "init") : nil;
	if (logged++ < 5) note("AWDL state is nil; returning a blank state", blank ? "ok" : "init failed", (long)logged);
	return blank;
}

static void hook_state(void) {
	if (!dlopen("/System/Library/PrivateFrameworks/WiFiPeerToPeer.framework/WiFiPeerToPeer", RTLD_NOW)) { note("dlopen WiFiPeerToPeer", dlerror(), 0); return; }
	unsigned n = 0;
	const char **names = objc_copyClassNamesForImage(class_getImageName(objc_getClass("WiFiP2PAWDLState")), &n);
	for (unsigned k = 0; k < n; k++) {
		Class meta = object_getClass((id)objc_getClass(names[k]));
		Method m = class_getInstanceMethod(meta, sel_registerName("currentState"));
		if (!m) continue;
		Class super_meta = class_getSuperclass(meta);
		if (super_meta && class_getInstanceMethod(super_meta, sel_registerName("currentState")) == m) continue;
		note("class with +currentState", names[k], 0);
		if (!orig_state) {
			orig_state = (id (*)(id, SEL))method_setImplementation(m, (IMP)new_state);
			note("hooked +currentState on", names[k], 0);
		}
	}
	free(names);
}

/* 4. Mirroring to a PTP-capable receiver needs Apple's TimeSync service (gPTP), which this port lacks. These two
 *    com.apple.airplay settings make AirPlay use its NTP clock instead. They are stored in mobile's
 *    com.apple.airplay preferences; remove them with CFPreferencesSetAppValue(key, NULL, ...) when done. */
#include <CoreFoundation/CoreFoundation.h>
static void set_clock_prefs(void) {
	CFStringRef app = CFSTR("com.apple.airplay");
	CFPreferencesSetAppValue(CFSTR("enableMirroringPTP"), kCFBooleanFalse, app);
	CFPreferencesSetAppValue(CFSTR("forceAirPlay2NTP"), kCFBooleanTrue, app);
	Boolean ok = CFPreferencesAppSynchronize(app);
	Boolean found = false;
	Boolean ptp = CFPreferencesGetAppBooleanValue(CFSTR("enableMirroringPTP"), app, &found);
	note("enableMirroringPTP now", found ? (ptp ? "true" : "false") : "unset", ok);
	Boolean ntp = CFPreferencesGetAppBooleanValue(CFSTR("forceAirPlay2NTP"), app, &found);
	note("forceAirPlay2NTP now", found ? (ntp ? "true" : "false") : "unset", ok);
}

/* Which audio HAL plug-ins are loaded (the AirPlay one is AirPlayHalogen.driver). */
#include <mach-o/dyld.h>
static void list_hal_images(const char *when) {
	int n = 0;
	for (uint32_t k = 0; k < _dyld_image_count(); k++) {
		const char *name = _dyld_get_image_name(k);
		if (name && (strstr(name, "/Audio/Plug-Ins/") || strstr(name, "RedwoodAudio"))) { note(when, name, k); n++; }
	}
	if (!n) note(when, "no HAL plug-in images loaded", 0);
}

__attribute__((constructor)) static void start(void) {
	if (strcmp(getprogname(), "mediaserverd") != 0) return;
	note("loaded in", getprogname(), 0);
	/* AirPlay's own logging (CoreUtils LogUtils): the AP* categories at info level, to a file. LogControl takes one
	 * setting per call ("level=...,output=..." in one string is refused as malformed). Each line of
	 * /var/tmp/airplay-logcontrol, if it exists, is used instead. */
	{
		void *cu = dlopen("/System/Library/PrivateFrameworks/CoreUtils.framework/CoreUtils", RTLD_NOW);
		int (*logcontrol)(const char *) = cu ? (int (*)(const char *))dlsym(cu, "LogControl") : NULL;
		FILE *f = fopen("/var/tmp/airplay-logcontrol", "r");
		char ctl[400];
		if (f) {
			while (fgets(ctl, sizeof ctl, f)) {
				ctl[strcspn(ctl, "\r\n")] = 0;
				if (ctl[0]) note("LogControl", ctl, logcontrol ? logcontrol(ctl) : -1);
			}
			fclose(f);
		} else {
			const char *dflt[] = { "AP.*:level=info", "AP.*:output=file;path=/var/tmp/airplay-cu.log" };
			for (int k = 0; k < 2; k++) note("LogControl", dflt[k], logcontrol ? logcontrol(dflt[k]) : -1);
		}
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC), dispatch_get_global_queue(0, 0), ^{
		list_hal_images("HAL image after 15 s");
	});
	set_clock_prefs();
	hook_awdl();
	hook_state();
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_global_queue(0, 0), ^{
		void *h = dlopen("/System/Library/PrivateFrameworks/AirPlaySender.framework/AirPlaySender", RTLD_NOW);
		note("dlopen AirPlaySender", h ? "ok" : dlerror(), 0);
		if (!h) return;
		int (*get)(void **) = (int (*)(void **))dlsym(h, "APGetEndpointManager");
		if (!get) return;
		void *m = NULL;
		int err = get(&m);
		note("APGetEndpointManager returned OSStatus", m ? "with a manager" : "without a manager", err);
	});
}
