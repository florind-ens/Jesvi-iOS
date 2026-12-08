/*
 * The ProMotion switch's half outside Settings as a library of its own, for a phone whose image's libredwood does not
 * have it yet (userland/src/inject.c and inject_sb.c call the same code from the next image on):
 *
 *   backboardd    promotion_start(): the frame clock (60 off; 240 and QuartzCore's ProMotion gate on)
 *   SpringBoard   promotion_client(1): the gate, and the 120 opt-in for its display links
 *   apps          promotion_client(0): the gate where the window server has it
 *
 * tools/display/install-promotion.sh puts it on kern.exec_inject for those, and a backboardd restart takes it in. A
 * reboot drops that sysctl entry. See userland/src/promotion.h. It may load before or after libredwood: off puts
 * CA_HEARTBEAT_RATE=60 over libredwood's 120, or is there first and libredwood leaves it; on replaces libredwood's
 * 120 with 240. What it says goes to the standard error and to the unified log (an app's standard error is nowhere).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <os/log.h>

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
		os_log(OS_LOG_DEFAULT, "%{public}.*s", n, line);
	}
}

#include "../../userland/src/promotion.h"

__attribute__((constructor)) static void
promotion_server(void)
{
	const char *name = getprogname();

	if (strcmp(name, "backboardd") == 0) {
		promotion_start();
	} else {
		promotion_client(strcmp(name, "SpringBoard") == 0);
	}
}
