/* Deterministic callback order, without the pipe or an audio device.
 * The controller can force-stop a companion after the audio thread
 * queued the graph EOF. No encoder packet will arrive after that EOF. */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d %s\n", __LINE__, #x); exit(2); } } while (0)
#define VGDX(...) ((void)0)
#define OBS_OUTPUT_ENCODE_ERROR (-8)
#define os_atomic_load_bool(p) (*(p))
#define os_atomic_set_bool(p, v) (*(p) = (v))
#define calldata_int(cd, key) ((cd)->cut)
#define calldata_bool(cd, key) ((cd)->failed)

typedef struct {
	int64_t cut;
	bool failed;
} calldata_t;

struct ffmpeg_muxer {
	int64_t stop_ts, vg_pcm_cut_us;
	uint64_t vg_file_cut_ns;
	bool audio_only, active, capturing, stopping, vg_file_profile, vg_drain_aborted;
	unsigned closes;
	int code;
};

static void deactivate(struct ffmpeg_muxer *stream, int code)
{
	++stream->closes;
	stream->code = code;
	stream->active = stream->stopping = false;
}

#include "mka-eof.inc"

static void companion(bool force, bool failed)
{
	struct ffmpeg_muxer stream = {.audio_only = true, .active = true, .capturing = true};
	calldata_t end = {.cut = 123456789, .failed = failed};
	vg_bind_cut(&stream, &end);
	ffmpeg_mux_stop(&stream, end.cut);
	CHECK(stream.stopping && !stream.capturing && stream.stop_ts == 123456);

	if (force) {
		ffmpeg_mux_stop(&stream, 0);
		ffmpeg_mux_stop(&stream, 0);
	}
	calldata_t stale = {.cut = end.cut - 1000};
	vg_mka_eof(&stream, &stale);
	CHECK(stream.active && !stream.closes);
	vg_mka_eof(&stream, &end);
	CHECK(!stream.active && stream.closes == 1);
	CHECK(stream.code == (force || failed ? OBS_OUTPUT_ENCODE_ERROR : 0));
	CHECK(stream.stop_ts == 123456);
	vg_mka_eof(&stream, &end);
	CHECK(stream.closes == 1);
}

int main(void)
{
	companion(false, false);
	companion(false, true);
	companion(true, false);
	companion(true, true);

	/* A standalone MKA still uses the next packet as its stop trigger. */
	struct ffmpeg_muxer mka = {.audio_only = true, .active = true, .capturing = true};
	ffmpeg_mux_stop(&mka, 123456789);
	ffmpeg_mux_stop(&mka, 0);
	CHECK(mka.stopping && mka.stop_ts == 0 && !mka.vg_drain_aborted);

	/* Ordinary exclusive MKV retains its original file boundary on force. */
	struct ffmpeg_muxer mkv = {.active = true, .capturing = true, .vg_file_profile = true};
	ffmpeg_mux_stop(&mkv, 123456789);
	ffmpeg_mux_stop(&mkv, 0);
	CHECK(mkv.vg_drain_aborted && mkv.vg_file_cut_ns == 123456789 && mkv.stop_ts == 123456);
	puts("MKA EOF, forced stop and standalone controls passed");
	return 0;
}
