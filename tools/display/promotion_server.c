/*
 * The window-server half of the ProMotion switch as a library of its own, for a phone whose image's libredwood does
 * not have it yet (userland/src/inject.c calls promotion_start() itself from the next image on):
 *
 *   sysctl kern.exec_inject="$(sysctl -n kern.exec_inject);/var/jb/usr/lib/RedwoodProMotionServer.dylib backboardd"
 *
 * and a backboardd restart. A reboot drops that sysctl entry. See userland/src/promotion.h. It may load before or
 * after libredwood: off puts CA_HEARTBEAT_RATE=60 over libredwood's 120, or is there first and libredwood leaves it.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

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
		n = sizeof(line) - 1;
	}
	if (n > 0) {
		write(2, line, (size_t)n);
	}
}

#include "../../userland/src/promotion.h"

__attribute__((constructor)) static void
promotion_server(void)
{
	if (strcmp(getprogname(), "backboardd") == 0) {
		promotion_start();
	}
}
