/* Build as a standalone test, linked with obs.lib. Only the test translation
 * unit substitutes the termination request. The pipes and waits are real. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>

static int refusals;
static BOOL WINAPI deny_termination(HANDLE process, UINT code)
{
	(void)process;
	(void)code;
	++refusals;
	SetLastError(ERROR_ACCESS_DENIED);
	return FALSE;
}

#define TerminateProcess deny_termination
#include "../../libobs/util/pipe-windows.c"
#undef TerminateProcess

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return 1; } } while (0)

static int child(const char *mode)
{
	uint8_t bytes[1024];
	DWORD n;
	if (strcmp(mode, "blocked") != 0) {
		while (ReadFile(GetStdHandle(STD_INPUT_HANDLE), bytes, sizeof(bytes), &n, NULL)) {}
		if (GetLastError() != ERROR_BROKEN_PIPE) return 2;
	}
	if (!strcmp(mode, "late")) Sleep(14000);
	if (!strcmp(mode, "blocked") || !strcmp(mode, "silent")) Sleep(60000);
	return 0;
}

static int cycle(const char *exe, const char *mode)
{
	const bool blocked = !strcmp(mode, "blocked");
	const bool deny = blocked || !strcmp(mode, "silent");
	int identity;
	const struct obs_output *owner = (const struct obs_output *)&identity;
	os_process_args_t *args = os_process_args_create(exe);
	os_process_args_add_arg(args, mode);
	os_process_pipe_t *pipe = os_process_pipe_create2(args, "w");
	os_process_args_destroy(args);
	CHECK(pipe && vg_watch_attach(pipe, 0, owner, NULL));

	HANDLE exact;
	CHECK(DuplicateHandle(GetCurrentProcess(), pipe->process, GetCurrentProcess(), &exact, 0, FALSE,
	                      DUPLICATE_SAME_ACCESS));
	const ULONGLONG start = GetTickCount64();
	if (blocked) {
		vg_watch_stop(owner);
		uint8_t data[65536] = {0};
		CHECK(os_process_pipe_write(pipe, data, sizeof(data)) == 0);
	}
	/* With no STOP, EOF alone must arm supervision. */
	CHECK(os_process_pipe_close_input(pipe));
	uint8_t byte;
	CHECK(os_process_pipe_read_err(pipe, &byte, 1) == 0);
	int result = os_process_pipe_destroy(pipe);
	ULONGLONG duration = GetTickCount64() - start;
	CHECK(duration < 25000 && !watches);
	if (deny) {
		CHECK(result != 0 && refusals == 2 && vg_watch_uncertain());
		CHECK(WaitForSingleObject(exact, 0) == WAIT_TIMEOUT);
		CHECK(TerminateProcess(exact, 99) && WaitForSingleObject(exact, 3000) == WAIT_OBJECT_0);
	} else {
		CHECK(result == 0 && !refusals && !vg_watch_uncertain());
		CHECK(WaitForSingleObject(exact, 0) == WAIT_OBJECT_0);
		if (!strcmp(mode, "late")) CHECK(duration >= 14000);
	}
	CHECK(CloseHandle(exact));
	printf("%s %llu ms result=%d refused=%d\n", mode, duration, result, refusals);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc == 2) return child(argv[1]);
	CHECK(argc == 1 || (argc == 3 && !strcmp(argv[1], "--deny")));
	CHECK(cycle(argv[0], "warmup") == 0);
	DWORD before, after;
	CHECK(GetProcessHandleCount(GetCurrentProcess(), &before));
	if (argc == 3) {
		CHECK(cycle(argv[0], argv[2]) == 0);
	} else {
		for (int i = 0; i < 16; ++i) CHECK(cycle(argv[0], "normal") == 0);
		CHECK(cycle(argv[0], "late") == 0);
	}
	CHECK(GetProcessHandleCount(GetCurrentProcess(), &after));
	printf("handles before=%lu after=%lu\n", before, after);
	CHECK(before == after);
	return 0;
}
