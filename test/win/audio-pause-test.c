/* Build with cl /std:c17 /O2 /Ilibobs test/win/audio-pause-test.c.
 * No OBS runtime, device, resampler or codec required. */
#include "obs-audio-cut.h"
#include "obs-audio-sample-clock.h"
#include <stdio.h>
#include <inttypes.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

enum { rate = 48000, frames = 1024, channels = 2, tracks = 4 };
static const uint64_t base = 10000000000ULL;

static uint64_t ns(uint32_t samples)
{
	return (uint64_t)samples * 1000000000 / rate;
}

/* Reference cuts computed directly on the original ramp, independently
 * of the views returned by the encoder. Check every retained sample. */
static uint32_t boundary(uint64_t at, uint64_t raw)
{
	if (at <= raw)
		return 0;
	if (at >= raw + ns(frames))
		return frames;
	return (uint32_t)((at - raw) * rate / 1000000000);
}

static int exercise(unsigned phase, uint64_t delta, unsigned count)
{
	const uint64_t open = base + ((uint64_t)phase * 1000000000 + rate - 1) / rate;
	const uint64_t close = open + delta;
	struct track {
		uint64_t start, end;
		struct obs_temporal_history history;
		unsigned queued, units;
	} state[tracks] = {0};
	for (unsigned t = 0; t < count; t++) {
		state[t].start = open;
		state[t].end = close;
		state[t].history.awaiting_input = true;
	}

	for (unsigned block = 0; block < 9; block++) {
		const uint64_t raw = base + ns(block * frames);
		const uint32_t begin = boundary(open, raw), end = boundary(close, raw);
		for (unsigned t = 0; t < count; t++) {
			struct track *s = &state[t];
			const unsigned mark = t * 100000 + block * frames + 1;
			float pcm[channels][frames];
			for (unsigned i = 0; i < frames; i++) {
				pcm[0][i] = (float)(mark + i);
				pcm[1][i] = -pcm[0][i];
			}
			struct audio_data audio = {.data = {(uint8_t *)pcm[0], (uint8_t *)pcm[1]},
						   .frames = frames, .timestamp = raw};
			const struct obs_audio_cut cut = obs_cut_encoder_audio(&audio, rate, sizeof(float), &s->start,
										&s->end, delta, &s->history);
			CHECK(!cut.missed_resume);
			const unsigned total = audio.frames + cut.tail.frames;
			CHECK(total == frames - (end - begin));
			if (block == 0 && delta) {
				CHECK(audio.frames == phase && cut.pause_ns == open);
				CHECK(audio.timestamp == raw);
			}
			if (cut.resume_ns) {
				CHECK(cut.resume_ns == close && cut.pause_ns == open);
				CHECK(cut.tail.timestamp == open);
				CHECK(cut.tail.frames == frames - end);
			}
			for (unsigned i = 0; i < total; i++) {
				const bool tail = i >= audio.frames;
				const struct audio_data *part = tail ? &cut.tail : &audio;
				const unsigned local = tail ? i - audio.frames : i;
				const float expect = (float)(mark + i + (i >= begin ? end - begin : 0));
				CHECK(((float *)part->data[0])[local] == expect);
				CHECK(((float *)part->data[1])[local] == -expect);
			}
			s->queued += total;
			while (s->queued >= frames) {
				s->queued -= frames;
				s->units++;
			}
			CHECK(s->queued < frames);
			if (block == 8) {
				CHECK(total == frames && s->units >= 4 && !s->start && !s->end);
				CHECK(s->history.sequence == (delta ? 3 : 1));
				CHECK(s->history.rows[0].kind == VG_CONTROL_BEGIN);
				if (delta) {
					CHECK(s->history.rows[1].kind == VG_CONTROL_PAUSE);
					CHECK(s->history.rows[1].pause_ns == open);
					CHECK(s->history.rows[2].kind == VG_CONTROL_RESUME);
					CHECK(s->history.rows[2].pause_ns == open && s->history.rows[2].resume_ns == close);
				}
			}
		}
	}
	return 0;
}

static int audit(unsigned fps, unsigned ms, unsigned expected, unsigned skipped)
{
	const uint64_t interval = 1000000000ULL / fps;
	const uint64_t open = base + 2 * interval;
	const uint64_t close = open + ((uint64_t)ms * 1000000 / interval) * interval;
	uint64_t start = open, end = close;
	unsigned ignored = 0, first = 0, last = 0;
	for (unsigned i = 0; i <= 100; ++i) {
		struct audio_data audio = {.timestamp = open - 3000000 + ns(i * frames), .frames = frames};
		const struct obs_audio_cut cut = obs_cut_encoder_audio(&audio, rate, sizeof(float), &start, &end,
									close - open, NULL);
		last = audio.frames + cut.tail.frames;
		if (!i)
			first = last;
		else if (!last)
			ignored++;
		if (!i && cut.tail.frames) {
			struct obs_pcm_provenance_clock clock = {0};
			struct obs_pcm_fragment fragments[OBS_PCM_MAX_FRAGMENTS];
			const uint32_t skip = frames - cut.tail.frames;
			obs_pcm_provenance_observe(&clock, &(struct obs_pcm_source_span){
				.block = 1, .raw_ns = open - 3000000, .raw_frames = frames,
				.frames = audio.frames, .pause_ns = open});
			obs_pcm_provenance_observe(&clock, &(struct obs_pcm_source_span){
				.first = audio.frames, .block = 1, .raw_ns = open - 3000000, .raw_frames = frames,
				.retained_offset = skip, .frames = cut.tail.frames, .pause_ns = open, .resume_ns = close});
			CHECK(obs_pcm_provenance_split(&clock, 0, last, rate, 1, rate, fragments) == 2);
			CHECK(fragments[0].native_ns == open - 3000000 && fragments[0].count == 144);
			CHECK(fragments[1].native_ns == open - 3000000 + ns(skip) && fragments[1].raw_offset == skip);
			CHECK(fragments[1].offset == audio.frames && fragments[1].resume_ns == close);
		}
	}
	printf("fps=%u resume_ms=%u delta_ns=%" PRIu64 " first=%u ignored_next_100=%u last=%u audio_gate=%d\n",
	       fps, ms, close-open, first, ignored, last, !!start);
	CHECK(first == expected && ignored == skipped && last == frames && !start && !end);
	return 0;
}

/* A resume command can arrive after the opening was already processed.
 * Preserve prior offsets and never leave an orphaned temporal PAUSE. */
static int delayed_resume(void)
{
	const uint64_t previous = 1234567;
	const uint64_t next = base + ns(frames);
	for (int scenario = 0; scenario < 3; ++scenario) {
		const uint64_t open = scenario == 1 ? next : base + 3000000;
		const uint64_t close = scenario == 0 ? next + 3000000 : open;
		struct obs_temporal_history history = {.awaiting_input = true};
		uint64_t start = open, end = 0;
		struct audio_data data = {.frames = frames, .timestamp = base};
		struct obs_audio_cut cut = obs_cut_encoder_audio(&data, rate, sizeof(float), &start, &end,
									 previous, &history);
		CHECK(data.frames == (uint32_t)(scenario == 1 ? frames : 144) && data.timestamp == base - previous);
		CHECK(cut.pause_ns == open && !cut.resume_ns && history.applied_pause == open);
		data = (struct audio_data){.frames = frames, .timestamp = next};
		end = close;
		cut = obs_cut_encoder_audio(&data, rate, sizeof(float), &start, &end, previous + close - open,
					    &history);
		CHECK(!start && !end && !history.applied_pause && history.sequence == 3);
		if (scenario == 2) {
			CHECK(cut.missed_resume && !cut.resume_ns && data.frames == frames);
			CHECK(history.rows[2].kind == VG_CONTROL_BREAK);
		} else {
			CHECK(!cut.missed_resume && cut.resume_ns == close && !data.frames);
			CHECK(cut.tail.frames == (uint32_t)(scenario == 1 ? frames : frames - 144));
			CHECK(cut.tail.timestamp == open - previous && history.rows[2].kind == VG_CONTROL_RESUME);
		}
	}
	return 0;
}

int main(void)
{
	CHECK(!delayed_resume());
	CHECK(audit(30, 15, 1024, 0) == 0);
	CHECK(audit(60, 23, 225, 0) == 0);
	CHECK(audit(30, 115, 144, 3) == 0);

	/* Both gates were inside an unobserved hole, never certify it. */
	uint64_t start = base, end = base + 50;
	struct audio_data data = {.frames = frames, .timestamp = base + 100};
	struct obs_temporal_history history = {.awaiting_input = true};
	struct obs_audio_cut late = obs_cut_encoder_audio(&data, rate, sizeof(float), &start, &end, 50, &history);
	CHECK(late.missed_resume && !late.resume_ns && data.frames == frames && !start && !end);
	CHECK(history.sequence == 2 && history.rows[1].kind == VG_CONTROL_BREAK);

	for (unsigned fps = 30; fps <= 120; fps *= 2) {
		for (unsigned phase = 0; phase < frames; ++phase) {
			const uint64_t offset = ((uint64_t)phase * 1000000000 + rate - 1) / rate;
			const uint64_t durations[] = {0, 1000000000ULL / fps, ns(frames) - offset,
						      2 * ns(frames), ns(frames) - offset - 1};
			for (unsigned i = 0; i < sizeof(durations) / sizeof(*durations); ++i) {
				CHECK(!exercise(phase, durations[i], 1));
				CHECK(!exercise(phase, durations[i], tracks));
			}
		}
		printf("PASS fps=%u phases=%d durations=5 tracks=1,4 channels=2\n", fps, frames);
	}
	return 0;
}
