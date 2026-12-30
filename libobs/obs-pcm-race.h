#pragma once

#include "media-io/audio-io.h"
#include "util/deque.h"
#include "util/platform.h"

/* Observation builds only, per opted-in process source. Every access from
 * a producer or the mixer is under the existing audio_buf_mutex. No PCM
 * values retained, no allocation, lock or log in the measured interval. */
#define VG_PCM_RACE_LIMIT 64

struct vg_pcm_race {
	uint64_t tick_ns, tick_end_ns, read_ns, source_ns;
	uint64_t first_arrival_ns, first_supplied_ns, first_placed_ns;
	uint64_t retire_ns, actual_tick_ns, actual_end_ns, at_retire_ns, after_ns;
	uint64_t next_arrival_ns, next_supplied_ns, next_placed_ns;
	size_t wanted, available, arrivals, submitted, queued, nonzero, remaining;
	bool pending, buffering, changed, exit_seen;
};

/* One record for the first eligible window of an observed source. The
 * producer and the mixer both use the existing audio_buf_mutex. */
struct vg_reserve_observation {
	uint64_t start_ns, inspect_ns, read_ns, arrival_ns, supplied_ns, placed_ns, retired_ns;
	size_t available, added, packets, read, real, scratch_zeros, skipped, before, after;
	bool held, changed, sealed, pending, buffering;
};

struct vg_pcm_races {
	struct vg_reserve_observation reserve;
	struct vg_pcm_race items[VG_PCM_RACE_LIMIT];
	struct vg_pcm_race *active;
	struct vg_pcm_race *awaiting;
	size_t count;
};

static inline void vg_pcm_race_arm(struct vg_pcm_races *p, const struct deque *pcm, size_t channels, size_t rate,
				   uint64_t source_ns, uint64_t start, uint64_t end, bool was_pending)
{
	/* A first empty deadline counts. A permanently idle source does
	 * not generate repeated samples during an outage. */
	const size_t have = pcm[0].size;
	if (p->active || channels != 2 || rate != 48000 || !source_ns || source_ns < start || source_ns >= end ||
	    have >= AUDIO_OUTPUT_FRAMES * sizeof(float) || (!have && was_pending) || have % sizeof(float) ||
	    pcm[1].size != have)
		return;
	const uint64_t offset = ns_to_audio_frames(rate, source_ns - start);
	if (offset >= AUDIO_OUTPUT_FRAMES)
		return;
	const size_t index = p->count++;
	if (index >= VG_PCM_RACE_LIMIT)
		return;
	struct vg_pcm_race *r = p->active = &p->items[index];
	r->tick_ns = start;
	r->tick_end_ns = end;
	r->source_ns = source_ns;
	r->wanted = AUDIO_OUTPUT_FRAMES - (size_t)offset;
	r->available = have / sizeof(float);
	r->read_ns = os_gettime_ns();
}

/* Called after the real queue operation. A submission is not proof of
 * appending. Mark replacement, rebase or a rejected write explicitly. */
static inline void vg_pcm_race_arrival(struct vg_pcm_races *p, const struct deque *pcm, uint64_t source_ns,
				       uint64_t supplied_ns, uint64_t placed_ns, uint32_t frames, bool append)
{
	const uint64_t arrival = os_gettime_ns();
	/* Measure the operation that actually changed the queue. A timestamp
	 * alone does not distinguish an append from a rebase or a rejected write. */
	struct vg_reserve_observation *o = &p->reserve;
	if (o->start_ns && !o->read_ns) {
		if (!o->packets) {
			o->arrival_ns = arrival;
			o->supplied_ns = supplied_ns;
			o->placed_ns = placed_ns;
		}
		o->packets++;
		if (!append || source_ns != o->start_ns || pcm[0].size != pcm[1].size ||
		    pcm[0].size != (o->available + o->added + frames) * sizeof(float))
			o->changed = true;
		else
			o->added += frames;
	}

	if (p->awaiting) {
		p->awaiting->next_arrival_ns = arrival;
		p->awaiting->next_supplied_ns = supplied_ns;
		p->awaiting->next_placed_ns = placed_ns;
		p->awaiting = NULL;
	}
	struct vg_pcm_race *r = p->active;
	if (!r)
		return;
	if (!r->arrivals) {
		r->first_arrival_ns = arrival;
		r->first_supplied_ns = supplied_ns;
		r->first_placed_ns = placed_ns;
	}
	r->arrivals++;
	r->submitted += frames;
	if (!append || source_ns != r->source_ns || pcm[0].size != pcm[1].size ||
	    pcm[0].size != (r->available + r->submitted) * sizeof(float))
		r->changed = true;
}

static inline void vg_pcm_race_exit(struct vg_pcm_races *p)
{
	if (p->reserve.start_ns && !p->reserve.retired_ns)
		p->reserve.sealed = true;
	if (p->active)
		p->active->exit_seen = true;
	if (p->awaiting) {
		p->awaiting->exit_seen = true;
		p->awaiting = NULL;
	}
}

static inline void vg_pcm_race_retire(struct vg_pcm_race *r, struct deque *pcm, uint64_t source_ns,
				      uint64_t start, uint64_t end, bool pending, bool buffering)
{
	r->retire_ns = os_gettime_ns();
	r->actual_tick_ns = start;
	r->actual_end_ns = end;
	r->at_retire_ns = source_ns;
	r->pending = pending;
	r->buffering = buffering;
	r->queued = pcm[0].size / sizeof(float);
	if (source_ns != r->source_ns || start != r->tick_ns || end != r->tick_end_ns ||
	    pcm[0].size != pcm[1].size || pcm[0].size != (r->available + r->submitted) * sizeof(float)) {
		r->changed = true;
		return;
	}
	/* The arrival window is closed. Inspect at most the real prefix the
	 * mixer would retire, while the original queue lock is still held. */
	const size_t real = r->queued < r->wanted ? r->queued : r->wanted;
	if (real) {
		float left[AUDIO_OUTPUT_FRAMES], right[AUDIO_OUTPUT_FRAMES];
		deque_peek_front(&pcm[0], left, real * sizeof(float));
		deque_peek_front(&pcm[1], right, real * sizeof(float));
		for (size_t i = 0; i < real; i++)
			r->nonzero += left[i] != 0.0f || right[i] != 0.0f;
	}
}

static inline void vg_pcm_race_finish(struct vg_pcm_races *p, const struct deque *pcm, uint64_t source_ns)
{
	struct vg_pcm_race *r = p->active;
	r->after_ns = source_ns;
	r->remaining = pcm[0].size / sizeof(float);
	if (pcm[0].size != pcm[1].size || pcm[0].size % sizeof(float) || r->remaining > r->queued)
		r->changed = true;
	if (!r->exit_seen && !p->awaiting)
		p->awaiting = r;
	p->active = NULL;
}
