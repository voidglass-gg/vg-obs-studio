#pragma once

#include "native-index.h"
#include <stdbool.h>

struct vg_mux_geometry {
	struct vg_index *index;
	uint64_t scale;
	struct vg_index_track tracks[16];
	size_t track_count;
	uint64_t elapsed_ns, longest_ns, masters;
	bool failed, seal;
	uint64_t shift_start, shift_end, shift_delta;
};

/* Called on the serializer thread, before FFmpeg releases/reuses the view. */
void vg_observe_master(void *opaque, uint32_t id, uint64_t ordinal, int64_t outer, int64_t data, const uint8_t *bytes,
		       int size);
