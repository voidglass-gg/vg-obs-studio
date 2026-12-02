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

/* A mixer observation after the actual PCM cuts. Encoder indices in this
 * clock are independent from the legacy packet-head clock above. */
struct obs_pcm_source_span {
	int64_t first;
	uint64_t block;
	uint64_t raw_ns;
	uint64_t pause_ns;
	uint64_t resume_ns;
	uint32_t raw_frames;
	uint32_t retained_offset;
	uint32_t frames;
};

struct obs_pcm_provenance_clock {
	struct obs_pcm_source_span spans[OBS_PCM_RETAINED_BLOCKS];
	unsigned next;
};

static inline void obs_pcm_provenance_observe(struct obs_pcm_provenance_clock *clock,
					     const struct obs_pcm_source_span *span)
{
	clock->spans[clock->next++ % OBS_PCM_RETAINED_BLOCKS] = *span;
}

/* The A/V startup path discards a prefix of audio already in the queue.
 * Apply the very same cut to the source observations before encoding. */
static inline void obs_pcm_provenance_drop_prefix(struct obs_pcm_provenance_clock *clock, uint64_t samples)
{
	for (size_t i = 0; i < OBS_PCM_RETAINED_BLOCKS; i++) {
		struct obs_pcm_source_span *span = &clock->spans[i];
		if (!span->frames || span->first < 0)
			continue;
		const uint64_t start = (uint64_t)span->first;
		if (start < samples) {
			const uint64_t skipped = samples - start;
			if (skipped >= span->frames) {
				span->frames = 0;
				continue;
			}
			span->frames -= (uint32_t)skipped;
			span->retained_offset += (uint32_t)skipped;
			span->first = 0;
		} else {
			span->first -= (int64_t)samples;
		}
	}
}

static inline uint32_t obs_pcm_provenance_split(const struct obs_pcm_provenance_clock *clock, int64_t first,
						      uint32_t samples, uint32_t rate, int32_t num, int32_t den,
						      struct obs_pcm_fragment fragments[OBS_PCM_MAX_FRAGMENTS])
{
	if (!samples)
		return 0;
	if (!rate || num != 1 || den < 0 || (uint32_t)den != rate || first > INT64_MAX - samples) {
		fragments[0] = (struct obs_pcm_fragment){.count = samples, .status = OBS_PROOF_PCM_TIMEBASE};
		return 1;
	}

	const int64_t end = first + samples;
	uint32_t count = 0;
	for (int64_t cursor = first; cursor < end;) {
		int64_t next = end;
		struct obs_pcm_fragment fragment = {0};
		if (cursor < 0) {
			next = next < 0 ? next : 0;
			fragment.status = OBS_PROOF_NEGATIVE_SAMPLE;
		} else {
			const struct obs_pcm_source_span *source = NULL;
			unsigned matches = 0;
			for (size_t i = 0; i < OBS_PCM_RETAINED_BLOCKS; i++) {
				const struct obs_pcm_source_span *span = &clock->spans[i];
				if (!span->frames || span->first < 0 || span->first > INT64_MAX - span->frames)
					continue;
				const int64_t limit = span->first + span->frames;
				if (span->first > cursor) {
					next = span->first < next ? span->first : next;
				} else if (limit > cursor) {
					next = limit < next ? limit : next;
					source = span;
					matches++;
				}
			}

			fragment.status = matches ? OBS_PROOF_AMBIGUOUS : OBS_PROOF_NO_RETAINED_BLOCK;
			if (matches == 1) {
				const uint32_t offset = (uint32_t)(cursor - source->first);
				const uint64_t retained_ns =
					obs_pcm_sample_time(source->raw_ns, source->retained_offset, rate);
				const uint64_t native_ns = obs_pcm_sample_time(retained_ns, offset, rate);
				fragment.status = OBS_PROOF_UNOBSERVED;
				if (native_ns) {
					fragment.status = OBS_PROOF_PRESENT;
					fragment.block = source->block;
					fragment.raw_ns = source->raw_ns;
					fragment.native_ns = native_ns;
					fragment.pause_ns = source->pause_ns;
					fragment.resume_ns = source->resume_ns;
					fragment.raw_offset = source->retained_offset + offset;
					fragment.raw_frames = source->raw_frames;
					fragment.retained_offset = source->retained_offset;
					fragment.retained_frames = source->frames;
				}
			}
		}
		fragment.offset = (uint32_t)(cursor - first);
		fragment.count = (uint32_t)(next - cursor);
		if (fragment.status != OBS_PROOF_PRESENT && count && fragments[count - 1].status == fragment.status)
			fragments[count - 1].count += fragment.count;
		else
			fragments[count++] = fragment;
		cursor = next;
	}
	return count;
}
