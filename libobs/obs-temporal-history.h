#pragma once

#include "obs-temporal-control.h"

struct obs_temporal_history {
	struct vg_temporal_control rows[OBS_TEMPORAL_CAPACITY];
	uint64_t sequence, last_input_ns, applied_pause;
	bool awaiting_input, unavailable;
};

static inline void obs_temporal_push(struct obs_temporal_history *h, uint32_t kind, uint64_t ns,
				     uint64_t pause, uint64_t resume)
{
	uint64_t seq = ++h->sequence;
	h->rows[(seq - 1) % OBS_TEMPORAL_CAPACITY] = (struct vg_temporal_control){
		.kind = kind, .seq = seq, .native_ns = ns, .pause_ns = pause, .resume_ns = resume};
}

/* Caller holds the native pause lock. A timestamp regression is a witnessed
 * break, but increasing timestamps alone say nothing about continuity. */
static inline void obs_temporal_input(struct obs_temporal_history *h, uint64_t ns, uint64_t pause, uint64_t resume)
{
	if (h->awaiting_input) {
		obs_temporal_push(h, VG_CONTROL_BEGIN, ns, 0, 0);
		h->awaiting_input = false;
	}
	if (!ns && !h->unavailable)
		obs_temporal_push(h, VG_CONTROL_UNAVAILABLE, 0, 0, 0);
	if (ns && h->last_input_ns && ns < h->last_input_ns)
		obs_temporal_push(h, VG_CONTROL_BREAK, ns, 0, 0);
	h->unavailable = !ns;
	if (ns)
		h->last_input_ns = ns;
	if (resume) {
		obs_temporal_push(h, VG_CONTROL_RESUME, ns, pause, resume);
		h->applied_pause = 0;
	} else if (pause && pause != h->applied_pause) {
		obs_temporal_push(h, VG_CONTROL_PAUSE, ns, pause, 0);
		h->applied_pause = pause;
	}
}

/* Each output owns its cursor. Overwrite emits an explicit loss with the last
 * skipped sequence. A retained suffix can still be inspected after loss. */
static inline size_t obs_temporal_copy(const struct obs_temporal_history *h, uint64_t *cursor,
				       struct vg_temporal_control *dst, size_t capacity)
{
	size_t n = 0;
	if (capacity && h->sequence - *cursor > OBS_TEMPORAL_CAPACITY) {
		*cursor = h->sequence - OBS_TEMPORAL_CAPACITY;
		dst[n++] = (struct vg_temporal_control){.kind = VG_CONTROL_LOST, .seq = *cursor};
	}
	while (n < capacity && *cursor < h->sequence) {
		dst[n++] = h->rows[*cursor % OBS_TEMPORAL_CAPACITY];
		++*cursor;
	}
	return n;
}
