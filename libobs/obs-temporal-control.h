#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Paired Windows components use the same local pipe ABI as ffm_packet_info. */
enum vg_temporal_kind {
	VG_CONTROL_BEGIN = 1, VG_CONTROL_END, VG_CONTROL_BREAK, VG_CONTROL_UNAVAILABLE,
	VG_CONTROL_PAUSE, VG_CONTROL_RESUME, VG_CONTROL_LOST,
};

struct vg_temporal_control {
	uint32_t track, kind;
	uint64_t seq, native_ns, pause_ns, resume_ns;
};

#define OBS_TEMPORAL_CAPACITY 16
