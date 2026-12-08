#ifndef MINI_IO_MOBILE_FRAMEBUFFER_TIMING_H
#define MINI_IO_MOBILE_FRAMEBUFFER_TIMING_H

#include <stdint.h>

/* All times use the same monotonic clock. The refresh period is nonzero. */
static inline uint64_t
rw_next_vsync(uint64_t now, uint64_t previous, uint64_t period, uint64_t frame_start, uint64_t offset)
{
	uint64_t phase = now, after = now;

	/* A new IRQ sample can shift the phase slightly during a callback. Keep it
	 * from producing a second notification for the same refresh. */
	if (previous != 0 && previous <= now + period) {
		phase = previous;
		if (previous + period / 2 > after) {
			after = previous + period / 2;
		}
	}
	if (frame_start != 0 && frame_start <= now && now - frame_start < 120 * period) {
		phase = frame_start + offset;
	}

	if (phase > after) {
		return phase;
	}
	return phase + ((after - phase) / period + 1) * period;
}

#endif
