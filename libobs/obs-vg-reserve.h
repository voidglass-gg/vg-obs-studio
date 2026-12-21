/* Private experiment. Never manufacture timestamps or extend the configured
 * buffering limit. One common credit, before the graph is rendered. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

static inline bool vg_reserve_eligible(bool enabled, bool fixed, size_t total_ticks, size_t max_ticks,
				       size_t wait_ticks, size_t channels, size_t rate, uint64_t start_ns,
				       uint64_t source_ns, size_t left_bytes, size_t right_bytes, bool process,
				       bool routed, bool sealed, bool advanced, bool pending)
{
	return enabled && !fixed && !total_ticks && max_ticks && !wait_ticks && channels == 2 && rate == 48000 &&
	       process && routed && !sealed && !advanced && !pending && start_ns && source_ns == start_ns &&
	       left_bytes && left_bytes < 1024 * sizeof(float) && left_bytes == right_bytes &&
	       left_bytes % sizeof(float) == 0;
}

/* Owned by the audio callback between open and join. */
struct vg_reserve_core {
	bool enabled, observe;
	uint64_t checks, held_ns, held_at_ns, next_start_ns, next_at_ns, published_ns;
	uint64_t published, last_end_ns, discontinuities;
};
