/******************************************************************************
    Copyright (C) 2023 by Lain Bailey <lain@obsproject.com>

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
******************************************************************************/

#include <inttypes.h>
#include "obs-internal.h"

#define VGDX_STREAM L"mixer"
#define VGDX_CAPACITY 32768
#include "obs-vg-trace.h"

#include "obs-vg-pump.h"
#include "util/util_uint64.h"

struct ts_info {
	uint64_t start;
	uint64_t end;
};

#define DEBUG_AUDIO 0
#define DEBUG_LAGGED_AUDIO 0

static void push_audio_tree(obs_source_t *parent, obs_source_t *source, void *p)
{
	struct obs_core_audio *audio = p;

	if (da_find(audio->render_order, &source, 0) == DARRAY_INVALID) {
		obs_source_t *s = obs_source_get_ref(source);
		if (s) {
			da_push_back(audio->render_order, &s);
			s->audio_is_duplicated = false;
		}
	}

	UNUSED_PARAMETER(parent);
}

static inline bool is_individual_audio_source(obs_source_t *source)
{
	return source->info.type == OBS_SOURCE_TYPE_INPUT && (source->info.output_flags & OBS_SOURCE_AUDIO) &&
	       !(source->info.output_flags & OBS_SOURCE_COMPOSITE);
}

/*
 * This version of push_audio_tree checks whether any source is an Audio Output Capture source ('Desktop Audio',
 * 'wasapi_output_capture' on Windows, 'pulse_output_capture' on Linux, 'coreaudio_output_capture' on macOS), & if the
 * corresponding device is the monitoring device. It then sets the core audio bool 'prevent_monitoring_duplication' to
 * true, which will silence all monitored sources (unless the Audio Output Capture source is muted).
 * Moreover, it has the purpose of detecting sources which appear several times in the audio tree. They are then tagged
 * as such to avoid their mixing in scenes and transitions and mixed directly as root_nodes.
 */
static void push_audio_tree2(obs_source_t *parent, obs_source_t *source, void *p)
{
	if (obs_source_removed(source))
		return;

	struct obs_core_audio *audio = p;
	size_t idx = da_find(audio->render_order, &source, 0);

	if (idx == DARRAY_INVALID) {
		/* First time we see this source → add to render order */
		obs_source_t *s = obs_source_get_ref(source);
		if (s) {
			da_push_back(audio->render_order, &s);
			s->audio_is_duplicated = false;
		}
	} else {
		/* Source already present in tree → mark as duplicated if applicable */
		obs_source_t *s = audio->render_order.array[idx];
		if (is_individual_audio_source(s) && !s->audio_is_duplicated) {
			da_push_back(audio->root_nodes, &source);
			s->audio_is_duplicated = true;
		}
	}
	UNUSED_PARAMETER(parent);
}

static inline size_t convert_time_to_frames(size_t sample_rate, uint64_t t)
{
	return (size_t)util_mul_div64(t, sample_rate, 1000000000ULL);
}

static inline void mix_audio(struct audio_output_data *mixes, obs_source_t *source, size_t channels, size_t sample_rate,
			     struct ts_info *ts)
{
	size_t total_floats = AUDIO_OUTPUT_FRAMES;
	size_t start_point = 0;

	if (source->audio_ts < ts->start || ts->end <= source->audio_ts)
		return;

	if (source->audio_ts != ts->start) {
		start_point = convert_time_to_frames(sample_rate, source->audio_ts - ts->start);
		if (start_point == AUDIO_OUTPUT_FRAMES)
			return;

		total_floats -= start_point;
	}

	for (size_t mix_idx = 0; mix_idx < MAX_AUDIO_MIXES; mix_idx++) {
		for (size_t ch = 0; ch < channels; ch++) {
			register float *mix = mixes[mix_idx].data[ch];
			register float *aud = source->audio_output_buf[mix_idx][ch];
			register float *end;

			mix += start_point;
			end = aud + total_floats;

			while (aud < end)
				*(mix++) += *(aud++);
		}
	}
}

static bool ignore_audio(obs_source_t *source, size_t channels, size_t sample_rate, uint64_t start_ts)
{
	size_t num_floats = source->audio_input_buf[0].size / sizeof(float);
	const char *name = obs_source_get_name(source);

	if (!source->audio_ts && num_floats) {
#if DEBUG_LAGGED_AUDIO == 1
		blog(LOG_DEBUG, "[src: %s] no timestamp, but audio available?", name);
#endif
		for (size_t ch = 0; ch < channels; ch++)
			deque_pop_front(&source->audio_input_buf[ch], NULL, source->audio_input_buf[0].size);
		source->last_audio_input_buf_size = 0;
		return false;
	}

	if (num_floats) {
		/* round up the number of samples to drop */
		size_t drop = (size_t)util_mul_div64(start_ts - source->audio_ts - 1, sample_rate, 1000000000ULL) + 1;
		if (drop > num_floats)
			drop = num_floats;

#if DEBUG_LAGGED_AUDIO == 1
		blog(LOG_DEBUG, "[src: %s] ignored %" PRIu64 "/%" PRIu64 " samples", name, (uint64_t)drop,
		     (uint64_t)num_floats);
#endif
		for (size_t ch = 0; ch < channels; ch++)
			deque_pop_front(&source->audio_input_buf[ch], NULL, drop * sizeof(float));

		source->last_audio_input_buf_size = 0;
		if (source->process_tail.enabled && channels == 2 && sample_rate == 48000)
			source->vg_expired += drop;
		source->audio_ts += util_mul_div64(drop, 1000000000ULL, sample_rate);
		blog(LOG_DEBUG, "[src: %s] ts lag after ignoring: %" PRIu64, name, start_ts - source->audio_ts);

		/* rounding error, adjust */
		if (source->audio_ts == (start_ts - 1))
			source->audio_ts = start_ts;

		/* source is back in sync */
		if (source->audio_ts >= start_ts)
			return true;
	} else {
#if DEBUG_LAGGED_AUDIO == 1
		blog(LOG_DEBUG, "[src: %s] no samples to ignore! ts = %" PRIu64, name, source->audio_ts);
#endif
	}

	if (!source->audio_pending || num_floats) {
		blog(LOG_WARNING,
		     "Source %s audio is lagging (over by %.02f ms) "
		     "at max audio buffering. Restarting source audio.",
		     name, (start_ts - source->audio_ts) / 1000000.);
	}

	source->audio_pending = true;
	source->audio_ts = 0;
	/* tell the timestamp adjustment code in source_output_audio_data to
	 * reset everything, and hopefully fix the timestamps */
	source->timing_set = false;
	return false;
}

/* Called while the source and its input queues are locked. Never take
 * another lock or perform I/O here. Inspect only the real deque prefix. */
static void observe_pcm_span(obs_source_t *source, size_t channels, size_t size, bool rendered)
{
	struct vg_pcm_discards *d = source->pcm_discards;
	size_t index = rendered ? d->tail_count++ : d->count++;
	if (index >= VG_PCM_MAX_DISCARDS)
		return;
	struct vg_pcm_discard *v = rendered ? &d->tails[index] : &d->items[index];
	v->pending_ns = rendered ? source->audio_ts : d->pending_ns;
	v->cleared_ns = os_gettime_ns();
	v->frames = size / sizeof(float);
	if (channels != 2 || size % sizeof(float) || v->frames >= AUDIO_OUTPUT_FRAMES ||
	    source->audio_input_buf[1].size != source->audio_input_buf[0].size || source->audio_input_buf[0].size < size)
		return;
	float left[AUDIO_OUTPUT_FRAMES], right[AUDIO_OUTPUT_FRAMES];
	deque_peek_front(&source->audio_input_buf[0], left, size);
	deque_peek_front(&source->audio_input_buf[1], right, size);
	for (size_t i = 0; i < v->frames; i++) {
		if (left[i] != 0.0f || right[i] != 0.0f) {
			v->nonzero++;
			v->last_nonzero = i + 1;
		}
	}
	v->valid = true;
}

static bool discard_if_stopped(obs_source_t *source, size_t channels)
{
	size_t last_size;
	size_t size;

	last_size = source->last_audio_input_buf_size;
	size = source->audio_input_buf[0].size;

	if (!size)
		return false;

	/* if perpetually pending data, it means the audio has stopped,
	 * so clear the audio data */
	if (last_size == size) {
		if (!source->pending_stop) {
			source->pending_stop = true;
#if DEBUG_AUDIO == 1
			blog(LOG_DEBUG, "doing pending stop trick: '%s'", source->context.name);
#endif
			return false;
		}

		if (source->pcm_discards)
			observe_pcm_span(source, channels, size, false);
		vg_process_tail_clear(&source->process_tail);
		for (size_t ch = 0; ch < channels; ch++)
			deque_pop_front(&source->audio_input_buf[ch], NULL, source->audio_input_buf[ch].size);

		source->pending_stop = false;
		source->audio_ts = 0;
		source->last_audio_input_buf_size = 0;
#if DEBUG_AUDIO == 1
		blog(LOG_DEBUG, "source audio data appears to have "
				"stopped, clearing");
#endif
		return true;
	} else {
		if (source->pcm_discards)
			source->pcm_discards->pending_ns = source->audio_ts;
		source->last_audio_input_buf_size = size;
		return false;
	}
}

#define MAX_AUDIO_SIZE (AUDIO_OUTPUT_FRAMES * sizeof(float))

static inline void discard_audio(struct obs_core_audio *audio, obs_source_t *source, size_t channels,
				 size_t sample_rate, struct ts_info *ts, uint32_t mixers)
{
	size_t total_floats = AUDIO_OUTPUT_FRAMES;
	size_t size;
	const bool process = source->process_tail.enabled && channels == 2 && sample_rate == 48000;

#if DEBUG_AUDIO == 1
	bool is_audio_source = source->info.output_flags & OBS_SOURCE_AUDIO;
#endif

	if (source->info.audio_render) {
		source->audio_ts = 0;
		return;
	}

	if (ts->end <= source->audio_ts) {
#if DEBUG_AUDIO == 1
		blog(LOG_DEBUG,
		     "can't discard, source "
		     "timestamp (%" PRIu64 ") >= "
		     "end timestamp (%" PRIu64 ")",
		     source->audio_ts, ts->end);
#endif
		return;
	}

	if (source->audio_ts < (ts->start - 1)) {
		const size_t stale = source->audio_input_buf[0].size;
		if (source->audio_pending && stale < MAX_AUDIO_SIZE && discard_if_stopped(source, channels)) {
			if (process)
				source->vg_expired += stale / sizeof(float);
			return;
		}

#if DEBUG_AUDIO == 1
		if (is_audio_source) {
			blog(LOG_DEBUG,
			     "can't discard, source "
			     "timestamp (%" PRIu64 ") < "
			     "start timestamp (%" PRIu64 ")",
			     source->audio_ts, ts->start);
		}

		/* ignore_audio should have already run and marked this source
		 * pending, unless we *just* added buffering */
		assert(audio->total_buffering_ticks < audio->max_buffering_ticks || source->audio_pending ||
		       !source->audio_ts || audio->buffering_wait_ticks);
#endif
		return;
	}

	if (source->audio_ts != ts->start && source->audio_ts != (ts->start - 1)) {
		size_t start_point = convert_time_to_frames(sample_rate, source->audio_ts - ts->start);
		if (start_point == AUDIO_OUTPUT_FRAMES) {
#if DEBUG_AUDIO == 1
			if (is_audio_source)
				blog(LOG_DEBUG, "can't discard, start point is "
						"at audio frame count");
#endif
			return;
		}

		total_floats -= start_point;
	}

	size = total_floats * sizeof(float);

	const size_t rendered = vg_process_tail_read(&source->process_tail, source->audio_ts);
	/* No later input is accepted during the drain. A source without
	 * a read has no committed ranks to retire in this pass. */
	if (process && audio->drain.rendering && source->audio_pending)
		return;
	if (process && !audio->drain.rendering) {
		const size_t available = source->audio_input_buf[0].size;
		if (source->audio_input_buf[1].size != available || available % sizeof(float))
			return;

		/* No consumer and no publication yet. Preserve the timestamp
		 * with the prefix until ordinary OBS buffering can catch up.
		 * Never re-arm a hold or stall the callback here. */
		if (!mixers && source->audio_pending && !audio->fixed_buffer && !audio->buffering_wait_ticks &&
		    audio->total_buffering_ticks < audio->max_buffering_ticks && !source->vg_restart)
			return;

		/* A peek is not a pop. An append may have completed the read
		 * since the snapshot. Expire only its already committed part.
		 * Buffering ticks discard pre-roll without publishing a mix. */
		const size_t pop = available < size ? available : size;
		size_t used = source->audio_pending ? 0 : pop;
		if (rendered && used > rendered)
			used = rendered;
		if (source->vg_frozen && used > source->vg_frozen * sizeof(float))
			used = source->vg_frozen * sizeof(float);
		source->vg_frozen = 0;
		const bool live = !audio->buffering_wait_ticks && (mixers & source->audio_mixers);
		if (live) {
			source->vg_expired += (pop - used) / sizeof(float);
			source->vg_missing += ((source->vg_restart ? pop : size) - used) / sizeof(float);
		}
		if (pop < size && !source->vg_restart) {
			/* Nothing is queued after this pop. The next continuous
			 * packet may still start inside this retired interval. */
			const uint32_t debt = (uint32_t)((size - pop) / sizeof(float));
			source->vg_skip = source->vg_skip > UINT32_MAX - debt ? UINT32_MAX : source->vg_skip + debt;
		}
		if (rendered && used && live && source->pcm_discards)
			observe_pcm_span(source, channels, used, true);
		size = pop;
	} else if (rendered && !source->audio_pending) {
		/* The buffered window can change after rendering. Only retire
		 * the real prefix consumed by this tick, never scratch zeros. */
		if (audio->buffering_wait_ticks)
			return;
		if (size > rendered)
			size = rendered;
		if (source->pcm_discards)
			observe_pcm_span(source, channels, size, true);
	}

	if (source->audio_input_buf[0].size < size) {
		if (discard_if_stopped(source, channels))
			return;

#if DEBUG_AUDIO == 1
		if (is_audio_source)
			blog(LOG_DEBUG, "can't discard, data still pending");
#endif
		/* The existing pending path advances audio_ts without consuming
		 * PCM. A later exit must not replay it at this newer timestamp. */
		if (source->process_tail.enabled && source->audio_input_buf[0].size)
			source->process_tail.advanced = true;
		source->audio_ts = ts->end;
		return;
	}

	if (size) {
		for (size_t ch = 0; ch < channels; ch++)
			deque_pop_front(&source->audio_input_buf[ch], NULL, size);
	}

	if (!source->audio_input_buf[0].size)
		vg_process_tail_clear(&source->process_tail);
	else
		source->process_tail.advanced = false;
	source->last_audio_input_buf_size = 0;

#if DEBUG_AUDIO == 1
	if (is_audio_source)
		blog(LOG_DEBUG, "audio discarded, new ts: %" PRIu64, ts->end);
#endif

	source->pending_stop = false;
	source->audio_ts = ts->end;
}

static inline bool audio_buffering_maxed(struct obs_core_audio *audio)
{
	return audio->total_buffering_ticks == audio->max_buffering_ticks;
}

static void set_fixed_audio_buffering(struct obs_core_audio *audio, size_t sample_rate, struct ts_info *ts)
{
	struct ts_info new_ts;
	size_t total_ms;
	int ticks;

	if (audio_buffering_maxed(audio))
		return;

	if (!audio->buffering_wait_ticks)
		audio->buffered_ts = ts->start;

	ticks = audio->max_buffering_ticks - audio->total_buffering_ticks;
	audio->total_buffering_ticks += ticks;

	total_ms = audio->total_buffering_ticks * AUDIO_OUTPUT_FRAMES * 1000 / sample_rate;

	blog(LOG_INFO,
	     "Enabling fixed audio buffering, total "
	     "audio buffering is now %d milliseconds",
	     (int)total_ms);

	new_ts.start =
		audio->buffered_ts - audio_frames_to_ns(sample_rate, audio->buffering_wait_ticks * AUDIO_OUTPUT_FRAMES);

	while (ticks--) {
		const uint64_t cur_ticks = ++audio->buffering_wait_ticks;

		new_ts.end = new_ts.start;
		new_ts.start = audio->buffered_ts - audio_frames_to_ns(sample_rate, cur_ticks * AUDIO_OUTPUT_FRAMES);

#if DEBUG_AUDIO == 1
		blog(LOG_DEBUG, "add buffered ts: %" PRIu64 "-%" PRIu64, new_ts.start, new_ts.end);
#endif

		deque_push_front(&audio->buffered_timestamps, &new_ts, sizeof(new_ts));
	}

	*ts = new_ts;
}

static void add_audio_buffering(struct obs_core_audio *audio, size_t sample_rate, struct ts_info *ts, uint64_t min_ts,
				const char *buffering_name)
{
	struct ts_info new_ts;
	uint64_t offset;
	uint64_t frames;
	size_t total_ms;
	size_t ms;
	int ticks;

	if (audio_buffering_maxed(audio))
		return;

	if (!audio->buffering_wait_ticks)
		audio->buffered_ts = ts->start;

	offset = ts->start - min_ts;
	frames = ns_to_audio_frames(sample_rate, offset);
	ticks = (int)((frames + AUDIO_OUTPUT_FRAMES - 1) / AUDIO_OUTPUT_FRAMES);

	audio->total_buffering_ticks += ticks;

	if (audio->total_buffering_ticks >= audio->max_buffering_ticks) {
		ticks -= audio->total_buffering_ticks - audio->max_buffering_ticks;
		audio->total_buffering_ticks = audio->max_buffering_ticks;
		blog(LOG_WARNING, "Max audio buffering reached!");
	}

	ms = ticks * AUDIO_OUTPUT_FRAMES * 1000 / sample_rate;
	total_ms = audio->total_buffering_ticks * AUDIO_OUTPUT_FRAMES * 1000 / sample_rate;

	blog(LOG_INFO,
	     "adding %d milliseconds of audio buffering, total "
	     "audio buffering is now %d milliseconds"
	     " (source: %s)\n",
	     (int)ms, (int)total_ms, buffering_name);
#if DEBUG_AUDIO == 1
	blog(LOG_DEBUG,
	     "min_ts (%" PRIu64 ") < start timestamp "
	     "(%" PRIu64 ")",
	     min_ts, ts->start);
	blog(LOG_DEBUG, "old buffered ts: %" PRIu64 "-%" PRIu64, ts->start, ts->end);
#endif

	new_ts.start =
		audio->buffered_ts - audio_frames_to_ns(sample_rate, audio->buffering_wait_ticks * AUDIO_OUTPUT_FRAMES);

	while (ticks--) {
		const uint64_t cur_ticks = ++audio->buffering_wait_ticks;

		new_ts.end = new_ts.start;
		new_ts.start = audio->buffered_ts - audio_frames_to_ns(sample_rate, cur_ticks * AUDIO_OUTPUT_FRAMES);

#if DEBUG_AUDIO == 1
		blog(LOG_DEBUG, "add buffered ts: %" PRIu64 "-%" PRIu64, new_ts.start, new_ts.end);
#endif

		deque_push_front(&audio->buffered_timestamps, &new_ts, sizeof(new_ts));
	}

	*ts = new_ts;
}

static bool audio_buffer_insufficient(struct obs_source *source, size_t sample_rate, uint64_t min_ts)
{
	size_t total_floats = AUDIO_OUTPUT_FRAMES;
	size_t size;

	if (source->info.audio_render || source->audio_pending || !source->audio_ts) {
		return false;
	}

	if (source->audio_ts != min_ts && source->audio_ts != (min_ts - 1)) {
		size_t start_point = convert_time_to_frames(sample_rate, source->audio_ts - min_ts);
		if (start_point >= AUDIO_OUTPUT_FRAMES)
			return false;

		total_floats -= start_point;
	}

	size = total_floats * sizeof(float);

	if (source->audio_input_buf[0].size < size && !vg_process_tail_read(&source->process_tail, source->audio_ts)) {
		source->audio_pending = true;
		return true;
	}

	return false;
}

static inline const char *find_min_ts(struct obs_core_data *data, uint64_t *min_ts)
{
	obs_source_t *buffering_source = NULL;
	struct obs_source *source = data->first_audio_source;
	while (source) {
		if (!source->audio_pending && source->audio_ts && source->audio_ts < *min_ts) {
			*min_ts = source->audio_ts;
			buffering_source = source;
		}

		source = (struct obs_source *)source->next_audio_source;
	}
	return buffering_source ? obs_source_get_name(buffering_source) : NULL;
}

static inline bool mark_invalid_sources(struct obs_core_data *data, size_t sample_rate, uint64_t min_ts)
{
	bool recalculate = false;

	struct obs_source *source = data->first_audio_source;
	while (source) {
		recalculate |= audio_buffer_insufficient(source, sample_rate, min_ts);
		source = (struct obs_source *)source->next_audio_source;
	}

	return recalculate;
}

static inline const char *calc_min_ts(struct obs_core_data *data, size_t sample_rate, uint64_t *min_ts)
{
	const char *buffering_name = find_min_ts(data, min_ts);
	if (mark_invalid_sources(data, sample_rate, *min_ts))
		buffering_name = find_min_ts(data, min_ts);
	return buffering_name;
}

static inline void release_audio_sources(struct obs_core_audio *audio)
{
	for (size_t i = 0; i < audio->render_order.num; i++)
		obs_source_release(audio->render_order.array[i]);
}

static inline void execute_audio_tasks(void)
{
	struct obs_core_audio *audio = &obs->audio;
	bool tasks_remaining = true;

	while (tasks_remaining) {
		pthread_mutex_lock(&audio->task_mutex);
		if (audio->tasks.size) {
			struct obs_task_info info;
			deque_pop_front(&audio->tasks, &info, sizeof(info));
			info.task(info.param);
		}
		tasks_remaining = !!audio->tasks.size;
		pthread_mutex_unlock(&audio->task_mutex);
	}
}

/* In case monitoring and an 'Audio Output Capture' source have the same device, one silences all the monitored
 * sources unless the 'Audio Output Capture' is muted.
 */
static inline bool should_silence_monitored_source(obs_source_t *source, struct obs_core_audio *audio)
{
	obs_source_t *dup_src = audio->monitoring_duplicating_source;

	if (!dup_src || !obs_source_active(dup_src))
		return false;

	if (dup_src->monitoring_type == OBS_MONITORING_TYPE_MONITOR_ONLY)
		return false;

	bool fader_muted = close_float(audio->monitoring_duplicating_source->volume, 0.0f, 0.0001f);
	bool output_capture_unmuted = !audio->monitoring_duplicating_source->muted && !fader_muted;

	if (output_capture_unmuted) {
		if (source->monitoring_type == OBS_MONITORING_TYPE_MONITOR_AND_OUTPUT &&
		    source != audio->monitoring_duplicating_source) {
			return true;
		}
	}
	return false;
}

static inline void clear_audio_output_buf(obs_source_t *source, struct obs_core_audio *audio)
{
	if (!audio->monitoring_duplicating_source)
		return;

	uint32_t aoc_mixers = audio->monitoring_duplicating_source->audio_mixers;
	uint32_t source_mixers = source->audio_mixers;

	for (size_t mix = 0; mix < MAX_AUDIO_MIXES; mix++) {
		uint32_t mix_and_val = (1 << mix);
		if ((aoc_mixers & mix_and_val) && (source_mixers & mix_and_val)) {
			for (size_t ch = 0; ch < MAX_AUDIO_CHANNELS; ch++) {
				float *buf = source->audio_output_buf[mix][ch];
				if (buf)
					memset(buf, 0, AUDIO_OUTPUT_FRAMES * sizeof(float));
			}
		}
	}
}

/* The active graph has been enumerated, but no child or scene has rendered.
 * The queue already owns the real T. Return false once, leaving T in front
 * of T+1. Never create a window before T or hold a lock across callbacks. */
static bool vg_hold_window(struct obs_core_audio *audio, struct ts_info ts, uint32_t mixers, size_t channels,
			   size_t sample_rate)
{
	struct vg_reserve_core *p = &audio->vg_reserve;
	if (!p->observe && !p->enabled)
		return false;
	if (p->held_ns && !p->next_at_ns) {
		p->next_at_ns = os_gettime_ns();
		p->next_start_ns = ts.start;
	}
	if (!mixers || !audio->root_nodes.num || audio->fixed_buffer || audio->total_buffering_ticks ||
	    audio->buffering_wait_ticks ||
	    audio->max_buffering_ticks <= 0 || p->held_ns || AUDIO_OUTPUT_FRAMES != 1024 || channels != 2 ||
	    sample_rate != 48000 || audio->buffered_timestamps.size != sizeof(ts))
		return false;

	bool eligible = false;
	for (size_t i = 0; i < audio->render_order.num; i++) {
		obs_source_t *s = audio->render_order.array[i];
		if (!s->process_tail.enabled || !obs_source_active(s) || obs_source_removed(s))
			continue;

		pthread_mutex_lock(&s->audio_buf_mutex);
		const bool short_read = vg_reserve_eligible(
			p->enabled || p->observe, audio->fixed_buffer, audio->total_buffering_ticks, audio->max_buffering_ticks,
			audio->buffering_wait_ticks, channels, sample_rate, ts.start, s->audio_ts,
			s->audio_input_buf[0].size, s->audio_input_buf[1].size, s->process_tail.enabled,
			(s->audio_mixers & mixers) != 0, s->process_tail.sealed, s->process_tail.advanced, s->audio_pending);
		if (short_read) {
			p->checks++;
			eligible = true;
			if (p->enabled && s->vg_epoch)
				s->vg_due = ts.end + VG_DRAIN_NS;
			if (s->pcm_races && !s->pcm_races->reserve.start_ns) {
				struct vg_reserve_observation *r = &s->pcm_races->reserve;
				r->start_ns = ts.start;
				r->inspect_ns = os_gettime_ns();
				r->available = s->audio_input_buf[0].size / sizeof(float);
				r->held = p->enabled;
			}
		}
		pthread_mutex_unlock(&s->audio_buf_mutex);
	}

	if (!eligible || !p->enabled)
		return false;
	p->held_ns = ts.start;
	p->held_at_ns = os_gettime_ns();
	audio->total_buffering_ticks++;
	return true;
}

bool audio_callback(void *param, uint64_t start_ts_in, uint64_t end_ts_in, uint64_t *out_ts, uint32_t mixers,
		    struct audio_output_data *mixes)
{
	struct obs_core_data *data = &obs->data;
	struct obs_core_audio *audio = &obs->audio;
	struct obs_source *source;
	size_t sample_rate = audio_output_get_sample_rate(audio->audio);
	size_t channels = audio_output_get_channels(audio->audio);
	struct ts_info ts = {start_ts_in, end_ts_in};
	size_t audio_size;
	uint64_t min_ts;

	da_resize(audio->render_order, 0);
	da_resize(audio->root_nodes, 0);

	if (!audio->drain.rendering)
		deque_push_back(&audio->buffered_timestamps, &ts, sizeof(ts));
	deque_peek_front(&audio->buffered_timestamps, &ts, sizeof(ts));
	min_ts = ts.start;

	audio_size = AUDIO_OUTPUT_FRAMES * sizeof(float);

#if DEBUG_AUDIO == 1
	blog(LOG_DEBUG, "ts %llu-%llu", ts.start, ts.end);
#endif

	/* ------------------------------------------------ */
	/* build audio render order */

	pthread_mutex_lock(&obs->video.mixes_mutex);
	for (size_t j = 0; j < obs->video.mixes.num; j++) {
		struct obs_view *view = obs->video.mixes.array[j]->view;
		if (!view)
			continue;

		pthread_mutex_lock(&view->channels_mutex);

		/* NOTE: these are source channels, not audio channels */
		for (uint32_t i = 0; i < MAX_CHANNELS; i++) {
			obs_source_t *source = view->channels[i];
			if (!source)
				continue;
			if (!obs_source_active(source))
				continue;
			if (obs_source_removed(source))
				continue;

			/* first, add top - level sources as root_nodes */
			if (obs->video.mixes.array[j]->mix_audio)
				da_push_back(audio->root_nodes, &source);

			/* Build audio tree, tag duplicate individual sources */
			obs_source_enum_active_tree(source, push_audio_tree2, audio);

			/* add top - level sources to audio tree */
			push_audio_tree(NULL, source, audio);
		}
		pthread_mutex_unlock(&view->channels_mutex);
	}
	pthread_mutex_unlock(&obs->video.mixes_mutex);

	if (!audio->drain.rendering && vg_hold_window(audio, ts, mixers, channels, sample_rate)) {
		release_audio_sources(audio);
		*out_ts = ts.start;
		return false;
	}

	pthread_mutex_lock(&data->audio_sources_mutex);

	source = data->first_audio_source;
	while (source) {
		if (!obs_source_removed(source)) {
			push_audio_tree(NULL, source, audio);
		}
		source = (struct obs_source *)source->next_audio_source;
	}

	pthread_mutex_unlock(&data->audio_sources_mutex);

	/* ------------------------------------------------ */
	/* render audio data */
	for (size_t i = 0; i < audio->render_order.num; i++) {
		obs_source_t *source = audio->render_order.array[i];
		obs_source_audio_render(source, mixers, channels, sample_rate, audio_size, ts.start, ts.end);
		if (should_silence_monitored_source(source, audio))
			clear_audio_output_buf(source, audio);

		/* if a source has gone backward in time and we can no
		 * longer buffer, drop some or all of its audio */
		if (audio_buffering_maxed(audio) && source->audio_ts != 0 && source->audio_ts < ts.start) {
			if (source->info.audio_render) {
				blog(LOG_DEBUG,
				     "render audio source %s timestamp has "
				     "gone backwards",
				     obs_source_get_name(source));

				/* just avoid further damage */
				source->audio_pending = true;
#if DEBUG_AUDIO == 1
				/* this should really be fixed */
				assert(false);
#endif
			} else {
				pthread_mutex_lock(&source->audio_buf_mutex);
				bool rerender = ignore_audio(source, channels, sample_rate, ts.start);
				pthread_mutex_unlock(&source->audio_buf_mutex);

				/* if we (potentially) recovered, re-render */
				if (rerender)
					obs_source_audio_render(source, mixers, channels, sample_rate, audio_size, ts.start,
								ts.end);
			}
		}
	}

	/* ------------------------------------------------ */
	/* get minimum audio timestamp */
	pthread_mutex_lock(&data->audio_sources_mutex);
	const char *buffering_name = calc_min_ts(data, sample_rate, &min_ts);
	pthread_mutex_unlock(&data->audio_sources_mutex);

	/* ------------------------------------------------ */
	/* if a source has gone backward in time, buffer    */
	if (audio->drain.rendering) {
		/* The terminal pass consumes real pending dates only. */
	} else if (audio->fixed_buffer) {
		if (!audio_buffering_maxed(audio)) {
			set_fixed_audio_buffering(audio, sample_rate, &ts);
		}
	} else if (min_ts < ts.start) {
		add_audio_buffering(audio, sample_rate, &ts, min_ts, buffering_name);
	}

	/* ------------------------------------------------ */
	/* mix audio */
	if (!audio->buffering_wait_ticks) {
		for (size_t i = 0; i < audio->root_nodes.num; i++) {
			obs_source_t *source = audio->root_nodes.array[i];

			if (source->audio_pending)
				continue;

			pthread_mutex_lock(&source->audio_buf_mutex);

			if (source->audio_output_buf[0][0] && source->audio_ts) {
				mix_audio(mixes, source, channels, sample_rate, &ts);
				if (audio->drain.rendering && channels == 2) {
					const uint32_t count = audio->drain.frames;
					for (size_t m = 0; m < MAX_AUDIO_MIXES; ++m)
						if ((source->audio_mixers & mixers) & (1u << m))
							VGDX("mix", source, ts.start, m, count, source->audio_ts,
							     vgdx_sample(mixes[m].data[0], mixes[m].data[1], count),
							     vgdx_sample(mixes[m].data[0], mixes[m].data[1], count ? count - 1 : 0), 0, 0);
				}
			}

			pthread_mutex_unlock(&source->audio_buf_mutex);
		}
	}

	/* ------------------------------------------------ */
	/* discard audio */
	pthread_mutex_lock(&data->audio_sources_mutex);

	source = data->first_audio_source;
	while (source) {
		pthread_mutex_lock(&source->audio_buf_mutex);
		struct vg_pcm_races *races = source->pcm_races;
		struct vg_reserve_observation *o = races ? &races->reserve : NULL;
		if (o && o->start_ns == ts.start && o->read_ns && !o->retired_ns) {
			o->retired_ns = os_gettime_ns();
			o->before = source->audio_input_buf[0].size / sizeof(float);
			o->pending = source->audio_pending;
			o->buffering = audio->buffering_wait_ticks != 0;
			o->changed |= source->audio_ts != ts.start;
		} else {
			o = NULL;
		}
		if (races && races->active)
			vg_pcm_race_retire(races->active, source->audio_input_buf, source->audio_ts, ts.start, ts.end,
					   source->audio_pending, audio->buffering_wait_ticks != 0);
		VGDX("retire", source, ts.start, ts.end, source->audio_ts, source->audio_input_buf[0].size / sizeof(float),
		     source->audio_pending, audio->buffering_wait_ticks, source->audio_mixers, audio->drain.rendering);
		discard_audio(audio, source, channels, sample_rate, &ts, mixers);
		if (o)
			o->after = source->audio_input_buf[0].size / sizeof(float);
		if (races && races->active)
			vg_pcm_race_finish(races, source->audio_input_buf, source->audio_ts);
		pthread_mutex_unlock(&source->audio_buf_mutex);

		source = (struct obs_source *)source->next_audio_source;
	}

	pthread_mutex_unlock(&data->audio_sources_mutex);

	/* ------------------------------------------------ */
	/* release audio sources */
	release_audio_sources(audio);

	deque_pop_front(&audio->buffered_timestamps, NULL, sizeof(ts));

	*out_ts = ts.start;

	if (audio->buffering_wait_ticks) {
		audio->buffering_wait_ticks--;
		return false;
	}

	struct vg_reserve_core *r = &audio->vg_reserve;
	if (r->observe) {
		if (r->last_end_ns && r->last_end_ns != ts.start)
			r->discontinuities++;
		r->last_end_ns = ts.end;
		r->published++;
		if (r->held_ns && !r->published_ns)
			r->published_ns = ts.start;
	}

	execute_audio_tasks();

	UNUSED_PARAMETER(param);
	return true;
}

/* Called on the clock thread before scheduling the next ordinary callback.
 * The graph may own T, while the clock already owns the interval following T.
 * Latch only real clock intervals. Do not consume the queue during transit. */
bool vg_audio_tick(audio_t *clock, uint64_t origin, uint64_t start, uint64_t end)
{
	struct obs_core_audio *a = &obs->audio;
	struct vg_drain *d = &a->drain;
	const long phase = os_atomic_load_long(&d->phase);
	if (phase == VG_IDLE) {
		if (!d->observed)
			return false;
		/* Preserve the final ledger until a new graph takes ownership. */
		execute_audio_tasks();
		return true;
	}
	const long epoch = os_atomic_load_long(&d->epoch);
	if (d->observed != epoch) {
		d->observed = epoch;
		d->next = start;
		deque_free(&a->buffered_timestamps);
		a->total_buffering_ticks = 0;
		a->buffering_wait_ticks = 0;
		a->buffered_ts = 0;
		struct vg_reserve_core *r = &a->vg_reserve;
		memset(&r->checks, 0, sizeof(*r) - offsetof(struct vg_reserve_core, checks));
		d->frames = 0;
	}
	if (phase == VG_OPEN) {
		d->next = end;
		return false;
	}
	if (phase == VG_DONE) {
		execute_audio_tasks();
		return true;
	}
	/* STOP may win the race with a late wakeup for an interval whose
	 * end is already before C. Collect that actual interval and the
	 * following prefix, even if the admission deadline has passed.
	 * This never extends the producer deadline or the mixing credit. */
	const size_t limit = a->max_buffering_ticks + 2;
	if (d->next < d->cut && d->next == start && start < end &&
	    a->buffered_timestamps.size / sizeof(struct ts_info) < limit) {
		struct ts_info current = {start, end};
		deque_push_back(&a->buffered_timestamps, &current, sizeof(current));
		d->next = end;
	}
	if (phase != VG_ARMED || os_gettime_ns() < d->cut + VG_DRAIN_NS)
		return true;
	if (d->next < d->cut && d->next == end && a->buffered_timestamps.size / sizeof(struct ts_info) < limit)
		return true;
	if (!os_atomic_compare_swap_long(&d->phase, VG_ARMED, VG_RENDER))
		return true;

	VGDX("render", d, origin, start, end, d->cut, d->next, 0, 0, 0);
	if (d->next < d->cut)
		d->failed = true;
	const size_t n = a->buffered_timestamps.size / sizeof(struct ts_info);
	uint64_t last_end = a->vg_reserve.last_end_ns;
	uint32_t sent = 0;
	d->rendering = true;
	for (size_t i = 0; i < n; ++i) {
		struct ts_info ts;
		deque_peek_front(&a->buffered_timestamps, &ts, sizeof(ts));
		d->frames = vg_grid_prefix(origin, ts.start, d->cut);
		VGDX("block", d, origin, ts.start, ts.end, d->cut, d->frames, a->buffering_wait_ticks, i, n);
		if (!d->frames || a->buffering_wait_ticks) {
			if (a->buffering_wait_ticks)
				--a->buffering_wait_ticks;
			deque_pop_front(&a->buffered_timestamps, NULL, sizeof(ts));
			continue;
		}
		if (a->vg_reserve.held_ns == ts.start && !a->vg_reserve.next_at_ns) {
			a->vg_reserve.next_start_ns = ts.start;
			a->vg_reserve.next_at_ns = os_gettime_ns();
		}
		if ((last_end && last_end != ts.start) || !vg_audio_emit(clock, ts.end, ts.start, d->frames)) {
			d->failed = true;
			break;
		}
		last_end = ts.end;
		sent += d->frames;
	}
	d->rendering = false;
	if (a->buffered_timestamps.size)
		d->failed = true;
	struct vg_reserve_core *r = &a->vg_reserve;
	blog(LOG_INFO, "[VGDrain.pcm] epoch=%ld cutNs=%" PRIu64 " atNs=%" PRIu64 " pending=%zu sent=%u last=%u"
	     " heldNs=%" PRIu64 " publishedNs=%" PRIu64 " discontinuities=%" PRIu64 " failed=%d",
	     epoch, d->cut, os_gettime_ns(), n, sent, d->frames, r->held_ns, r->published_ns,
	     r->discontinuities, (int)d->failed);
	VGDX("pcmEnd", d, sent, n, d->frames, r->held_ns, r->published_ns, a->total_buffering_ticks, d->failed, 0);
	if (!vg_audio_eof(clock))
		d->failed = true;
	vg_audio_only_eof(epoch, d->cut, d->failed);
	os_atomic_set_long(&d->phase, VG_DONE);
	VGDX("done", d, d->cut, d->failed, 0, 0, 0, 0, 0, 0);
	/* Hand off either the final AAC prefix or the terminal error.
	 * Neither may depend on another video callback after EOF. */
	vg_interleave_eof(epoch);
	return true;
}
