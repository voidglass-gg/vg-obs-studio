/* Compiled by process-tail-test.py with production mixer routines from
 * both revisions. Only the clock, locks, source shell and unity gain are
 * simulated. Use real wrapped deques and inspect both output channels. */
#include "obs-process-tail.h"
#include "observations.h"
#include "util/platform.h"
#define os_gettime_ns simulated_now
#include <stdio.h>
#include <stdlib.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); exit(1); } } while (0)
#define OBS_SOURCE_SUBMIX (1 << 12)
enum { frames = AUDIO_OUTPUT_FRAMES, rate = 48000, capacity = 5 * frames };
static const uint64_t base = 10000000000ULL;
static uint64_t now;
static uint64_t os_gettime_ns(void) { return now; }
#include "obs-pcm-race.h"
static void pthread_mutex_lock(int *lock) { CHECK(!*lock); *lock = 1; }
static void pthread_mutex_unlock(int *lock) { CHECK(*lock); *lock = 0; }
#define apply_audio_volume(source, mixers, channels, rate) ((void)0)
typedef void calldata_t;
struct obs_core_audio { unsigned buffering_wait_ticks; };
struct ts_info { uint64_t start, end; };
typedef struct obs_source {
	struct { bool audio_render; uint32_t output_flags; } info;
	struct deque audio_input_buf[2];
	float *audio_output_buf[MAX_AUDIO_MIXES][2];
	bool audio_pending, pending_stop;
	uint64_t audio_ts;
	int audio_buf_mutex;
	size_t last_audio_input_buf_size;
	uint32_t audio_mixers;
	struct vg_pcm_discards *pcm_discards;
	struct vg_pcm_races *pcm_races;
	struct vg_process_tail process_tail;
} obs_source_t;
#include "mixer.h"

static struct obs_source source;
static struct vg_pcm_discards observations;
static float samples[2][capacity];
static float scratch[MAX_AUDIO_MIXES][2][frames];
static float output[MAX_AUDIO_MIXES][2][frames];

static void prepare(unsigned offset, unsigned count, unsigned nonzero, bool application)
{
	CHECK(offset < frames && nonzero <= count && count <= capacity);
	source = (struct obs_source){.audio_ts = base + ((uint64_t)offset * 1000000000 + rate - 1) / rate,
				     .audio_mixers = 1, .pcm_discards = &observations};
	source.process_tail.enabled = application;
	observations = (struct vg_pcm_discards){0};
	const unsigned start = capacity - 7;
	for (unsigned ch = 0; ch < 2; ++ch) {
		for (unsigned i = 0; i < count; ++i)
			samples[ch][(start + i) % capacity] = i < nonzero ? (ch ? -1.0f : 1.0f) * (i + 1) : 0.0f;
		source.audio_input_buf[ch] = (struct deque){
			.data = samples[ch], .size = count * sizeof(float), .start_pos = start * sizeof(float),
			.end_pos = (start + count) % capacity * sizeof(float), .capacity = sizeof(samples[ch])};
		for (unsigned mix = 0; mix < MAX_AUDIO_MIXES; ++mix)
			source.audio_output_buf[mix][ch] = scratch[mix][ch];
	}
}

static void seal(void)
{
#if !BASELINE
	process_audio_end(&source, NULL);
#endif
}

static void tick(unsigned index, bool buffering)
{
	struct obs_core_audio audio = {.buffering_wait_ticks = buffering};
	struct ts_info ts = {base + audio_frames_to_ns(rate, index * frames),
			     base + audio_frames_to_ns(rate, (index + 1) * frames)};
	now = ts.end;
	struct audio_output_data mixes[MAX_AUDIO_MIXES] = {0};
	memset(output, 0, sizeof(output));
	memset(scratch, 0x7f, sizeof(scratch));
	for (unsigned mix = 0; mix < MAX_AUDIO_MIXES; ++mix)
		for (unsigned ch = 0; ch < 2; ++ch)
			mixes[mix].data[ch] = output[mix][ch];
	source.process_tail.rendered = 0;
#if BASELINE
	process_audio_source_tick(&source, 1, 2, rate, MAX_AUDIO_SIZE);
#else
	process_audio_source_tick(&source, 1, 2, rate, MAX_AUDIO_SIZE, ts.start, ts.end);
#endif
	audio_buffer_insufficient(&source, rate, ts.start);
	if (!source.audio_pending && !buffering)
		mix_audio(mixes, &source, 2, rate, &ts);
	pthread_mutex_lock(&source.audio_buf_mutex);
	discard_audio(&audio, &source, 2, rate, &ts);
	pthread_mutex_unlock(&source.audio_buf_mutex);
	CHECK(source.audio_input_buf[0].size == source.audio_input_buf[1].size);
}

static void verify(unsigned index, unsigned offset, unsigned nonzero)
{
	for (unsigned i = 0; i < frames; ++i) {
		unsigned pos = index * frames + i;
		float want = pos >= offset && pos - offset < nonzero ? (float)(pos - offset + 1) : 0.0f;
		CHECK(output[0][0][i] == want && output[0][1][i] == -want);
		CHECK(output[1][0][i] == 0.0f && output[1][1][i] == 0.0f);
	}
}

static void audit(unsigned count, unsigned nonzero)
{
	prepare(0, count, nonzero, true);
	seal();
	for (unsigned tick_id = 0; tick_id < 4; ++tick_id) {
		tick(tick_id, false);
		verify(tick_id, 0, BASELINE ? 0 : nonzero);
	}
	CHECK(!source.audio_input_buf[0].size);
#if BASELINE
	CHECK(observations.count == 1 && observations.items[0].valid && observations.items[0].frames == count);
	CHECK(observations.items[0].nonzero == nonzero);
#else
	CHECK(!observations.count && observations.tail_count == 1);
	CHECK(observations.tails[0].valid && observations.tails[0].pending_ns == base);
	CHECK(observations.tails[0].frames == count && observations.tails[0].nonzero == nonzero);
#endif
	printf("%s frames=%u nonzero=%u rendered_nonzero=%u discarded=%zu\n",
	       BASELINE ? "before" : "after", count, nonzero, BASELINE ? 0 : nonzero, observations.count);
}

#if !BASELINE
static void exercise(unsigned offset, unsigned count)
{
	prepare(offset, count, count, true);
	seal();
	for (unsigned n = 0; n < 6; n++) {
		tick(n, false);
		verify(n, offset, count);
		const unsigned elapsed = (n + 1) * frames - offset;
		CHECK(source.audio_input_buf[0].size == (elapsed < count ? count - elapsed : 0) * sizeof(float));
	}
	CHECK(!observations.count && !source.process_tail.sealed);
}

static void controls(void)
{
	/* A window loss, a normal pause and microphone retirement never opt in. */
	for (unsigned mode = 0; mode < 2; ++mode) {
		prepare(0, 384, 384, mode == 0);
		if (mode) seal();
		tick(0, false);
		verify(0, 0, 0);
		CHECK(source.audio_pending && !observations.tail_count);
	}
	prepare(0, 864, 384, true);
	tick(0, false); // native pending path already moved the timestamp
	CHECK(source.audio_ts > base && source.process_tail.advanced);
	seal();
	tick(1, false);
	verify(1, 0, 0);
	CHECK(!observations.tail_count);
	prepare(0, 10, 10, true);
	seal();
	tick(1, false); // the mix cursor already passed this interval
	CHECK(source.audio_pending && !observations.tail_count);
	prepare(0, 10, 10, true);
	seal();
	tick(0, true); // buffered tick, no real data consumed
	CHECK(source.audio_input_buf[0].size == 10 * sizeof(float) && !observations.tail_count);
	tick(0, false);
	verify(0, 0, 10);
	CHECK(!source.audio_input_buf[0].size && observations.tail_count == 1);
	prepare(0, 10, 10, true);
	seal();
	vg_process_tail_input(&source.process_tail);
	tick(0, false);
	CHECK(source.audio_pending && !observations.tail_count);
	prepare(0, 0, 0, true);
	seal();
	CHECK(!source.process_tail.sealed);
}
#endif

int main(void)
{
	audit(864, 384);
	audit(10, 10);
	audit(220, 0);
#if !BASELINE
	for (unsigned i = 0; i < frames; ++i) {
		exercise(0, 2 * frames + i);
		exercise(i, 864);
		exercise(i, frames);
		exercise(i, 3 * frames + 1);
	}
	controls();
	puts("PASS 1024 terminal phases, 1024 starting offsets, 4096 stereo ramps, late/empty/new-generation controls");
#endif
	return 0;
}
