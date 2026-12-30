#pragma once

#include "media-io/audio-io.h"
#include "util/deque.h"

/* Process loopback only. The capture thread seals an existing generation
 * under audio_buf_mutex. The next real packet cancels the seal. Nothing is
 * appended to the source deque or passed through the capture callbacks. */
struct vg_process_tail {
	bool enabled;
	bool sealed;
	bool advanced;
	/* Mixer only. Reset before rendering each source on each tick. */
	size_t rendered;
	uint64_t rendered_ns;
};

static inline void vg_process_tail_seal(struct vg_process_tail *tail, uint64_t timestamp, size_t bytes)
{
	tail->sealed = tail->enabled && timestamp && bytes && !tail->advanced;
}

static inline void vg_process_tail_input(struct vg_process_tail *tail)
{
	tail->sealed = false;
}

static inline void vg_process_tail_clear(struct vg_process_tail *tail)
{
	tail->sealed = false;
	tail->advanced = false;
}

/* Same timestamp and first sample as an ordinary complete input. Fill
 * only the unread suffix of the mixer's scratch planes. An offset source
 * may still have real samples for a subsequent tick. */
static inline bool vg_process_tail_peek(struct vg_process_tail *tail, struct deque *pcm, float **out, size_t bytes,
					size_t channels, size_t rate, uint64_t timestamp, uint64_t start, uint64_t end)
{
	const size_t have = pcm[0].size;
	if (!tail->sealed || tail->advanced || !timestamp || timestamp < start || timestamp >= end ||
	    channels != 2 || rate != 48000 || bytes != AUDIO_OUTPUT_FRAMES * sizeof(float) || !have || have >= bytes ||
	    have % sizeof(float) || pcm[1].size != have)
		return false;

	for (size_t ch = 0; ch < channels; ch++) {
		deque_peek_front(&pcm[ch], out[ch], have);
		memset((uint8_t *)out[ch] + have, 0, bytes - have);
	}
	tail->rendered = have;
	tail->rendered_ns = timestamp;
	return true;
}

static inline size_t vg_process_tail_read(const struct vg_process_tail *tail, uint64_t timestamp)
{
	return tail->rendered_ns == timestamp ? tail->rendered : 0;
}
