#pragma once

#include <stdint.h>
#ifdef _MSC_VER
#include <intrin.h>
#endif

/* A single graphics writer publishes one completed step. Readers must not
 * combine fields from successive steps. Zero-initialized with the OBS core. */
struct obs_render_counts {
	uint32_t total;
	uint32_t lagged;
};

struct obs_render_snapshot {
#ifdef _MSC_VER
	__declspec(align(8)) volatile __int64 bits;
#else
	uint64_t bits __attribute__((aligned(8)));
#endif
};

static inline struct obs_render_counts obs_render_load(struct obs_render_snapshot *snapshot)
{
#ifdef _MSC_VER
	const uint64_t bits = (uint64_t)_InterlockedCompareExchange64(&snapshot->bits, 0, 0);
#else
	const uint64_t bits = __atomic_load_n(&snapshot->bits, __ATOMIC_ACQUIRE);
#endif
	const struct obs_render_counts counts = {(uint32_t)bits, (uint32_t)(bits >> 32)};
	return counts;
}

static inline void obs_render_store(struct obs_render_snapshot *snapshot, struct obs_render_counts counts)
{
	const uint64_t bits = ((uint64_t)counts.lagged << 32) | counts.total;
#ifdef _MSC_VER
	_InterlockedExchange64(&snapshot->bits, (__int64)bits);
#else
	__atomic_store_n(&snapshot->bits, bits, __ATOMIC_RELEASE);
#endif
}
