#include "mux-geometry.h"
#include <util/platform.h>
#include <limits.h>
#include <string.h>

/* Only EBML headers and scalar metadata are visited. The encoded payload is
 * skipped by its serialized size, including after H.264 reframing. */
struct element {
	uint32_t id;
	size_t start, data, end;
};

static bool vint(const uint8_t *buf, size_t *at, size_t end, bool id, uint64_t *value)
{
	if (*at >= end || !buf[*at])
		return false;
	uint8_t first = buf[(*at)++];
	uint8_t marker = 0x80;
	while (!(first & marker))
		marker >>= 1;
	uint64_t result = id ? first : first ^ marker;
	for (uint8_t bit = 0x80; bit != marker; bit >>= 1) {
		if (*at >= end)
			return false;
		result = (result << 8) | buf[(*at)++];
	}
	*value = result;
	return true;
}

static bool next(const uint8_t *buf, size_t *at, size_t end, struct element *e)
{
	uint64_t id, size;
	e->start = *at;
	if (!vint(buf, at, end, true, &id) || id > UINT32_MAX || !vint(buf, at, end, false, &size) || size > end - *at)
		return false;
	e->id = (uint32_t)id;
	e->data = *at;
	e->end = *at += (size_t)size;
	return true;
}

static bool number(const uint8_t *buf, struct element e, uint64_t *n)
{
	if (e.end == e.data || e.end - e.data > 8)
		return false;
	uint64_t value = 0;
	for (size_t i = e.data; i < e.end; ++i)
		value = (value << 8) | buf[i];
	*n = value;
	return true;
}

static bool sample_rate(const uint8_t *buf, struct element audio, uint32_t *rate)
{
	for (size_t at = audio.data; at < audio.end;) {
		struct element e;
		if (!next(buf, &at, audio.end, &e))
			return false;
		if (e.id != 0xb5)
			continue;
		uint64_t bits;
		if (*rate || !number(buf, e, &bits))
			return false;
		double hz;
		if (e.end - e.data == 8) {
			memcpy(&hz, &bits, sizeof(hz));
		} else if (e.end - e.data == 4) {
			uint32_t small = (uint32_t)bits;
			float f;
			memcpy(&f, &small, sizeof(f));
			hz = f;
		} else {
			return false;
		}
		if (!(hz >= 1 && hz <= UINT32_MAX) || (uint32_t)hz != hz)
			return false;
		*rate = (uint32_t)hz;
	}
	return *rate != 0;
}

static bool track_entry(const uint8_t *buf, struct element entry, struct vg_index_track *t)
{
	unsigned codec_kind = 0;
	for (size_t at = entry.data; at < entry.end;) {
		struct element e;
		uint64_t n;
		if (!next(buf, &at, entry.end, &e))
			return false;
		switch (e.id) {
		case 0xd7:
			if (t->number || !number(buf, e, &n) || !n || n > UINT32_MAX)
				return false;
			t->number = (uint32_t)n;
			break;
		case 0x73c5:
			if (t->uid || !number(buf, e, &t->uid))
				return false;
			break;
		case 0x83:
			if (t->kind || !number(buf, e, &n) || (n != 1 && n != 2))
				return false;
			t->kind = (uint32_t)n;
			break;
		case 0x86:
			if (codec_kind)
				return false;
			if (e.end - e.data == 15 && !memcmp(buf + e.data, "V_MPEG4/ISO/AVC", 15))
				codec_kind = 1;
			else if (e.end - e.data == 5 && !memcmp(buf + e.data, "A_AAC", 5))
				codec_kind = 2;
			else
				return false;
			break;
		case 0x56aa:
			if (!number(buf, e, &t->codec_delay_ns))
				return false;
			break;
		case 0x23e383:
			if (!number(buf, e, &t->default_duration_ns))
				return false;
			break;
		case 0xe1:
			if (!sample_rate(buf, e, &t->rate))
				return false;
			break;
		}
	}
	return t->number && t->uid && codec_kind == t->kind && codec_kind && ((t->kind == 2) == (t->rate != 0));
}

static bool tracks(struct vg_mux_geometry *g, const uint8_t *buf, size_t size)
{
	struct vg_index_track result[16] = {0};
	size_t count = 0;
	for (size_t at = 0; at < size;) {
		struct element e;
		if (!next(buf, &at, size, &e))
			return false;
		if (e.id == 0xae && (count == 16 || !track_entry(buf, e, &result[count++])))
			return false;
	}
	if (!count || !g->scale)
		return false;
	if (g->track_count) {
		/* Trailer may rewrite the stored Tracks master. Only accept fields
		 * that still describe the originally admitted physical tracks. */
		if (count != g->track_count)
			return false;
		for (size_t i = 0; i < count; ++i) {
			const struct vg_index_track *a = &g->tracks[i], *b = &result[i];
			if (a->number != b->number || a->kind != b->kind || a->rate != b->rate || a->uid != b->uid ||
			    a->codec_delay_ns != b->codec_delay_ns || a->default_duration_ns != b->default_duration_ns)
				return false;
		}
		return true;
	}
	memcpy(g->tracks, result, sizeof(result));
	g->track_count = count;
	vg_index_tracks(g->index, result, count, g->scale);
	return true;
}

static bool field(const uint8_t *buf, size_t size, uint32_t id, uint64_t *value)
{
	bool found = false;
	for (size_t at = 0; at < size;) {
		struct element e;
		if (!next(buf, &at, size, &e))
			return false;
		if (e.id == id) {
			if (found || !number(buf, e, value))
				return false;
			found = true;
		}
	}
	return found;
}

static bool block(struct vg_mux_geometry *g, const uint8_t *buf, struct element item,
		  const struct vg_index_cluster *cluster)
{
	struct element b = item;
	struct vg_index_block row = {0};
	if (item.id == 0xa0) {
		b.id = 0;
		for (size_t at = item.data; at < item.end;) {
			struct element e;
			if (!next(buf, &at, item.end, &e))
				return false;
			if (e.id == 0xa1) {
				if (b.id)
					return false;
				b = e;
			} else if (e.id == 0x9b) {
				if (row.has_duration || !number(buf, e, &row.duration_ticks))
					return false;
				row.has_duration = 1;
			} else if (e.id == 0x75a2) {
				uint64_t value;
				if (row.has_padding || !number(buf, e, &value))
					return false;
				if (buf[e.data] & 0x80 && e.end - e.data < 8)
					value |= UINT64_MAX << (8 * (e.end - e.data));
				memcpy(&row.padding_ns, &value, sizeof(value));
				row.has_padding = 1;
			}
		}
		if (!b.id)
			return false;
	}
	size_t p = b.data;
	uint64_t track;
	if (!vint(buf, &p, b.end, false, &track) || !track || track > UINT32_MAX || b.end - p <= 3 ||
	    (buf[p + 2] & 6) || b.end - p - 3 > UINT32_MAX)
		return false;
	int delta = buf[p] * 256 + buf[p + 1];
	if (delta >= 32768)
		delta -= 65536;
	if (cluster->tick > INT64_MAX || (delta > 0 && cluster->tick > (uint64_t)(INT64_MAX - delta)))
		return false;
	row.track = (uint32_t)track;
	row.cluster = cluster->ordinal;
	row.relative = item.start;
	row.block = cluster->data + b.start;
	row.data = cluster->data + b.data;
	row.payload = cluster->data + p + 3;
	row.length = (uint32_t)(b.end - p - 3);
	row.tick = (int64_t)cluster->tick + delta;
	row.invisible = (buf[p + 2] & 8) != 0;
	vg_index_geometry(g->index, &row);
	return true;
}

static bool master(struct vg_mux_geometry *g, uint32_t id, uint64_t ordinal, int64_t outer, int64_t data,
		   const uint8_t *buf, int size)
{
	if (!id && g->seal && !buf && !size && outer >= 0 && data > outer && ordinal &&
	    ordinal <= INT64_MAX - (uint64_t)data && !g->shift_delta) {
		g->shift_start = (uint64_t)outer;
		g->shift_end = (uint64_t)data;
		g->shift_delta = ordinal;
		return true;
	}
	if (!buf || size <= 0 || outer < 0 || data <= outer || data > INT64_MAX - size)
		return false;
	if (id == 0x1549a966) {
		uint64_t scale = 0;
		if (!field(buf, size, 0x2ad7b1, &scale) || !scale || (g->scale && g->scale != scale))
			return false;
		g->scale = scale;
		return true;
	}
	if (id == 0x1654ae6b)
		return tracks(g, buf, size);
	if (id != 0x1f43b675 || ordinal > UINT32_MAX || !g->track_count)
		return false;
	struct vg_index_cluster c = {(uint32_t)ordinal, (uint64_t)outer, (uint64_t)data, 0};
	if (!field(buf, size, 0xe7, &c.tick))
		return false;
	vg_index_cluster_start(g->index, &c);
	for (size_t at = 0; at < (size_t)size;) {
		struct element e;
		if (!next(buf, &at, size, &e) || ((e.id == 0xa0 || e.id == 0xa3) && !block(g, buf, e, &c)))
			return false;
	}
	return true;
}

void vg_observe_master(void *opaque, uint32_t id, uint64_t ordinal, int64_t outer, int64_t data, const uint8_t *bytes,
		       int size)
{
	struct vg_mux_geometry *g = opaque;
	if (g->failed)
		return;
	uint64_t start = os_gettime_ns();
	if (!master(g, id, ordinal, outer, data, bytes, size)) {
		g->failed = true;
		vg_index_invalid(g->index);
	}
	uint64_t elapsed = os_gettime_ns() - start;
	g->elapsed_ns += elapsed;
	if (elapsed > g->longest_ns)
		g->longest_ns = elapsed;
	++g->masters;
}
