/* fbfps [SECONDS]: frames the window server put on the panel per second, counted as changes of the surface the
 * display driver shows (sysctl kern.redwood_fb_shown_sid, read every 0.5 ms). One line per second. */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <sys/sysctl.h>

static double
now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

int
main(int argc, char **argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 5, second;
	unsigned last = 0, sid = 0, total = 0;
	size_t size = sizeof(sid);

	if (sysctlbyname("kern.redwood_fb_shown_sid", &last, &size, NULL, 0) != 0) {
		perror("kern.redwood_fb_shown_sid");
		return 1;
	}
	for (second = 0; second < seconds; second++) {
		double end = now() + 1;
		unsigned frames = 0;

		while (now() < end) {
			size = sizeof(sid);
			if (sysctlbyname("kern.redwood_fb_shown_sid", &sid, &size, NULL, 0) == 0 && sid != last) {
				last = sid;
				frames++;
			}
			usleep(500);
		}
		printf("%2d s: %u frames\n", second + 1, frames);
		fflush(stdout);
		total += frames;
	}
	printf("average %.1f frames a second\n", seconds > 0 ? (double)total / seconds : 0);
	return 0;
}
