// Standalone Windows software check. No audio device or recording is opened.
// Link obs.lib and user32.lib, and put the matching OBS runtime on PATH.
#include <windows.h>
#include "../../plugins/win-wasapi/process-loopback.hpp"
#include <iostream>
#include <stdexcept>

static void check(bool valid, const char *why)
{
	if (!valid)
		throw std::runtime_error(why);
}

static std::string utf8(const std::wstring &name)
{
	const int size = WideCharToMultiByte(CP_UTF8, 0, name.c_str(), -1, nullptr, 0, nullptr, nullptr);
	check(size > 1, "invalid identifier");
	std::string text(size, '\0');
	check(WideCharToMultiByte(CP_UTF8, 0, name.c_str(), -1, text.data(), size, nullptr, nullptr) == size, "UTF-8");
	text.pop_back();
	return text;
}

static int child(const wchar_t *title)
{
	const std::wstring name(title);
	WinHandle ready = OpenEventW(EVENT_MODIFY_STATE, FALSE, (name + L"-ready").c_str());
	WinHandle advance = OpenEventW(SYNCHRONIZE, FALSE, (name + L"-advance").c_str());
	for (int step = 0; step < 3; step++) {
		HWND window = nullptr;
		if (step != 1) {
			window = CreateWindowExW(WS_EX_NOACTIVATE, L"STATIC", title, WS_POPUP | WS_VISIBLE, -30000,
						 -30000, 1, 1, nullptr, nullptr, nullptr, nullptr);
			if (!window)
				return 2;
		}
		if (!SetEvent(ready) || WaitForSingleObject(advance, 15000) != WAIT_OBJECT_0)
			return 3;
		if (window)
			DestroyWindow(window);
	}
	return 0;
}

struct Fixture {
	WinHandle ready, advance, process;
	DWORD pid = 0;

	Fixture(const wchar_t *exe, const std::wstring &name)
	{
		ready = CreateEventW(nullptr, FALSE, FALSE, (name + L"-ready").c_str());
		advance = CreateEventW(nullptr, FALSE, FALSE, (name + L"-advance").c_str());
		std::wstring command = L"\"" + std::wstring(exe) + L"\" " + name;
		STARTUPINFOW startup{sizeof(startup)};
		PROCESS_INFORMATION info{};
		check(CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
				     &startup, &info) != FALSE, "fixture did not start");
		CloseHandle(info.hThread);
		pid = info.dwProcessId;
		process = info.hProcess;
		check(WaitForSingleObject(ready, 5000) == WAIT_OBJECT_0, "window not ready");
	}

	void Next()
	{
		check(SetEvent(advance) && WaitForSingleObject(ready, 5000) == WAIT_OBJECT_0, "window did not change");
	}
	void Exit()
	{
		check(SetEvent(advance) && WaitForSingleObject(process, 5000) == WAIT_OBJECT_0, "fixture alive");
		DWORD exit = 1;
		check(GetExitCodeProcess(process, &exit) && !exit, "fixture did not exit cleanly");
	}

	~Fixture()
	{
		for (int step = 0; step < 3 && WaitForSingleObject(process, 0) == WAIT_TIMEOUT; step++) {
			SetEvent(advance);
			WaitForSingleObject(process, 100);
		}
	}
};

int wmain(int argc, wchar_t **argv)
try {
	if (argc == 2)
		return child(argv[1]);
	wchar_t exe[MAX_PATH];
	const DWORD length = GetModuleFileNameW(nullptr, exe, MAX_PATH);
	check(length && length < MAX_PATH, "exe path");
	const auto base = std::wstring(wcsrchr(exe, L'\\') + 1);
	const auto file = utf8(base);
	const auto id = std::to_wstring(GetCurrentProcessId());
	const auto first = L"VGLoopbackA-" + id, second = L"VGLoopbackB-" + id;
	const auto exact = utf8(first);
	ProcessLoopback target(file, "Static", exact);
	ProcessLoopback any(file, "", "");
	Fixture a(exe, first);
	check(target.Acquire() && target.Pid() == a.pid && target.Creation(), "initial exact discovery");
	const auto born = target.Creation();
	Fixture b(exe, second);
	check(!any.Acquire(), "ambiguous executable accepted");
	check(target.Acquire() && target.Pid() == a.pid, "foreign target on foreground change");
	a.Next();
	check(target.Alive() && target.Acquire() && target.Pid() == a.pid && target.Creation() == born,
	      "loss of original HWND changed live owner");
	ProcessLoopback missing(file, "Static", exact);
	check(!missing.Acquire(), "absent title matched another window");
	a.Next();
	check(target.Acquire() && target.Creation() == born, "window recreation switched process");
	a.Exit();
	check(!target.Alive() && !target.Acquire(), "dead owner retained or foreign title selected");
	b.Next();
	b.Next();
	b.Exit();
	Fixture c(exe, first);
	check(target.Acquire() && target.Pid() == c.pid && target.Creation() > born, "fresh identity not acquired");
	c.Next();
	c.Next();
	c.Exit();
	check(!target.Alive(), "exit not detected");
	std::cout << "PASS exact selector, ambiguity, lost/restored window, persistent process, exit, new creation\n";
	return 0;
} catch (const std::exception &error) {
	std::cerr << error.what() << '\n';
	return 1;
}
