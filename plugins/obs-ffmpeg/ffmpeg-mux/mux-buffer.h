/*
 * Copyright (c) 2023 Lain Bailey <lain@obsproject.com>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#pragma once

#include "ffmpeg-mux.h"
#include <stdio.h>
#include <stdlib.h>
#include <libavcodec/avcodec.h>
#include <libavutil/mem.h>

static inline bool allocation_failed(const char *resource)
{
	fprintf(stderr, "voidglass mux error: allocation failed: %s\n", resource);
	return false;
}

struct resize_buf {
	uint8_t *buf;
	size_t size;
	size_t capacity;
};

static inline bool resize_buf_resize(struct resize_buf *rb, size_t size)
{
	if (size > rb->capacity) {
		size_t capacity = size;
		if (rb->capacity <= SIZE_MAX / 2 && rb->capacity * 2 > size)
			capacity = rb->capacity * 2;

		/* realloc(NULL, n) also handles the first non-empty request. */
		uint8_t *buf = realloc(rb->buf, capacity);
		if (!buf)
			return false;
		rb->buf = buf;
		rb->capacity = capacity;
	}
	rb->size = size;
	return true;
}

static inline void resize_buf_free(struct resize_buf *rb)
{
	free(rb->buf);
	*rb = (struct resize_buf){0};
}

struct header {
	uint8_t *data;
	int size;
};

static inline void header_free(struct header *header)
{
	av_free(header->data);
	*header = (struct header){0};
}

/* The fresh codec parameters own the allocation until avformat_free_context. */
static inline void take_header(AVCodecParameters *par, struct header *header)
{
	par->extradata = header->data;
	par->extradata_size = header->size;
	*header = (struct header){0};
}

static inline bool ffmpeg_mux_get_header(struct header *header, enum ffm_packet_type type, uint32_t index,
					 size_t (*read_data)(void *, size_t), bool first_mka_header)
{
	struct ffm_packet_info info = {0};
	const size_t count = read_data(&info, sizeof(info));
	/* STOP before the first AAC packet closes the exclusive MKA pipe without
	 * sending headers. Fail opening and let the parent report that stop. */
	if (first_mka_header && !count && feof(stdin) && !ferror(stdin))
		return false;
	if (count != sizeof(info) || info.type != type || info.index != index ||
	    !ffm_size_valid(info.size, true)) {
		fputs("voidglass mux error: invalid codec header\n", stderr);
		return false;
	}

	/* Publish only complete, padded FFmpeg storage. The header owns it until take_header. */
	uint8_t *data = NULL;
	if (info.size) {
		data = av_mallocz((size_t)info.size + AV_INPUT_BUFFER_PADDING_SIZE);
		if (!data)
			return allocation_failed(type == FFM_PACKET_VIDEO ? "video header" : "audio header");
		if (read_data(data, info.size) != info.size) {
			av_free(data);
			fputs("voidglass mux error: incomplete codec header\n", stderr);
			return false;
		}
	}
	header_free(header);
	header->data = data;
	header->size = (int)info.size;
	return true;
}
