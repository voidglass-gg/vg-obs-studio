#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <libavutil/intreadwrite.h>
#include <obs-mux-proof.h>

/* The pipe and BlockAdditional use the same fixed-width network byte order.
 * The helper verifies the AVStream mapping before passing this to libavformat. */
#define VG_PROOF_SIZE 68
struct vg_mux_proof {
	uint8_t bytes[VG_PROOF_SIZE];
};

static inline bool vg_valid_proof(const struct vg_mux_proof *proof, uint32_t track, bool video)
{
	const uint8_t *p = proof->bytes;
	const uint8_t zero_uuid[16] = {0};
	return memcmp(p, "VGQ1", 4) == 0 && memcmp(p + 4, zero_uuid, 16) != 0 &&
	       AV_RB32(p + 20) != 0 && AV_RB32(p + 24) != 0 && AV_RB32(p + 28) == track &&
	       AV_RB64(p + 32) != 0 && (AV_RB64(p + 40) != 0) == (p[50] == OBS_PROOF_PRESENT) &&
	       p[48] == (video ? 1 : 2) && p[49] == 1 &&
	       p[50] <= (video ? OBS_PROOF_AMBIGUOUS : OBS_PROOF_PCM_TIMEBASE) && !p[51] &&
	       memcmp(p + 52, zero_uuid, 16) != 0;
}
