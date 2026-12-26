/* The real PCM queues and send/EOF routines feed a controlled codec.
 * Decoded AAC cannot prove how many useful samples were submitted. */
#include <stdio.h>
#include "obs-internal.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "encoder %d %s\n", __LINE__, #x); exit(2); } } while (0)
#define VGDX(...) ((void)0)
#define blog(...) ((void)0)
#define vg_pcm_block(...) ((void)0)

static struct obs_encoder enc;
static float samples[2][1024], scratch[2][1024];
static unsigned tail, submitted, requests, delivered;
static bool stall, reject;

static void receive_audio(void *param, size_t mix, struct audio_data *data)
{
	abort(); /* only the callback identity is used */
}

static bool submit(struct encoder_frame *frame)
{
	CHECK(frame->frames == tail && frame->pts == 4096 && ++submitted == 1);
	for (unsigned ch = 0; ch < 2; ++ch) {
		CHECK(frame->linesize[ch] == tail * sizeof(float));
		CHECK(!memcmp(frame->data[ch], samples[ch], frame->linesize[ch]));
	}
	return !reject;
}

static bool flush(void *data, struct encoder_frame *frame, struct encoder_packet *packet, bool *received)
{
	CHECK(data == &enc && !frame && packet->encoder == &enc);
	CHECK(enc.cur_pts == 4096 + tail && submitted == !!tail);
	*received = ++requests <= 2 || stall;
	packet->pts = requests;
	return true;
}

#define do_encode(encoder, frame, time) submit(frame)
#define send_off_encoder_packet(encoder, ok, received, packet) \
	do { CHECK(ok); if (received) CHECK((packet)->pts == ++delivered); } while (0)
#include "encoder-eof.inc"

void check_encoder_eof(void)
{
	enc.info.id = "ffmpeg_aac";
	enc.info.encode = flush;
	enc.context.data = &enc;
	enc.planes = 2;
	enc.blocksize = sizeof(float);
	enc.framesize = 1024;
	enc.framesize_bytes = sizeof(samples[0]);
	enc.start_ts = 1;
	for (unsigned ch = 0; ch < 2; ++ch) {
		enc.audio_output_buffer[ch] = (uint8_t *)scratch[ch];
		for (unsigned i = 0; i < 1024; ++i)
			samples[ch][i] = (ch ? -1.f : 1.f) * (i + 1);
	}
	for (tail = 0; tail < 1024; ++tail) {
		submitted = requests = delivered = 0;
		enc.cur_pts = 4096;
		for (unsigned ch = 0; ch < 2; ++ch)
			deque_push_back(&enc.audio_input_buffer[ch], samples[ch], tail * sizeof(float));
		CHECK(vg_encoder_eof(receive_audio, &enc));
		CHECK(requests == 3 && delivered == 2);
		CHECK(!enc.audio_input_buffer[0].size && !enc.audio_input_buffer[1].size);
	}
	/* No false success for a stalled codec, mismatched planes or a
	 * rejected partial frame. A rejected frame must not advance PTS. */
	enc.cur_pts = 4096;
	tail = submitted = requests = delivered = 0;
	stall = true;
	CHECK(!vg_encoder_eof(receive_audio, &enc) && requests == 8);
	stall = false;
	requests = 0;
	tail = 1;
	deque_push_back(&enc.audio_input_buffer[0], samples[0], sizeof(float));
	CHECK(!vg_encoder_eof(receive_audio, &enc) && !submitted && !requests);
	deque_push_back(&enc.audio_input_buffer[1], samples[1], sizeof(float));
	reject = true;
	CHECK(!vg_encoder_eof(receive_audio, &enc) && enc.cur_pts == 4096 && !requests);
	for (unsigned ch = 0; ch < 2; ++ch)
		deque_free(&enc.audio_input_buffer[ch]);
	puts("AAC residuals 0..1023, delayed packets and encoder failures passed");
}
