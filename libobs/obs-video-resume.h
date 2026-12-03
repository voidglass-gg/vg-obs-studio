#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Raw video_output applies the divisor before receive_video. Texture input
 * checks the pause on every composition before its own divisor counter. */
static inline uint64_t obs_divided_raw_gate_period(bool texture, uint64_t frame_time, uint32_t divisor)
{
	return !texture && divisor > 1 && frame_time <= UINT64_MAX / divisor ? frame_time * divisor : 0;
}

static inline bool obs_select_resume_gate(bool opening, unsigned video_tracks, uint64_t last_video_ns,
					  uint64_t raw_period, uint64_t *gate)
{
	if (opening || video_tracks != 1 || !raw_period || !last_video_ns)
		return true;
	if (*gate < last_video_ns)
		return false;
	uint64_t remainder = (*gate - last_video_ns) % raw_period;
	if (!remainder)
		return true;
	uint64_t advance = raw_period - remainder;
	if (*gate > UINT64_MAX - advance)
		return false;
	*gate += advance;
	return true;
}
