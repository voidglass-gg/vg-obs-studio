#pragma once
#include <stdint.h>
#include <stddef.h>
#include "obs-mux-proof.h"

/* Input blocks still identifiable when a delayed encoder returns its packet.
 * A negative priming PTS or an evicted block has no observed PCM sample. */
struct obs_pcm_block {
	int64_t first;
	uint32_t frames;
	uint64_t timestamp;
};
struct obs_pcm_clock {
	struct obs_pcm_block blocks[32];
	unsigned next;
};

static inline uint64_t obs_pcm_sample_time(uint64_t timestamp, uint32_t offset, uint32_t rate)
{
	if (!timestamp || !rate)
		return 0;
	uint64_t ns = (uint64_t)offset * 1000000000 / rate;
	return UINT64_MAX - timestamp >= ns ? timestamp + ns : 0;
}

static inline void obs_pcm_observe(struct obs_pcm_clock *clock, int64_t first, uint32_t frames, uint64_t timestamp)
{
	struct obs_pcm_block *block = &clock->blocks[clock->next++ % 32];
	block->first = first;
	block->frames = frames;
	block->timestamp = timestamp;
}

static inline uint64_t obs_pcm_lookup(const struct obs_pcm_clock *clock, int64_t pts, uint32_t rate)
{
	if (pts < 0)
		return 0;
	for (size_t i = 0; i < 32; ++i) {
		const struct obs_pcm_block *b = &clock->blocks[(clock->next - 1 - i) % 32];
		if (b->frames && b->first >= 0 && pts >= b->first && (uint64_t)(pts - b->first) < b->frames)
			return obs_pcm_sample_time(b->timestamp, (uint32_t)(pts - b->first), rate);
	}
	return 0;
}

/* Match against every retained interval, including timestamp-less intervals.
 * A miss alone cannot distinguish eviction from a hole in the observation. */
static inline enum obs_mux_proof_status obs_pcm_prove(const struct obs_pcm_clock *clock, int64_t pts, uint32_t rate,
						      uint64_t *time)
{
	*time = 0;
	if (pts < 0)
		return OBS_PROOF_NEGATIVE_SAMPLE;
	const struct obs_pcm_block *match = NULL;
	for (size_t i = 0; i < 32; ++i) {
		const struct obs_pcm_block *b = &clock->blocks[i];
		if (!b->frames || b->first < 0 || pts < b->first || (uint64_t)(pts - b->first) >= b->frames)
			continue;
		if (match)
			return OBS_PROOF_AMBIGUOUS;
		match = b;
	}
	if (!match)
		return OBS_PROOF_NO_RETAINED_BLOCK;
	*time = obs_pcm_sample_time(match->timestamp, (uint32_t)(pts - match->first), rate);
	return *time ? OBS_PROOF_PRESENT : OBS_PROOF_UNOBSERVED;
}
