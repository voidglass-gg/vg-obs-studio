#pragma once

#include "mux-proof.h"

/* Association V2 carries this PCM record in network byte order. The length
 * counts the record only. Neither the record nor its length enters the media. */
#define VG_PCM_HEADER_SIZE 32u
#define VG_PCM_FRAGMENT_SIZE 68u
#define VG_PCM_MAX_SIZE (VG_PCM_HEADER_SIZE + OBS_PCM_MAX_FRAGMENTS * VG_PCM_FRAGMENT_SIZE)

static inline bool vg_valid_pcm(const uint8_t *pcm, size_t size, const struct vg_mux_proof *identity,
				uint32_t expected_rate, uint32_t expected_samples)
{
	if (size < VG_PCM_HEADER_SIZE || size > VG_PCM_MAX_SIZE)
		return false;

	const int64_t first = (int64_t)AV_RB64(pcm);
	const uint32_t samples = AV_RB32(pcm + 8);
	const uint32_t rate = AV_RB32(pcm + 12);
	const bool sample_axis = AV_RB32(pcm + 16) == 1 && AV_RB32(pcm + 20) == rate &&
				 first <= INT64_MAX - (int64_t)samples;
	const uint32_t count = AV_RB32(pcm + 24);
	const uint32_t storage_status = AV_RB32(pcm + 28);
	if (!samples || samples != expected_samples || !rate || rate != expected_rate || !count ||
	    count > OBS_PCM_MAX_FRAGMENTS || size != VG_PCM_HEADER_SIZE + count * VG_PCM_FRAGMENT_SIZE ||
	    (storage_status != 0 && (storage_status != OBS_PCM_STORAGE_LIMIT || count != 1)))
		return false;

	uint32_t cursor = 0;
	for (uint32_t i = 0; i < count; ++i) {
		const uint8_t *f = pcm + VG_PCM_HEADER_SIZE + i * VG_PCM_FRAGMENT_SIZE;
		const uint32_t length = AV_RB32(f + 4);
		const uint32_t status = AV_RB32(f + 24);
		if (!length || AV_RB32(f) != cursor || length > samples - cursor ||
		    status > OBS_PCM_STORAGE_LIMIT || (status == OBS_PCM_STORAGE_LIMIT) != (storage_status != 0))
			return false;

		if (status == OBS_PROOF_PRESENT) {
			const uint32_t raw_offset = AV_RB32(f + 8);
			const uint32_t raw_frames = AV_RB32(f + 12);
			const uint32_t retained_offset = AV_RB32(f + 16);
			const uint32_t retained_frames = AV_RB32(f + 20);
			const uint64_t raw_ns = AV_RB64(f + 36);
			const uint64_t native_ns = AV_RB64(f + 44);
			const uint64_t pause_ns = AV_RB64(f + 52);
			const uint64_t resume_ns = AV_RB64(f + 60);
			if (!sample_axis || first + cursor < 0 || !AV_RB64(f + 28) || !raw_ns ||
			    retained_offset > raw_frames || retained_frames > raw_frames - retained_offset ||
			    raw_offset < retained_offset || raw_offset - retained_offset >= retained_frames ||
			    length > retained_frames - (raw_offset - retained_offset) ||
			    (resume_ns && (!pause_ns || pause_ns > resume_ns)))
				return false;

			/* Use the same two integer conversions as the retained sample clock. */
			const uint64_t delta = (uint64_t)retained_offset * 1000000000 / rate +
					       (uint64_t)(raw_offset - retained_offset) * 1000000000 / rate;
			if (raw_ns > UINT64_MAX - delta || native_ns != raw_ns + delta)
				return false;
			if (!cursor && identity->bytes[50] == OBS_PROOF_PRESENT) {
				const uint64_t head = AV_RB64(identity->bytes + 40);
				if ((head > native_ns ? head - native_ns : native_ns - head) > 1)
					return false;
			}
		} else {
			const uint8_t zero[40] = {0};
			if (AV_RB64(f + 8) || AV_RB64(f + 16) || memcmp(f + 28, zero, sizeof(zero)))
				return false;
			if (!storage_status &&
			    ((status == OBS_PROOF_PCM_TIMEBASE) == sample_axis ||
			     (sample_axis && ((first + cursor < 0) != (status == OBS_PROOF_NEGATIVE_SAMPLE))) ||
			     (status == OBS_PROOF_NEGATIVE_SAMPLE && first + cursor + length > 0) ||
			     (status == OBS_PROOF_PCM_TIMEBASE && count != 1)))
				return false;
		}
		cursor += length;
	}
	return cursor == samples;
}
