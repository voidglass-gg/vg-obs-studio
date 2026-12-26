/* Compile with process-reopen-test.py. Replay WASAPI packet dates and mixer
 * deadlines with the real input, process-tail, render and discard routines.
 * Only one source. No threads, encoding, volume scaling or wall-clock sleeps. */
#include <stdio.h>
#include <inttypes.h>
#include "obs-internal.h"
#include "util/util_uint64.h"

static struct obs_core core;
static obs_source_t item;
static uint64_t now;
#define obs (&core)
#define os_gettime_ns() now
#define audio_output_get_sample_rate(a) 48000
#define audio_output_get_channels(a) 2
#define obs_source_get_name(a) "test"
#define obs_source_active(a) true
#define obs_source_removed(a) false
#define custom_audio_render(...) abort()
#define audio_submix(...) abort()
#define apply_audio_volume(...) ((void)0)
#define blog(...) ((void)0)
#define VGDX(...) ((void)0)
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d %s\n", __LINE__, #x); exit(2); } } while (0)
#include "reopen.inc"

/* The queue floors frame positions. A frame at 48 kHz is 20,833 1/3 ns.
 * Rounding the bound up allows at most one frame on the integer ns clock. */
static const uint64_t tolerance_ns = 20834;
static const uint64_t start = 399256542360600ULL;
static float planes[MAX_AUDIO_MIXES][2][1024], mixed[MAX_AUDIO_MIXES][2][1024];
static struct audio_output_data mix[MAX_AUDIO_MIXES];

static uint64_t packet_time(unsigned ordinal, uint64_t stop, uint64_t resume)
{
	return start + ordinal * 10000000ULL + (ordinal >= 100 ? stop : 0) + (ordinal >= 200 ? resume : 0);
}

static void arrive(unsigned ordinal, uint64_t timestamp, uint64_t delivery)
{
	float data[2][480];
	for (unsigned i = 0; i < 480; i++) {
		/* Keep the process capture alive throughout the silent interval. */
		float value = ordinal >= 100 && ordinal < 200 ? 0.f : (float)(ordinal * 480 + i + 1);
		data[0][i] = value;
		data[1][i] = -value;
	}
	struct audio_data packet = {.data = {(uint8_t *)data[0], (uint8_t *)data[1]}, .frames = 480,
				    .timestamp = timestamp};
	now = delivery;
	source_output_audio_data(&item, &packet);
}

static void push(unsigned ordinal, uint64_t timestamp)
{
	arrive(ordinal, timestamp, timestamp + 10500000ULL);
}

static void setup(bool epoch)
{
	memset(&item, 0, sizeof item);
	memset(&core, 0, sizeof core);
	core.data.first_audio_source = &item;
	item.audio_mixers = 1;
	item.process_tail.enabled = true;
	item.vg_epoch = core.audio.drain.epoch = epoch;
	core.audio.drain.phase = epoch ? VG_OPEN : VG_IDLE;
	core.audio.max_buffering_ticks = 45;
	CHECK(!pthread_mutex_init(&item.audio_buf_mutex, NULL));
	CHECK(!pthread_mutex_init(&item.audio_cb_mutex, NULL));
	for (size_t m = 0; m < MAX_AUDIO_MIXES; m++)
		for (size_t ch = 0; ch < 2; ch++) {
			item.audio_output_buf[m][ch] = planes[m][ch];
			mix[m].data[ch] = mixed[m][ch];
		}
}

static void finish(void)
{
	for (int ch = 0; ch < 2; ch++)
		deque_free(&item.audio_input_buf[ch]);
	pthread_mutex_destroy(&item.audio_buf_mutex);
	pthread_mutex_destroy(&item.audio_cb_mutex);
}

static int replay(const char *name, uint64_t stop, uint64_t resume, bool epoch, uint64_t expected_expired)
{
	setup(epoch);
	unsigned next = 0, missing = 0, jumps = 0, wrong_time = 0, last = 0;
	const uint64_t first_resume = start + 2000000000ULL + stop + resume;
	for (unsigned tick = 0; tick < 200; tick++) {
		struct ts_info ts = {start + tick * 1024000000000ULL / 48000,
				     start + (tick + 1) * 1024000000000ULL / 48000};
		const uint64_t deadline = ts.end + 21333333;
		while (packet_time(next, stop, resume) + 10500000 <= deadline) {
			push(next, packet_time(next, stop, resume));
			next++;
		}
		now = deadline;
		memset(mixed, 0, sizeof mixed);
		obs_source_audio_render(&item, 1, 2, 48000, 4096, ts.start, ts.end);
		if (!item.audio_pending)
			mix_audio(mix, &item, 2, 48000, &ts);
		pthread_mutex_lock(&item.audio_buf_mutex);
		discard_audio(&core.audio, &item, 2, 48000, &ts, 1);
		pthread_mutex_unlock(&item.audio_buf_mutex);
		CHECK(item.audio_input_buf[0].size == item.audio_input_buf[1].size);
		for (unsigned i = 0; i < 1024; i++) {
			CHECK(mixed[0][1][i] == -mixed[0][0][i]);
			unsigned rank = (unsigned)mixed[0][0][i];
			unsigned dest = tick * 1024 + i;
			const uint64_t actual = start + dest * 1000000000ULL / 48000;
			if (dest < 48000) {
				CHECK(rank == dest + 1);
				continue;
			}
			/* The former tick-110 gate skipped the first 249–347 ms
			 * after reopen. Check silence up to the actual edge and
			 * require the very first returned rank, not just later steps. */
			if (!last && !rank && actual < first_resume + tolerance_ns)
				continue;
			missing += !rank;
			if (!rank)
				continue;
			jumps += rank != (last ? last + 1 : 96001);
			last = rank;
			uint64_t expected = start + stop + resume + (rank - 1) * 1000000000ULL / 48000;
			wrong_time += uint64_diff(actual, expected) > tolerance_ns;
		}
	}
	printf("%s epoch=%d missing=%u discontinuities=%u misdated=%u expired=%" PRIu64 " expected=%" PRIu64 "\n",
	       name, (int)epoch, missing, jumps, wrong_time, item.vg_expired, expected_expired);
	const bool failed = !last || missing || jumps || wrong_time || item.vg_expired != expected_expired;
	finish();
	return failed;
}

static void check_smoothing(bool process, int64_t delta)
{
	setup(false);
	item.process_tail.enabled = process;
	push(0, start);
	push(1, start + 10000000 + delta);
	CHECK(item.next_audio_ts_min == start + 20000000);
	CHECK(item.audio_input_buf[0].size == 960 * sizeof(float));
	finish();
}

/* Dates alternate between the grid and grid + 20,834 ns. Only the first
 * advance opens a single empty slot. Each return overlaps the last sample
 * by one frame and is smoothed. Further peaks meet that same frontier:
 * no extra slot per cycle, and all input ranks must survive in order. */
static void check_jitter(bool epoch)
{
	enum { packets = 16, frames = packets * 480 + 1 };
	float queue[frames];
	setup(epoch);
	for (unsigned p = 0; p < packets; p++) {
		uint64_t grid = start + p * 10000000ULL;
		push(p, grid + (p % 2 ? 20834 : 0));
		uint64_t frontier = grid + 10000000 + (p ? 20834 : 0);
		/* First placement initializes the system cursor at the queue
		 * head. Only subsequent packets leave it at the next date. */
		CHECK(item.next_audio_ts_min == frontier);
		CHECK(item.next_audio_sys_ts_min == (p ? frontier : start));
		CHECK(item.audio_input_buf[0].size == ((p + 1) * 480 + (p != 0)) * sizeof(float));
	}
	CHECK(!item.vg_expired && !item.vg_skip && item.audio_ts == start);
	uint64_t max_error = 0;
	for (unsigned ch = 0; ch < 2; ch++) {
		CHECK(item.audio_input_buf[ch].size == sizeof queue);
		deque_peek_front(&item.audio_input_buf[ch], queue, sizeof queue);
		CHECK(queue[480] == 0.f);
		for (unsigned i = 0; i < packets * 480; i++) {
			unsigned pos = i + (i >= 480);
			CHECK(queue[pos] == (ch ? -1.f : 1.f) * (i + 1));
			uint64_t actual = item.audio_ts + pos * 1000000000ULL / 48000;
			uint64_t expected = start + i * 1000000000ULL / 48000 + (i / 480 % 2 ? 20834 : 0);
			uint64_t error = uint64_diff(actual, expected);
			CHECK(error <= tolerance_ns);
			if (error > max_error)
				max_error = error;
		}
	}
	printf("jitter epoch=%d ranks=%u empty_slots=1 expired=0 max_error_ns=%" PRIu64 "\n",
	       (int)epoch, (unsigned)packets * 480, max_error);
	finish();
}

static void check_retired(unsigned gap, unsigned ticks)
{
	/* Only 480 ranks were present when the mixer committed these ticks.
	 * A forward step covers part of that deficit, even above 70 ms. */
	setup(false);
	push(0, start);
	struct ts_info ts = {start, start};
	for (unsigned i = 1; i <= ticks; ++i) {
		ts.start = ts.end;
		ts.end = start + i * 1024ULL * 62500 / 3;
		now = ts.end + 21333333;
		obs_source_audio_render(&item, 1, 2, 48000, 4096, ts.start, ts.end);
		pthread_mutex_lock(&item.audio_buf_mutex);
		discard_audio(&core.audio, &item, 2, 48000, &ts, 1);
		pthread_mutex_unlock(&item.audio_buf_mutex);
	}
	const unsigned retired = ticks * 1024 - 480;
	CHECK(item.vg_skip == retired);
	uint64_t delta = (gap * 1000000000ULL + 47999) / 48000;
	arrive(1, start + 10000000 + delta, now + 1);
	arrive(2, start + 20000000 + delta, now + 10000000);
	const unsigned expired = gap < retired ? retired - gap : 0;
	const unsigned empty = gap > retired ? gap - retired : 0;
	const unsigned count = 960 - expired + empty;
	CHECK(!item.vg_skip && item.vg_expired == expired);
	CHECK(item.audio_ts == ts.end);
	float queue[1024];
	CHECK(count <= 1024);
	for (unsigned ch = 0; ch < 2; ch++) {
		CHECK(item.audio_input_buf[ch].size == count * sizeof(float));
		deque_peek_front(&item.audio_input_buf[ch], queue, count * sizeof(float));
		for (unsigned i = 0; i < empty; i++)
			CHECK(queue[i] == 0.f);
		for (unsigned i = empty; i < count; i++) {
			unsigned rank = 481 + expired + i - empty;
			CHECK(queue[i] == (ch ? -1.f : 1.f) * rank);
			uint64_t actual = item.audio_ts + i * 1000000000ULL / 48000;
			uint64_t expected = start + delta + (rank - 1) * 1000000000ULL / 48000;
			CHECK(uint64_diff(actual, expected) <= tolerance_ns);
		}
	}
	printf("retired gap=%u expired=%u empty_slots=%u first_rank=%u\n", gap, expired, empty, 481 + expired);
	finish();
}

static void check_successor(bool epoch)
{
	setup(epoch);
	push(0, start);
	process_audio_end(&item, NULL);
	CHECK(item.vg_restart && item.process_tail.sealed);
	push(1, start + 10000000);
	CHECK(item.vg_rejected == 480 && item.audio_input_buf[0].size == 480 * sizeof(float));
	struct ts_info ts = {start, start + 21333333};
	now = ts.end + 21333333;
	obs_source_audio_render(&item, 1, 2, 48000, 4096, ts.start, ts.end);
	for (unsigned i = 0; i < 1024; ++i)
		CHECK(planes[0][0][i] == (i < 480 ? (float)(i + 1) : 0.f));
	pthread_mutex_lock(&item.audio_buf_mutex);
	discard_audio(&core.audio, &item, 2, 48000, &ts, 1);
	pthread_mutex_unlock(&item.audio_buf_mutex);
	CHECK(!item.audio_input_buf[0].size);
	push(2, start + 50000000);
	CHECK(!item.vg_restart && !item.vg_skip && !item.process_tail.sealed);
	CHECK(item.audio_ts == start + 50000000 && item.audio_input_buf[0].size == 480 * sizeof(float));
	finish();
}

static void check_reserve(bool late)
{
	setup(true);
	struct obs_core_audio *a = &core.audio;
	struct ts_info ts = {start, start + 21333333};
	obs_source_t *entry = &item;
	a->render_order.array = a->root_nodes.array = &entry;
	a->render_order.num = a->root_nodes.num = 1;
	deque_push_back(&a->buffered_timestamps, &ts, sizeof(ts));
	push(0, start);
	now = ts.end;
	CHECK(!vg_hold_window(a, ts, 1, 2, 48000)); /* disabled by default */
	a->vg_reserve.enabled = true;
	CHECK(!vg_hold_window(a, ts, 2, 2, 48000)); /* track not routed */
	CHECK(vg_hold_window(a, ts, 1, 2, 48000));
	CHECK(a->total_buffering_ticks == 1 && item.vg_due == ts.end + 21333333);
	CHECK(!vg_hold_window(a, ts, 1, 2, 48000));
	CHECK(a->buffered_timestamps.size == sizeof(ts));
	const uint64_t arrival = item.vg_due - !late;
	arrive(1, start + 10000000, arrival);
	arrive(2, start + 20000000, arrival);
	now = ts.end + 21333333;
	obs_source_audio_render(&item, 1, 2, 48000, 4096, ts.start, ts.end);
	CHECK(!item.audio_pending);
	for (unsigned i = 0; i < 1024; ++i) {
		const float expected = late && i >= 480 ? 0.f : (float)(i + 1);
		CHECK(planes[0][0][i] == expected && planes[0][1][i] == -expected);
	}
	pthread_mutex_lock(&item.audio_buf_mutex);
	discard_audio(a, &item, 2, 48000, &ts, 1);
	pthread_mutex_unlock(&item.audio_buf_mutex);
	CHECK(item.vg_expired == (late ? 544 : 0));
	CHECK(item.audio_input_buf[0].size == 416 * sizeof(float));
	float tail[416];
	deque_peek_front(&item.audio_input_buf[0], tail, sizeof(tail));
	for (unsigned i = 0; i < 416; i++)
		CHECK(tail[i] == 1025.f + i);
	deque_free(&a->buffered_timestamps);
	finish();
}

static void check_cut_grid(void)
{
	/* Independent integer oracle: 3 samples last exactly 62,500 ns.
	 * Walk all three clock phases, including every possible AAC tail. */
	for (uint64_t block = 0; block < 3; ++block) {
		uint64_t base = start + block * 1024 * 62500 / 3;
		for (unsigned i = 0; i < 1024; ++i) {
			uint64_t at = start + (block * 1024 + i) * 62500 / 3;
			CHECK(vg_grid_prefix(start, base, at) == i);
			CHECK(vg_grid_prefix(start, base, at + 1) == i + 1);
		}
	}
}

void check_interleave(void);
void check_encoder_eof(void);

int main(void)
{
	check_interleave();
	check_encoder_eof();
	check_reserve(false);
	check_reserve(true);
	check_cut_grid();
	puts("reserve deadline, retired suffix and 6144 exclusive cut boundaries passed");
	int failed = 0;
	printf("rate=48000 tolerance_ns=%" PRIu64 "\n", tolerance_ns);
	check_smoothing(false, 25000000);
	check_smoothing(true, 20833);
	check_smoothing(true, -2000000);
	for (int epoch = 0; epoch < 2; epoch++) {
		check_successor(epoch);
		failed |= replay("steady", 0, 0, epoch, 0);
		failed |= replay("independent", 5339600, 12818800, epoch, 0);
		failed |= replay("game", 5849900, 91823400, epoch, 0);
		failed |= replay("single-step", 0, 25000000, epoch, 0);
	}
	if (!failed) {
		check_jitter(false);
		check_jitter(true);
		check_retired(0, 1);
		check_retired(48, 1);
		check_retired(240, 1);
		check_retired(544, 1);
		check_retired(592, 1);
		check_retired(3359, 4);
		check_retired(3360, 4);
		check_retired(3361, 4);
	}
	return failed;
}
