#pragma once

#include <util/windows/window-helpers.h>
#include <util/windows/WinHandle.hpp>
#include <cstdint>
#include <string>

// One instance per Recorder source. Only the acquisition thread can replace
// the handle. Readers consult it under window_mutex while the hook is live.
class ProcessLoopback {
public:
	const std::string executable;
	const std::string window_class;
	const std::string title;

	ProcessLoopback(const std::string &exe, const std::string &cls, const std::string &name)
		: executable(exe), window_class(cls), title(name)
	{
	}
	ProcessLoopback(const ProcessLoopback &) = delete;
	ProcessLoopback &operator=(const ProcessLoopback &) = delete;

	DWORD Pid() const { return pid; }
	uint64_t Creation() const { return created; }
	bool Alive() const { return owner.Valid() && WaitForSingleObject(owner, 0) == WAIT_TIMEOUT; }

	bool Exited() const
	{
		FILETIME birth{}, exit{}, kernel{}, user{};
		return owner.Valid() && WaitForSingleObject(owner, 0) == WAIT_OBJECT_0 && GetProcessId(owner) == pid &&
		       GetProcessTimes(owner, &birth, &exit, &kernel, &user) && Ticks(birth) == created && Ticks(exit);
	}

	bool Acquire()
	{
		// A lost client can be reopened on the SAME live process even
		// while it has no window. Never follow a recycled HWND or PID.
		if (owner.Valid()) {
			const auto wait = WaitForSingleObject(owner, 0);
			if (wait == WAIT_TIMEOUT)
				return true;
			FILETIME birth{}, exit{}, kernel{}, user{};
			if (wait != WAIT_OBJECT_0 || !GetProcessTimes(owner, &birth, &exit, &kernel, &user) ||
			    !Ticks(exit))
				return false;
			retired_at = Ticks(exit);
			owner = nullptr;
		}

		FILETIME discovery{};
		GetSystemTimePreciseAsFileTime(&discovery);
		Search search{this};
		if (!EnumWindows(Consider, reinterpret_cast<LPARAM>(&search)) || !search.pid)
			return false;

		WinHandle candidate = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, search.pid);
		FILETIME birth{}, exit{}, kernel{}, user{};
		if (!candidate.Valid() || GetProcessId(candidate) != search.pid ||
		    !GetProcessTimes(candidate, &birth, &exit, &kernel, &user) ||
		    Ticks(birth) <= retired_at || Ticks(birth) > Ticks(discovery))
			return false;

		wchar_t path[32768];
		DWORD size = _countof(path);
		if (!QueryFullProcessImageNameW(candidate, 0, path, &size) ||
		    (!image.empty() && _wcsicmp(image.c_str(), path) != 0))
			return false;

		// Recheck both the selector and the HWND owner with the process
		// object pinned. A disappearing/ambiguous window fails discovery.
		DWORD check = 0;
		if (!Matches(search.window) || !GetWindowThreadProcessId(search.window, &check) || check != search.pid ||
		    WaitForSingleObject(candidate, 0) != WAIT_TIMEOUT)
			return false;

		HANDLE pinned = nullptr;
		if (!DuplicateHandle(GetCurrentProcess(), candidate, GetCurrentProcess(), &pinned, 0, FALSE,
				     DUPLICATE_SAME_ACCESS))
			return false;
		owner = pinned;
		pid = search.pid;
		created = Ticks(birth);
		image = path;
		return Alive();
	}

private:
	static uint64_t Ticks(FILETIME t) { return (uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime; }

	struct Search {
		const ProcessLoopback *target;
		DWORD pid = 0;
		HWND window = nullptr;
	};

	bool Matches(HWND hwnd) const
	{
		return ms_window_matches(hwnd, window_class.c_str(), title.c_str(), executable.c_str());
	}

	static BOOL CALLBACK Consider(HWND window, LPARAM data)
	{
		auto &search = *reinterpret_cast<Search *>(data);
		if (!IsWindowVisible(window) || (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) ||
		    (GetWindowLongPtrW(window, GWL_STYLE) & WS_CHILD))
			return TRUE;
		if (ms_is_uwp_window(window)) {
			if (HWND child = ms_get_uwp_actual_window(window))
				window = child;
		}
		DWORD before = 0, after = 0;
		if (!GetWindowThreadProcessId(window, &before) || !search.target->Matches(window))
			return TRUE;
		if (!GetWindowThreadProcessId(window, &after) || after != before || !after ||
		    (search.pid && search.pid != after))
			return FALSE;

		search.pid = after;
		search.window = window;
		return TRUE;
	}

	WinHandle owner;
	DWORD pid = 0;
	uint64_t created = 0;
	uint64_t retired_at = 0;
	std::wstring image;
};
