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

static inline void obs_mux_proof_hex(const uint8_t *bytes, size_t count, char *hex)
{
	static const char digits[] = "0123456789abcdef";
	for (size_t i = 0; i < count; i++) {
		hex[i * 2] = digits[bytes[i] >> 4];
		hex[i * 2 + 1] = digits[bytes[i] & 15];
	}
	hex[count * 2] = '\0';
}
