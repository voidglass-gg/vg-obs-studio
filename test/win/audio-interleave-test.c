/* Linked into process-reopen-test. Use the actual packet queue policies,
 * replacing only scheduling, delivery and the output's lifetime fences. */
#include <stdio.h>
#include "obs-internal.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "interleave %d %s\n", __LINE__, #x); exit(2); } } while (0)
static struct obs_core core;
static struct obs_output output;
static struct encoder_packet queue[6];
static int64_t sent[6];
static unsigned count, errors, joins;
static bool locked;

#define obs (&core)
#define VGDX(...) ((void)0)
#define blog(...) ((void)0)
#define stopping(out) true
#define active(out) ((out)->active)
#define data_active(out) ((out)->data_active)
#define obs_output_release(out) CHECK(!locked)
#define obs_in_task_thread(type) false
#define os_event_wait(event) CHECK(++joins == 1)
#define obs_queue_task(type, task, data, wait) CHECK((wait) && ++joins == 2)
#define vg_request_dispatch(out) CHECK(false)
struct vg_lock_sample { bool task; };
#define vg_enter(out, sample, task) do { CHECK(!locked); locked = true; } while (0)
#define vg_leave(out, sample) do { CHECK(locked); locked = false; } while (0)

static void failure(void *data, struct encoder_packet *packet)
{
	CHECK(!locked && !packet && data == &output);
	++errors;
	output.data_active = false;
}

static void deliver_interleaved(struct obs_output *out, size_t i, const struct vg_lock_sample *deferred)
{
	if (deferred)
		vg_leave(out, deferred);
	CHECK(i < out->interleaved_packets.num && count < 6);
	sent[count++] = queue[i].pts;
	memmove(queue + i, queue + i + 1, (--out->interleaved_packets.num - i) * sizeof(*queue));
}

#include "interleave.inc"

/* During a deferred terminal delivery the plugin may still be active.
 * A second encoder error must not reopen the fence or reenter the muxer. */
static unsigned forces, disconnects;
static bool detach_on_force;
static void force(struct obs_output *out)
{
	++forces;
	if (detach_on_force)
		os_atomic_set_long(&out->vg_dispatch, 2);
}
#define obs_output_force_stop(out) force(out)
#define remove_connection(...) (++disconnects)
#include "full-stop.inc"

static void concurrent_failure(void)
{
	struct obs_encoder encoder = {0};
	struct obs_output *target = &output;
	encoder.outputs.array = &target;
	encoder.outputs.num = 1;
	CHECK(!pthread_mutex_init(&encoder.outputs_mutex, NULL));
	CHECK(!pthread_mutex_init(&encoder.callbacks_mutex, NULL));
	CHECK(!pthread_mutex_init(&output.interleaved_mutex, NULL));
	full_stop(&encoder);
	pthread_mutex_destroy(&output.interleaved_mutex);
	pthread_mutex_destroy(&encoder.callbacks_mutex);
	pthread_mutex_destroy(&encoder.outputs_mutex);
}

static void reset(size_t n)
{
	memset(&output, 0, sizeof(output));
	output.interleaved_packets.array = queue;
	output.interleaved_packets.num = n;
	output.info.encoded_packet = failure;
	output.context.data = &output;
	output.active = output.data_active = output.vg_initialized = true;
	output.video_encoders[0] = (obs_encoder_t *)&output;
	output.highest_video_ts[0] = 100;
	count = errors = joins = 0;
	CHECK(!locked);
}

void check_interleave(void)
{
	/* Ordinary MKV. The video signal sorts before the last AAC on track
	 * one. A witness from track zero alone cannot authorize closure. */
	const uint64_t cut = 1000000999;
	reset(4);
	queue[0] = (struct encoder_packet){.type = OBS_ENCODER_AUDIO, .pts = 1, .audio_encoder_pts = -1024};
	queue[1] = (struct encoder_packet){.type = OBS_ENCODER_VIDEO, .pts = 2, .sys_dts_usec = 1000000};
	queue[2] = (struct encoder_packet){.type = OBS_ENCODER_AUDIO, .pts = 3, .audio_sample_timestamp = cut};
	queue[3] = (struct encoder_packet){.type = OBS_ENCODER_AUDIO, .pts = 4, .track_idx = 1,
					   .audio_sample_timestamp = cut - 1, .sys_dts_usec = 1000001};
	vg_file_send(&output, cut, 3, 1);
	CHECK(count == 1 && sent[0] == 1);
	queue[3] = (struct encoder_packet){.type = OBS_ENCODER_AUDIO, .pts = 5, .track_idx = 1,
					   .audio_sample_timestamp = cut};
	output.interleaved_packets.num++;
	vg_file_send(&output, cut, 3, 0);
	CHECK(count == 3 && sent[1] == 4 && sent[2] == 2 && output.interleaved_packets.num == 2);

	/* Graph EOF. No premature close during rendering, no takeover of
	 * another graph, no last AAC before opposing video credit. */
	reset(2);
	struct vg_drain *d = &core.audio.drain;
	d->cut = cut;
	d->epoch = output.vg_epoch = 7;
	d->phase = VG_RENDER;
	queue[0] = (struct encoder_packet){.type = OBS_ENCODER_VIDEO, .pts = 9, .sys_dts_usec = 1000000};
	queue[1] = (struct encoder_packet){.type = OBS_ENCODER_AUDIO, .pts = 8, .dts_usec = 100};
	send_interleaved(&output);
	CHECK(!count && !errors);
	d->phase = VG_DONE;
	d->epoch++;
	vg_dispatch_task(&output);
	CHECK(!count && !errors);
	d->epoch--;
	vg_dispatch_task(&output);
	CHECK(!count && !errors);
	output.highest_video_ts[0]++;
	vg_dispatch_task(&output);
	CHECK(count == 2 && sent[0] == 8 && sent[1] == 9 && !errors);

	/* PCM or encoder failure, even before the first video packet. */
	reset(0);
	output.vg_epoch = d->epoch;
	output.vg_initialized = false;
	d->failed = true;
	vg_dispatch_task(&output);
	CHECK(!count && errors == 1 && !output.data_active);
	CHECK(os_atomic_load_long(&output.vg_dispatch) == 2);
	/* Model the interval between detaching the terminal and plugin return.
	 * Also exercise a terminal detached during the forced stop itself. */
	output.data_active = true;
	concurrent_failure();
	CHECK(!forces && errors == 1 && disconnects == 1);
	output.vg_dispatch = 1;
	detach_on_force = true;
	concurrent_failure();
	CHECK(forces == 1 && errors == 1 && disconnects == 2);
	detach_on_force = false;
	reset(0);
	concurrent_failure();
	CHECK(forces == 2 && errors == 1 && disconnects == 3);
	/* Companion EOF can already be queued while the clock is in RENDER. */
	output.vg_epoch = d->epoch;
	output.info.flags = OBS_OUTPUT_AUDIO;
	d->phase = VG_RENDER;
	vg_join_interleave(&output, NULL);
	CHECK(joins == 2);
	/* The companion fence must not depend on observing a particular
	 * phase. A/V must join from RENDER even with no visible dispatch. */
	joins = 0;
	d->phase = VG_ARMED;
	vg_join_interleave(&output, NULL);
	CHECK(joins == 2);
	output.info.flags |= OBS_OUTPUT_VIDEO;
	joins = 0;
	vg_join_interleave(&output, NULL);
	CHECK(joins == 1);
	joins = 0;
	d->phase = VG_RENDER;
	vg_join_interleave(&output, NULL);
	CHECK(joins == 2);
	joins = 0;
	d->phase = VG_DONE;
	vg_join_interleave(&output, NULL);
	CHECK(joins == 2);
	puts("MKV track cut, deferred interleave, failed EOF, concurrent failure and companion fence passed");
}
