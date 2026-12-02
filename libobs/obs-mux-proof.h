#pragma once

#include <stddef.h>
#include <stdint.h>

/* Experimental values shared by the Windows Recorder and its paired mux helper. */
enum obs_mux_proof_status {
	OBS_PROOF_PRESENT = 0,
	OBS_PROOF_UNOBSERVED = 1,
	OBS_PROOF_AMBIGUOUS = 2,
	OBS_PROOF_NEGATIVE_SAMPLE = 3,
	OBS_PROOF_NO_RETAINED_BLOCK = 4,
	OBS_PROOF_PCM_TIMEBASE = 5,
};

/* The span clock can contribute two endpoints per observation, plus zero
 * when priming precedes the retained PCM sample axis. */
#define OBS_PCM_RETAINED_BLOCKS 32
#define OBS_PCM_MAX_FRAGMENTS (2 * OBS_PCM_RETAINED_BLOCKS + 2)
#define OBS_PCM_MAX_IN_FLIGHT 64

/* A whole-unit absence when a packet snapshot cannot be retained. */
#define OBS_PCM_STORAGE_LIMIT 6

struct obs_pcm_fragment {
	uint32_t offset;
	uint32_t count;
	uint32_t raw_offset;
	uint32_t raw_frames;
	uint32_t retained_offset;
	uint32_t retained_frames;
	uint32_t status;
	uint64_t block;
	uint64_t raw_ns;
	uint64_t native_ns;
	uint64_t pause_ns;
	uint64_t resume_ns;
};

struct obs_pcm_provenance {
	int64_t first;
	uint32_t samples;
	uint32_t rate;
	int32_t timebase_num;
	int32_t timebase_den;
	uint32_t count;
	const struct obs_pcm_fragment *fragments;
};

static inline void obs_mux_proof_hex(const uint8_t *bytes, size_t count, char *hex)
{
	static const char digits[] = "0123456789abcdef";
	for (size_t i = 0; i < count; i++) {
		hex[i * 2] = digits[bytes[i] >> 4];
		hex[i * 2 + 1] = digits[bytes[i] & 15];
	}
	hex[count * 2] = '\0';
}
