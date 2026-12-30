/*
 * Copyright (c) 2023 Lain Bailey <lain@obsproject.com>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "platform.h"
#include "bmem.h"
#include "dstr.h"
#include "pipe.h"
#define VG_PIPE_INTERNAL
#include "vg-pipe-watch.h"

struct os_process_pipe {
	bool read_pipe;
	bool exclusive_mux;
	HANDLE handle;
	HANDLE handle_err;
	HANDLE process;
	struct vg_pipe_watch *watch;
};

/* One writer per pipe. Odd tickets denote a WriteFile in progress. Never
 * recycle a ticket while a selection can still refer to that operation. */
#define VG_INPUT_CLOSED (-2LL)
#define VG_ABANDONED (-1LL)
#define VG_WRITE_NS 11500000000ULL
#define VG_OPEN_NS 13000000000ULL
#define VG_TAIL_NS 14000000000ULL
#define VG_LIMIT_NS 17000000000ULL
#define VG_RETRY_NS 18000000000ULL

struct vg_pipe_watch {
	volatile LONG64 ticket;
	volatile LONG writer_returned;
	volatile LONG *receipt;
	const struct obs_output *owner;
	uint64_t closed_ns;
	uint64_t cut;
	long epoch;
	HANDLE armed;
	HANDLE thread;
	struct vg_pipe_watch *next;
};

/* Only registration, the first cut and unlink touch this list. No I/O,
 * thread joins, graph callbacks or waits while holding its lock. */
static SRWLOCK watch_lock = SRWLOCK_INIT;
static struct vg_pipe_watch *watches;
static volatile LONG uncertain_child;

bool vg_watch_uncertain(void)
{
	return InterlockedCompareExchange(&uncertain_child, 0, 0) != 0;
}

static void arm_watch(struct vg_pipe_watch *w, uint64_t cut)
{
	if (!w->cut) {
		w->cut = cut;
		SetEvent(w->armed);
	}
}

/* Lookup by output identity, never through the muxer's mutable pipe pointer.
 * The owner cannot be reused until after unlink and join. */
void vg_watch_stop(const struct obs_output *output)
{
	const uint64_t now = os_gettime_ns();
	AcquireSRWLockExclusive(&watch_lock);
	for (struct vg_pipe_watch *w = watches; w; w = w->next)
		if (w->owner == output)
			arm_watch(w, now);
	ReleaseSRWLockExclusive(&watch_lock);
}

void vg_watch_cut(long epoch, uint64_t cut)
{
	AcquireSRWLockExclusive(&watch_lock);
	for (struct vg_pipe_watch *w = watches; w; w = w->next) {
		if (epoch && w->epoch == epoch)
			arm_watch(w, cut);
	}
	ReleaseSRWLockExclusive(&watch_lock);
}

static bool wait_child_until(HANDLE process, uint64_t due)
{
	for (;;) {
		uint64_t now = os_gettime_ns();
		DWORD ms = now < due ? (DWORD)((due - now + 999999) / 1000000) : 0;
		DWORD result = WaitForSingleObject(process, ms);
		if (result != WAIT_TIMEOUT)
			return result == WAIT_OBJECT_0;
		if (!ms)
			return false;
	}
}

static DWORD WINAPI watch_child(void *arg)
{
	os_process_pipe_t *pp = arg;
	struct vg_pipe_watch *w = pp->watch;
	HANDLE events[] = {pp->process, w->armed};
	if (WaitForMultipleObjects(2, events, FALSE, INFINITE) != WAIT_OBJECT_0 + 1)
		return 0;

	const uint64_t cut = w->cut;
	/* Keep the graph's earlier write/EOF policy. Ordinary STOP must
	 * tolerate a recoverable 14 s suspension (late group verdict). */
	uint64_t due = cut + (w->epoch ? VG_WRITE_NS : VG_LIMIT_NS);
	while (!wait_child_until(pp->process, due)) {
		const LONG64 ticket = InterlockedCompareExchange64(&w->ticket, 0, 0);
		const uint64_t now = os_gettime_ns();
		if (w->epoch && ticket == VG_INPUT_CLOSED) {
			/* CloseHandle completed. Only process exit and the muxer's
			 * normal file checks can establish successful finalization. */
			const uint64_t start = w->closed_ns > cut ? w->closed_ns : cut;
			due = start + VG_TAIL_NS;
			if (due > cut + VG_LIMIT_NS)
				due = cut + VG_LIMIT_NS;
			if (now < due)
				continue;
		} else if (w->epoch && !(ticket & 1) && now < cut + VG_OPEN_NS) {
			due = now + 10000000ULL;
			continue;
		}

		/* Do not transfer a stale decision to the next write or to EOF. */
		if (InterlockedCompareExchange64(&w->ticket, VG_ABANDONED, ticket) != ticket) {
			due = now;
			continue;
		}
		/* A granted VGCT1 transaction must finish before the helper
		 * releases the file guards. No lock is held across its callback. */
		while (w->receipt && InterlockedCompareExchange(w->receipt, -1, 0) == 1) {
			if (WaitForSingleObject(pp->process, 10) == WAIT_OBJECT_0)
				return 0;
		}
		/* The process handle belongs to this pipe until our join. A
		 * successful request is not an acknowledgement of completion. */
		TerminateProcess(pp->process, ERROR_OPERATION_ABORTED);
		if (!wait_child_until(pp->process, cut + VG_RETRY_NS)) {
			TerminateProcess(pp->process, ERROR_OPERATION_ABORTED);
			if (WaitForSingleObject(pp->process, 1000) != WAIT_OBJECT_0) {
				InterlockedExchange(&uncertain_child, 1);
				/* The writer retains the handle until this thread returns.
				 * Cover selection just before entry to synchronous WriteFile. */
				if (ticket >= 0 && (ticket & 1)) {
					while (!InterlockedCompareExchange(&w->writer_returned, 0, 0)) {
						CancelIoEx(pp->handle, NULL);
						Sleep(1);
					}
				}
			}
		}
		return 0;
	}
	return 0;
}

/* Called before the pipe is exposed to its writer, on the same control
 * thread that commits the graph and later publishes its first cut. */
bool vg_watch_attach(os_process_pipe_t *pp, long epoch, const struct obs_output *output, volatile long *receipt)
{
	pp->exclusive_mux = true;
	struct vg_pipe_watch *w = bzalloc(sizeof(*w));
	pp->watch = w;
	w->epoch = epoch;
	w->owner = output;
	w->receipt = receipt;
	w->armed = CreateEventW(NULL, TRUE, FALSE, NULL);
	if (w->armed)
		w->thread = CreateThread(NULL, 0, watch_child, pp, 0, NULL);
	if (!w->thread) {
		if (w->armed)
			CloseHandle(w->armed);
		pp->watch = NULL;
		bfree(w);
		return false;
	}
	AcquireSRWLockExclusive(&watch_lock);
	w->next = watches;
	watches = w;
	ReleaseSRWLockExclusive(&watch_lock);
	return true;
}

static bool watch_abandoned(struct vg_pipe_watch *w)
{
	AcquireSRWLockExclusive(&watch_lock);
	struct vg_pipe_watch **link = &watches;
	while (*link != w)
		link = &(*link)->next;
	*link = w->next;
	ReleaseSRWLockExclusive(&watch_lock);

	/* Armed before unlink. The watcher owns the process deadline. */
	WaitForSingleObject(w->thread, INFINITE);
	const bool abandoned = w->ticket == VG_ABANDONED;
	CloseHandle(w->thread);
	CloseHandle(w->armed);
	bfree(w);
	return abandoned;
}


static bool create_pipe(HANDLE *input, HANDLE *output)
{
	SECURITY_ATTRIBUTES sa = {0};

	sa.nLength = sizeof(sa);
	sa.bInheritHandle = true;

	if (!CreatePipe(input, output, &sa, 0)) {
		return false;
	}

	return true;
}

static inline bool create_process(const char *cmd_line, HANDLE stdin_handle, HANDLE stdout_handle, HANDLE stderr_handle,
				  HANDLE *process)
{
	PROCESS_INFORMATION pi = {0};
	wchar_t *cmd_line_w = NULL;
	STARTUPINFOW si = {0};
	bool success = false;

	si.cb = sizeof(si);
	si.dwFlags = STARTF_USESTDHANDLES | STARTF_FORCEOFFFEEDBACK;
	si.hStdInput = stdin_handle;
	si.hStdOutput = stdout_handle;
	si.hStdError = stderr_handle;

	DWORD flags = 0;
#ifndef SHOW_SUBPROCESSES
	flags = CREATE_NO_WINDOW;
#endif

	os_utf8_to_wcs_ptr(cmd_line, 0, &cmd_line_w);
	if (cmd_line_w) {
		success = !!CreateProcessW(NULL, cmd_line_w, NULL, NULL, true, flags, NULL, NULL, &si, &pi);

		if (success) {
			*process = pi.hProcess;
			CloseHandle(pi.hThread);
		} else {
			// Not logging the full command line is intentional
			// as it may contain stream keys etc.
			blog(LOG_ERROR, "CreateProcessW failed: %lu", GetLastError());
		}

		bfree(cmd_line_w);
	}

	return success;
}

os_process_pipe_t *os_process_pipe_create(const char *cmd_line, const char *type)
{
	os_process_pipe_t *pp = NULL;
	bool read_pipe;
	HANDLE process;
	HANDLE output;
	HANDLE err_input, err_output;
	HANDLE input;
	bool success;

	if (!cmd_line || !type) {
		return NULL;
	}
	if (*type != 'r' && *type != 'w') {
		return NULL;
	}
	if (!create_pipe(&input, &output)) {
		return NULL;
	}

	if (!create_pipe(&err_input, &err_output)) {
		CloseHandle(output);
		CloseHandle(input);
		return NULL;
	}

	read_pipe = *type == 'r';

	success = !!SetHandleInformation(read_pipe ? input : output, HANDLE_FLAG_INHERIT, false);
	if (!success) {
		goto error;
	}

	success = !!SetHandleInformation(err_input, HANDLE_FLAG_INHERIT, false);
	if (!success) {
		goto error;
	}

	success = create_process(cmd_line, read_pipe ? NULL : input, read_pipe ? output : NULL, err_output, &process);
	if (!success) {
		goto error;
	}

	pp = bmalloc(sizeof(*pp));
	pp->exclusive_mux = false;
	pp->watch = NULL;

	pp->handle = read_pipe ? input : output;
	pp->read_pipe = read_pipe;
	pp->process = process;
	pp->handle_err = err_input;

	CloseHandle(read_pipe ? output : input);
	CloseHandle(err_output);
	return pp;

error:
	CloseHandle(err_output);
	CloseHandle(err_input);
	CloseHandle(output);
	CloseHandle(input);
	return NULL;
}

static inline void add_backslashes(struct dstr *str, size_t count)
{
	while (count--)
		dstr_cat_ch(str, '\\');
}

static struct dstr windows_command_line(const os_process_args_t *args)
{
	struct dstr cmd_line = {0};

	/* Convert list to command line as Windows does not have any API that
	 * allows us to just pass argc/argv. */
	char **argv = os_process_args_get_argv(args);

	/* Based on Python subprocess module implementation. */
	while (*argv) {
		size_t bs_count = 0;
		const char *arg = *argv;
		bool needs_quotes = strlen(arg) == 0 || strstr(arg, " ") != NULL || strstr(arg, "\t") != NULL;

		if (cmd_line.len)
			dstr_cat_ch(&cmd_line, ' ');
		if (needs_quotes)
			dstr_cat_ch(&cmd_line, '"');

		while (*arg) {
			if (*arg == '\\') {
				bs_count++;
			} else if (*arg == '"') {
				add_backslashes(&cmd_line, bs_count * 2);
				dstr_cat(&cmd_line, "\\\"");
				bs_count = 0;
			} else {
				if (bs_count) {
					add_backslashes(&cmd_line, bs_count);
					bs_count = 0;
				}
				dstr_cat_ch(&cmd_line, *arg);
			}

			arg++;
		}

		if (bs_count)
			add_backslashes(&cmd_line, bs_count);

		if (needs_quotes) {
			add_backslashes(&cmd_line, bs_count);
			dstr_cat_ch(&cmd_line, '"');
		}

		argv++;
	}

	return cmd_line;
}

size_t os_process_args_windows_command_line_size(const os_process_args_t *args)
{
	struct dstr cmd_line = windows_command_line(args);
	const size_t units = os_utf8_to_wcs(cmd_line.array, 0, NULL, 0);
	dstr_free(&cmd_line);
	return units ? units + 1 : 0;
}

os_process_pipe_t *os_process_pipe_create2(const os_process_args_t *args, const char *type)
{
	struct dstr cmd_line = windows_command_line(args);
	os_process_pipe_t *ret = os_process_pipe_create(cmd_line.array, type);

	dstr_free(&cmd_line);
	return ret;
}

bool os_process_pipe_close_input(os_process_pipe_t *pp)
{
	if (!pp || pp->read_pipe)
		return false;

	/* Failure can precede STOP. Arm before waiting for stderr or exit. */
	struct vg_pipe_watch *w = pp->watch;
	if (w)
		vg_watch_stop(w->owner);
	HANDLE input = pp->handle;
	pp->handle = NULL;
	if (!input)
		return true;
	if (!CloseHandle(input))
		return false;
	if (w) {
		w->closed_ns = os_gettime_ns();
		const LONG64 ticket = InterlockedCompareExchange64(&w->ticket, 0, 0);
		if (ticket >= 0)
			InterlockedCompareExchange64(&w->ticket, VG_INPUT_CLOSED, ticket);
	}
	return true;
}

int os_process_pipe_destroy(os_process_pipe_t *pp)
{
	int ret = 0;

	if (pp) {
		DWORD code;

		if (pp->exclusive_mux)
			os_process_pipe_close_input(pp);
		else if (pp->handle)
			CloseHandle(pp->handle);
		CloseHandle(pp->handle_err);

		/* Failed setup has no reader and may not even have a watcher. */
		if (pp->exclusive_mux && !pp->watch)
			TerminateProcess(pp->process, ERROR_OPERATION_ABORTED);
		const DWORD wait = pp->exclusive_mux ? (pp->watch ? 0 : 1000) : INFINITE;
		const bool abandoned = pp->watch && watch_abandoned(pp->watch);
		if (WaitForSingleObject(pp->process, wait) != WAIT_OBJECT_0) {
			if (pp->exclusive_mux)
				InterlockedExchange(&uncertain_child, 1);
			ret = -1;
		} else if (GetExitCodeProcess(pp->process, &code))
			ret = (int)code;
		else
			ret = -1;

		if (abandoned && !ret)
			ret = -1;
		CloseHandle(pp->process);
		bfree(pp);
	}

	return ret;
}

size_t os_process_pipe_read(os_process_pipe_t *pp, uint8_t *data, size_t len)
{
	DWORD bytes_read;
	bool success;

	if (!pp) {
		return 0;
	}
	if (!pp->read_pipe) {
		return 0;
	}

	success = !!ReadFile(pp->handle, data, (DWORD)len, &bytes_read, NULL);
	if (success && bytes_read) {
		return bytes_read;
	}

	return 0;
}

size_t os_process_pipe_read_err(os_process_pipe_t *pp, uint8_t *data, size_t len)
{
	DWORD bytes_read;
	bool success;

	if (!pp || !pp->handle_err) {
		return 0;
	}

	if (pp->watch) {
		/* This pipe has a sole reader. Never enter an empty synchronous
		 * read: an unconfirmed child can still own stderr after timeout.
		 * Drain bytes buffered before a confirmed exit, including VGCT1. */
		bool done = false;
		for (;;) {
			DWORD ready = 0;
			if (!PeekNamedPipe(pp->handle_err, NULL, 0, NULL, &ready, NULL))
				return 0;
			if (ready) {
				if (len > ready)
					len = ready;
				break;
			}
			if (done)
				return 0;
			done = WaitForSingleObject(pp->watch->thread, 20) != WAIT_TIMEOUT;
		}
	}
	success = !!ReadFile(pp->handle_err, data, (DWORD)len, &bytes_read, NULL);
	if (success && bytes_read) {
		return bytes_read;
	} else
		bytes_read = GetLastError();

	return 0;
}

size_t os_process_pipe_write(os_process_pipe_t *pp, const uint8_t *data, size_t len)
{
	DWORD bytes_written;
	bool success;

	if (!pp) {
		return 0;
	}
	if (pp->read_pipe) {
		return 0;
	}

	struct vg_pipe_watch *w = pp->watch;
	LONG64 ticket = 0;
	if (w) {
		ticket = InterlockedCompareExchange64(&w->ticket, 0, 0);
		if (ticket < 0 || (ticket & 1) ||
		    InterlockedCompareExchange64(&w->ticket, ticket + 1, ticket) != ticket)
			return 0;
	}
	success = !!WriteFile(pp->handle, data, (DWORD)len, &bytes_written, NULL);
	if (w && InterlockedCompareExchange64(&w->ticket, ticket + 2, ticket + 1) != ticket + 1) {
		InterlockedExchange(&w->writer_returned, 1);
		WaitForSingleObject(w->thread, INFINITE);
		return 0;
	}
	if (success && bytes_written) {
		return bytes_written;
	}

	return 0;
}
