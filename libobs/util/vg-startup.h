#pragma once

/* Private opt-in spans. One process clock shared with Recorder FileLog.
 * The host joins these by instance, session interval and thread. Do not
 * install callbacks or hold references to OBS objects for tracing. */
#include <stdint.h>
#include <stdbool.h>
#ifdef _WIN32
#include <windows.h>
#include "base.h"

static inline int64_t vg_startup_begin(void)
{
	wchar_t flag[2];
	LARGE_INTEGER qpc;
	return GetEnvironmentVariableW(L"VOIDGLASS_TRACE_STARTUP", flag, 2) == 1 && flag[0] == L'1' &&
		       QueryPerformanceCounter(&qpc)
		       ? qpc.QuadPart
		       : 0;
}

static inline void vg_startup_end(const char *phase, int64_t begin, bool ok)
{
	static volatile LONG count;
	LARGE_INTEGER qpc;
	if (begin && QueryPerformanceCounter(&qpc) && InterlockedIncrement(&count) <= 64)
		blog(LOG_INFO, "[VGStartup] span phase=%s begin=%lld end=%lld tid=%lu ok=%d", phase, (long long)begin,
		     (long long)qpc.QuadPart, GetCurrentThreadId(), (int)ok);
}
#else
static inline int64_t vg_startup_begin(void)
{
	return 0;
}
static inline void vg_startup_end(const char *phase, int64_t begin, bool ok)
{
	(void)phase;
	(void)begin;
	(void)ok;
}
#endif
