#include "obs-temporal-history.h"
#include "obs-video-resume.h"
#include <stdio.h>
#include <stdlib.h>
#include <inttypes.h>
#ifdef _WIN32
#include <windows.h>
#endif

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

int main(void)
{
	const uint64_t grid = obs_divided_raw_gate_period(false, 33333333, 2);
	CHECK(grid == 66666666);
	/* Two independent IPC recordings failed at these exact half-grid
	 * targets. The native equality predicate cannot see either timestamp. */
	const uint64_t first_inputs[] = {19909678020617, 20203173564518};
	const uint64_t planned[] = {19912778020586, 20206273564487};
	for (size_t i = 0; i < sizeof(planned) / sizeof(*planned); ++i) {
		uint64_t t = planned[i];
		CHECK((t - first_inputs[i]) % grid == 33333333);
		CHECK(obs_select_resume_gate(false, 1, first_inputs[i], grid, &t));
		CHECK(t == planned[i] + 33333333 && (t - first_inputs[i]) % grid == 0);
		uint64_t aligned = t;
		CHECK(obs_select_resume_gate(false, 1, first_inputs[i], grid, &t) && t == aligned);
		t = planned[i];
		CHECK(obs_select_resume_gate(true, 1, first_inputs[i], grid, &t) && t == planned[i]);
		CHECK(obs_select_resume_gate(false, 2, first_inputs[i], grid, &t) && t == planned[i]);
		CHECK(obs_select_resume_gate(false, 1, 0, grid, &t) && t == planned[i]);
		CHECK(obs_select_resume_gate(false, 1, first_inputs[i], obs_divided_raw_gate_period(true, 33333333, 2), &t)
		      && t == planned[i]);
		CHECK(obs_select_resume_gate(false, 1, first_inputs[i], obs_divided_raw_gate_period(false, 33333333, 1), &t)
		      && t == planned[i]);
	}
	uint64_t overflow = UINT64_MAX - 1;
	CHECK(!obs_select_resume_gate(false, 1, UINT64_MAX - 2, 4, &overflow) && overflow == UINT64_MAX - 1);
	CHECK(!obs_select_resume_gate(false, 1, UINT64_MAX, 4, &overflow) && overflow == UINT64_MAX - 1);
	CHECK(obs_divided_raw_gate_period(false, UINT64_MAX, 2) == 0);
	struct obs_temporal_history shared = {.awaiting_input = true};
	struct obs_temporal_history other = {.awaiting_input = true};
	struct vg_temporal_control rows[OBS_TEMPORAL_CAPACITY + 1];
	uint64_t first = 0, second = 0, third = 0;
	obs_temporal_input(&shared, 100, 0, 0);
	obs_temporal_input(&shared, 10000000, 0, 0); /* An arbitrary gap proves nothing. */
	CHECK(shared.sequence == 1);
	obs_temporal_input(&shared, 20100000, 25000000, 0);
	CHECK(obs_temporal_copy(&shared, &first, rows, 2) == 2);
	CHECK(rows[0].kind == VG_CONTROL_BEGIN && rows[0].native_ns == 100);
	CHECK(rows[1].kind == VG_CONTROL_PAUSE && rows[1].pause_ns == 25000000 && rows[1].native_ns == 20100000);
	obs_temporal_input(&shared, 26100000, 25000000, 0);
	CHECK(shared.sequence == 2);
	obs_temporal_input(&shared, 31000000, 25000000, 32100000);
	CHECK(obs_temporal_copy(&shared, &first, rows, 1) == 1);
	CHECK(rows[0].kind == VG_CONTROL_RESUME && rows[0].pause_ns == 25000000 && rows[0].resume_ns == 32100000);
	CHECK(obs_temporal_copy(&shared, &second, rows, 3) == 3 && second == first);
	CHECK(rows[1].pause_ns == rows[2].pause_ns && rows[1].resume_ns == 0);
	obs_temporal_input(&other, 100, 0, 0);
	obs_temporal_input(&other, 10010000, 10100000, 0);
	obs_temporal_input(&other, 31000000, 10100000, 31110000);
	CHECK(obs_temporal_copy(&other, &third, rows, 3) == 3);
	CHECK(rows[1].pause_ns == 10100000 && rows[2].resume_ns == 31110000);

	obs_temporal_input(&shared, 100, 0, 0);
	obs_temporal_input(&shared, 0, 0, 0);
	obs_temporal_input(&shared, 0, 0, 0);
	CHECK(obs_temporal_copy(&shared, &first, rows, 4) == 2);
	CHECK(rows[0].kind == VG_CONTROL_BREAK && rows[1].kind == VG_CONTROL_UNAVAILABLE);
	for (unsigned i = 0; i < OBS_TEMPORAL_CAPACITY; ++i)
		obs_temporal_push(&shared, VG_CONTROL_BREAK, 100 + i, 0, 0);
	CHECK(obs_temporal_copy(&shared, &first, rows, OBS_TEMPORAL_CAPACITY + 1) == OBS_TEMPORAL_CAPACITY);
	CHECK(rows[0].kind == VG_CONTROL_BREAK);
	CHECK(obs_temporal_copy(&shared, &second, rows, OBS_TEMPORAL_CAPACITY + 1) == OBS_TEMPORAL_CAPACITY + 1);
	CHECK(rows[0].kind == VG_CONTROL_LOST && rows[0].seq == 5 && first == second);
	printf("record_bytes=%zu history_bytes=%zu capacity=%d\n", sizeof(*rows), sizeof(shared), OBS_TEMPORAL_CAPACITY);
#ifdef _WIN32
	LARGE_INTEGER hz, before, after;
	const unsigned iterations = 1000000;
	QueryPerformanceFrequency(&hz);
	QueryPerformanceCounter(&before);
	for (unsigned i = 0; i < iterations; ++i) {
		obs_temporal_input(&shared, before.QuadPart + i, 0, 0);
	}
	QueryPerformanceCounter(&after);
	printf("input_no_transition_ns=%.2f marker=%" PRIu64 "\n",
	       (double)(after.QuadPart - before.QuadPart) * 1e9 / hz.QuadPart / iterations, shared.last_input_ns);
	uint64_t copied = 0;
	QueryPerformanceCounter(&before);
	for (unsigned i = 0; i < iterations; ++i) {
		obs_temporal_push(&shared, VG_CONTROL_BREAK, before.QuadPart + i, 0, 0);
		if (obs_temporal_copy(&shared, &first, rows, 1))
			copied ^= rows[0].native_ns;
	}
	QueryPerformanceCounter(&after);
	printf("transition_and_copy_ns=%.2f checksum=%" PRIu64 "\n",
	       (double)(after.QuadPart - before.QuadPart) * 1e9 / hz.QuadPart / iterations, copied);
#endif
	return 0;
}
