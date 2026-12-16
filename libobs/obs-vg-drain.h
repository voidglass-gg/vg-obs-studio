/* Private Recorder experiment, shared only inside libobs. */
#pragma once

#include <stdint.h>
#include <stdbool.h>

#define VG_DRAIN_NS 21333333ULL

enum vg_phase { VG_IDLE, VG_OPEN, VG_CLOSING, VG_ARMED, VG_RENDER, VG_DONE };

struct vg_drain {
	/* Commands serialize on the control lock. Publish the immutable cut
	 * before CLOSING, and the result before DONE. No producer rendezvous. */
	volatile long epoch, phase;
	uint64_t cut;
	bool failed;
	/* The rest belongs to the audio thread, including during STOP. */
	long observed;
	uint64_t next, next_end;
	bool rendering;
	uint32_t frames;
};

/* QPC nanoseconds. The cutoff is exclusive. A sample whose timestamp is
 * exactly the cutoff belongs to neither the file nor the next graph. */
static inline uint32_t vg_before_cut(uint64_t start, uint64_t cut)
{
	if (cut <= start)
		return 0;
	if (cut - start >= VG_DRAIN_NS)
		return 1024;
	return (uint32_t)(((cut - start) * 48000 + 999999999) / 1000000000);
}

/* Remainder of the original 48 kHz clock at the start of this block. */
static inline uint32_t vg_grid_prefix(uint64_t origin, uint64_t start, uint64_t cut)
{
	uint32_t n = vg_before_cut(start, cut);
	if (n && start >= origin) {
		const uint64_t rank = ((start - origin) / 1000000000) * 48000 +
				      ((start - origin) % 1000000000 * 48000 + 999999999) / 1000000000;
		const uint64_t phase = rank % 48000 * 1000000000 % 48000;
		if (start + ((n - 1ULL) * 1000000000 + phase) / 48000 >= cut)
			--n;
	}
	return n;
}
