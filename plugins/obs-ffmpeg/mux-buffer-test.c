#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <libavcodec/avcodec.h>
#include <libavutil/mem.h>

/* Interpose only in this test translation unit. Never request large blocks. */
static bool refuse;
static size_t requested;
static unsigned attempts, releases;

static void *test_realloc(void *old, size_t size)
{
	requested = size;
	++attempts;
	return refuse || size > 4096 ? NULL : realloc(old, size);
}

static void *test_mallocz(size_t size)
{
	requested = size;
	++attempts;
	return refuse || size > 4096 ? NULL : calloc(1, size);
}

static void test_free(void *ptr)
{
	if (ptr)
		++releases;
	free(ptr);
}

#define realloc test_realloc
#define free test_free
#define av_mallocz test_mallocz
#define av_free test_free
#include "ffmpeg-mux/mux-buffer.h"
#undef av_free
#undef av_mallocz
#undef free
#undef realloc

#define CHECK(expr)                                                         \
	do {                                                                \
		if (!(expr)) {                                              \
			fprintf(stderr, "line %d: %s\n", __LINE__, #expr);   \
			return false;                                       \
		}                                                           \
	} while (0)

static const uint8_t payload[] = {0, 0x7f, 0x80, 0xff};

static bool check_wire_sizes(void)
{
	const size_t max_header = INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE;
	CHECK(ffm_size_valid(0, true) && ffm_size_valid(max_header, true));
	CHECK(!ffm_size_valid(max_header + 1, true));
	CHECK(ffm_size_valid(INT_MAX, false) && !ffm_size_valid((size_t)INT_MAX + 1, false));
	CHECK(!ffm_size_valid(SIZE_MAX, false) && !ffm_size_valid(SIZE_MAX, true));
	return true;
}

static bool check_resize(void)
{
	struct resize_buf rb = {0};
	refuse = true;
	CHECK(resize_buf_resize(&rb, 0) && !attempts);
	CHECK(!resize_buf_resize(&rb, sizeof(payload)) && attempts == 1);
	CHECK(!rb.buf && !rb.size && !rb.capacity);

	refuse = false;
	CHECK(resize_buf_resize(&rb, sizeof(payload)) && rb.buf && rb.capacity == sizeof(payload));
	memcpy(rb.buf, payload, sizeof(payload));
	CHECK(resize_buf_resize(&rb, 2) && attempts == 2);
	const struct resize_buf old = rb;
	refuse = true;
	CHECK(!resize_buf_resize(&rb, 5) && attempts == 3 && requested == 8);
	CHECK(rb.buf == old.buf && rb.capacity == old.capacity && rb.size == 2);
	CHECK(!memcmp(rb.buf, payload, sizeof(payload)) && !releases);

	refuse = false;
	CHECK(resize_buf_resize(&rb, 5) && rb.capacity == 8 && rb.size == 5);
	CHECK(resize_buf_resize(&rb, 4096) && rb.capacity == 4096 && rb.size == 4096);
	CHECK(!memcmp(rb.buf, payload, sizeof(payload)));
	CHECK(resize_buf_resize(&rb, 0) && rb.buf && rb.capacity == 4096 && !rb.size && attempts == 5);
	resize_buf_free(&rb);
	resize_buf_free(&rb);
	CHECK(!rb.buf && !rb.size && !rb.capacity && releases == 1);

	/* Model a capacity above half the address space without backing it. */
	rb.capacity = SIZE_MAX / 2 + 1;
	CHECK(!resize_buf_resize(&rb, rb.capacity + 1) && requested == SIZE_MAX / 2 + 2);
	return true;
}

static struct ffm_packet_info info;
static size_t available;
static unsigned reads;

static size_t read_header(void *dest, size_t size)
{
	if (++reads == 1 && size == sizeof(info)) {
		memcpy(dest, &info, size);
		return size;
	}
	if (reads != 2 || !dest || size != sizeof(payload))
		return 0;
	memcpy(dest, payload, available);
	return available;
}

static bool check_header(enum ffm_packet_type type, uint32_t index)
{
	struct header header = {0};
	info = (struct ffm_packet_info){.type = type, .index = index, .size = sizeof(payload)};
	available = sizeof(payload);
	reads = attempts = releases = 0;
	refuse = false;
	CHECK(ffmpeg_mux_get_header(&header, type, index, read_header, false));
	CHECK(header.data && header.size == sizeof(payload));
	CHECK(requested == sizeof(payload) + AV_INPUT_BUFFER_PADDING_SIZE);
	CHECK(!memcmp(header.data, payload, sizeof(payload)));
	for (size_t i = sizeof(payload); i < requested; ++i)
		CHECK(header.data[i] == 0);

	uint8_t *const old = header.data;
	reads = 0;
	refuse = true;
	CHECK(!ffmpeg_mux_get_header(&header, type, index, read_header, false));
	CHECK(attempts == 2 && reads == 1 && !releases);
	CHECK(header.data == old && header.size == sizeof(payload) && !memcmp(old, payload, sizeof(payload)));

	reads = 0;
	CHECK(!ffmpeg_mux_get_header(&header, type, index + 1, read_header, false));
	CHECK(attempts == 2 && reads == 1 && header.data == old);
	reads = 0;
	CHECK(!ffmpeg_mux_get_header(&header, type == FFM_PACKET_VIDEO ? FFM_PACKET_AUDIO : FFM_PACKET_VIDEO,
				     index, read_header, false));
	CHECK(attempts == 2 && reads == 1 && header.data == old);

	reads = 0;
	refuse = false;
	--available;
	CHECK(!ffmpeg_mux_get_header(&header, type, index, read_header, false));
	CHECK(attempts == 3 && reads == 2 && releases == 1);
	CHECK(header.data == old && header.size == sizeof(payload) && !memcmp(old, payload, sizeof(payload)));

	reads = 0;
	info.size = INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE + 1;
	CHECK(!ffmpeg_mux_get_header(&header, type, index, read_header, false));
	CHECK(attempts == 3 && reads == 1 && releases == 1 && header.data == old);

	AVCodecParameters par = {0};
	take_header(&par, &header);
	CHECK(!header.data && !header.size && par.extradata == old && par.extradata_size == sizeof(payload));
	header_free(&header);
	CHECK(releases == 1);
	test_free(par.extradata);
	reads = 0;
	info.size = 0;
	CHECK(ffmpeg_mux_get_header(&header, type, index, read_header, false));
	CHECK(attempts == 3 && reads == 1 && releases == 2 && !header.data && !header.size);

	/* Initialization can stop before the stream takes ownership. */
	reads = 0;
	info.size = sizeof(payload);
	available = sizeof(payload);
	CHECK(ffmpeg_mux_get_header(&header, type, index, read_header, false));
	header_free(&header);
	header_free(&header);
	CHECK(attempts == 4 && reads == 2 && releases == 3 && !header.data && !header.size);
	return true;
}

int main(void)
{
	if (!check_wire_sizes() || !check_resize() || !check_header(FFM_PACKET_VIDEO, 0) ||
	    !check_header(FFM_PACKET_AUDIO, 1))
		return 1;
	puts("Mux buffer and codec headers: refusals, retry, padding, transfer and release verified");
	return 0;
}
