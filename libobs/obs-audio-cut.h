#pragma once

#include "media-io/audio-io.h"
#include "obs-temporal-history.h"

/* A single mixer block may contribute TWO disjoint spans to one encoder.
 * Keep raw storage immutable. Retain the same floor conversion used for
 * partial blocks, but don't lose the last sample at an exact block edge. */
struct obs_audio_cut {
	struct audio_data tail;
	uint64_t pause_ns;
	uint64_t resume_ns;
	bool missed_resume;
};

static inline uint32_t obs_audio_cut_offset(size_t rate, uint64_t ns, uint64_t duration, uint32_t frames)
{
	return ns == duration ? frames : (uint32_t)ns_to_audio_frames(rate, ns);
}

/* Caller holds the encoder's pause mutex. ts_offset includes the complete
 * duration of a requested pause once the resume command has been accepted.
 * Pre-cut samples still use the previous offset. */
static inline struct obs_audio_cut obs_cut_encoder_audio(struct audio_data *head, size_t rate, size_t stride,
							uint64_t *start, uint64_t *end, uint64_t offset,
							struct obs_temporal_history *history)
{
	struct obs_audio_cut cut = {0};
	const uint64_t raw = head->timestamp;
	const uint64_t open = *start;
	const uint64_t close = *end;

	if (open && close && close < raw) {
		/* A late command or a hole in the mixer input skipped the
		 * resume. Never suppress subsequent audio or invent a cut. */
		*start = *end = 0;
		cut.missed_resume = true;
	} else if (open && open == close && (!history || history->applied_pause != open)) {
		/* Both commands selected the same video tick and no opening
		 * has been published. The entire input remains intact. */
		*start = *end = 0;
	} else if (open) {
		const uint64_t duration = audio_frames_to_ns(rate, head->frames);
		if (close) {
			if (close - raw <= duration) {
				cut.pause_ns = open;
				cut.resume_ns = close;
				cut.tail = *head;
				const uint32_t skip = obs_audio_cut_offset(rate, close - raw, duration, head->frames);
				for (size_t i = 0; i < MAX_AV_PLANES && cut.tail.data[i]; ++i)
					cut.tail.data[i] += skip * stride;
				cut.tail.frames -= skip;
				cut.tail.timestamp = close - offset;
				*start = *end = 0;
			}
			offset -= close - open;
		}

		if (open < raw) {
			head->frames = 0;
		} else if (open - raw <= duration) {
			cut.pause_ns = open;
			head->frames = obs_audio_cut_offset(rate, open - raw, duration, head->frames);
		}
	}
	head->timestamp -= offset;

	if (history) {
		/* Publish both edges when observed in the same input. A lone
		 * RESUME is not proof of an opening that was never observed. */
		if (cut.resume_ns && open >= raw)
			obs_temporal_input(history, raw, open, 0);
		obs_temporal_input(history, raw, cut.pause_ns, cut.resume_ns);
		if (cut.missed_resume) {
			obs_temporal_push(history, VG_CONTROL_BREAK, raw, 0, 0);
			history->applied_pause = 0;
		}
	}
	return cut;
}
