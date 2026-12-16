/* Private Windows diagnostics for the Recorder drain experiment. Opt in with
 * an existing, empty VOIDGLASS_DRAIN_TRACE directory outside the package.
 * One bounded mapping per process and translation unit. Never wrap. A reader
 * must reject a missing stream, overflow or incomplete record after exit. */
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

struct vgdx_row {
	int64_t tick;
	char event[16];
	uint64_t arg[9];
};

static INIT_ONCE vgdx_once = INIT_ONCE_STATIC_INIT;
static struct vgdx_row *vgdx_rows;
static volatile LONG vgdx_written;
static void vgdx_close(void)
{
	if (vgdx_rows)
		UnmapViewOfFile(vgdx_rows);
}

static BOOL CALLBACK vgdx_init(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
	(void)once;
	(void)param;
	(void)ctx;
	wchar_t dir[MAX_PATH], path[MAX_PATH];
	DWORD n = GetEnvironmentVariableW(L"VOIDGLASS_DRAIN_TRACE", dir, MAX_PATH);
	if (!n || n >= MAX_PATH || swprintf_s(path, MAX_PATH, L"%ls\\%lu-%ls.dx", dir,
					    GetCurrentProcessId(), VGDX_STREAM) < 0)
		return TRUE;
	HANDLE file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL,
				  CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
	if (file == INVALID_HANDLE_VALUE)
		return TRUE;
	HANDLE map = CreateFileMappingW(file, NULL, PAGE_READWRITE, 0,
					(DWORD)((VGDX_CAPACITY + 1) * sizeof(struct vgdx_row)), NULL);
	CloseHandle(file);
	if (!map)
		return TRUE;
	vgdx_rows = (struct vgdx_row *)MapViewOfFile(map, FILE_MAP_WRITE, 0, 0, 0);
	CloseHandle(map);
	if (vgdx_rows) {
		LARGE_INTEGER freq;
		QueryPerformanceFrequency(&freq);
		vgdx_rows[0].tick = freq.QuadPart;
		vgdx_rows[0].arg[1] = sizeof(struct vgdx_row);
		vgdx_rows[0].arg[2] = VGDX_CAPACITY;
		atexit(vgdx_close);
	}
	return TRUE;
}

static inline bool vgdx_on(void)
{
	const DWORD err = GetLastError();
	InitOnceExecuteOnce(&vgdx_once, vgdx_init, NULL, NULL);
	SetLastError(err);
	return vgdx_rows != NULL;
}

/* Compare one stereo rank across admission, mixing and AAC input without
 * persisting PCM. A match on silence alone is never evidence of a rank. */
static inline uint64_t vgdx_sample(const void *l, const void *r, size_t count)
{
	if (!l || !r || !count)
		return 0;
	uint64_t h = 14695981039346656037ULL;
	for (size_t c = 0; c < 2; ++c) {
		const uint8_t *p = (const uint8_t *)(c ? r : l) + (count - 1) * sizeof(float);
		for (size_t k = 0; k < sizeof(float); ++k)
			h = (h ^ p[k]) * 1099511628211ULL;
	}
	return h;
}

static inline void vgdx_record(const char *event, uint64_t key, uint64_t a, uint64_t b, uint64_t c,
			       uint64_t d, uint64_t e, uint64_t f, uint64_t g, uint64_t h)
{
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	LONG slot = InterlockedIncrement(&vgdx_written);
	if (slot > VGDX_CAPACITY) {
		InterlockedExchange64((volatile LONG64 *)&vgdx_rows[0].arg[3], 1);
		return;
	}
	struct vgdx_row *row = &vgdx_rows[slot];
	row->tick = now.QuadPart;
	if (event)
		memcpy(row->event, event, strnlen(event, sizeof(row->event) - 1));
	row->arg[0] = key;
	row->arg[1] = a;
	row->arg[2] = b;
	row->arg[3] = c;
	row->arg[4] = d;
	row->arg[5] = e;
	row->arg[6] = f;
	row->arg[7] = g;
	row->arg[8] = h;
	InterlockedIncrement64((volatile LONG64 *)&vgdx_rows[0].arg[0]);
}
#define VGDX(tag, key, a, b, c, d, e, f, g, h) \
	do { if (vgdx_on()) vgdx_record(tag, (uintptr_t)(key), (uint64_t)(a), (uint64_t)(b), (uint64_t)(c), \
			(uint64_t)(d), (uint64_t)(e), (uint64_t)(f), (uint64_t)(g), (uint64_t)(h)); } while (0)
#else
#define VGDX(...) ((void)0)
#endif
