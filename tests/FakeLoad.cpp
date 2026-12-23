// FakeLoad.exe: a stand-in process for the integration tests. Holds a fixed amount of private memory filled with
// random bytes (so it really is resident), can spike, burn CPU, start children, detach, or run commands.
// Memory is capped at 50 MB per process, whatever is asked.
//
//   --mb N            memory held from the start (<= 50)
//   --spike-mb N      extra memory at --spike-at seconds, held for --spike-for seconds (total <= 50)
//   --cpu F           busy fraction of one core, 0..1 (default 0: idle)
//   --seconds S       lifetime (default 0: until killed)
//   --children N      also start N copies of itself (same memory and lifetime, no children of their own)
//   --detach          start one copy detached from this console and exit at once (a "start /b" daemon)
//   --run CMD         run CMD and wait for it (repeatable; runs in order before the lifetime starts)
//   --spawn CMD       start CMD and don't wait (repeatable)
//   --serve DIR       act as a session for the test driver: run DIR\cmd-1.txt, cmd-2.txt, ... as they appear,
//                     writing out-N.txt (output) and code-N.txt (exit code). "exit" ends this process at once (its
//                     children keep running); a command starting with & is started without waiting (pid-N.txt
//                     gets its pid, out-N.txt fills as it runs).

#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

constexpr int kMaxMegabytes = 50;

static std::vector<unsigned char*> blocks;

static int Hold(int megabytes)
{
	static int held = 0;
	megabytes = std::min(megabytes, kMaxMegabytes - held);
	if (megabytes <= 0)
		return 0;
	size_t size = (size_t)megabytes << 20;
	auto* block = (unsigned char*)VirtualAlloc(nullptr, size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	if (!block)
		return 0;
	uint64_t state = GetTickCount64() ^ ((uint64_t)GetCurrentProcessId() << 32) ^ 0x9E3779B97F4A7C15ull;
	for (size_t i = 0; i < size; i += 8)
	{
		state ^= state << 13;
		state ^= state >> 7;
		state ^= state << 17;
		*(uint64_t*)(block + i) = state;
	}
	blocks.push_back(block);
	held += megabytes;
	return megabytes;
}

static void Release()
{
	if (blocks.size() > 1)
	{
		VirtualFree(blocks.back(), 0, MEM_RELEASE);
		blocks.pop_back();
	}
}

static bool Start(std::wstring commandLine, bool wait, DWORD flags = 0)
{
	STARTUPINFOW startup{ sizeof(startup) };
	PROCESS_INFORMATION process{};
	if (!CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, flags == 0, flags, nullptr, nullptr, &startup, &process))
	{
		fwprintf(stderr, L"FakeLoad: can't start %ls (error %lu)\n", commandLine.c_str(), GetLastError());
		return false;
	}
	CloseHandle(process.hThread);
	if (wait)
		WaitForSingleObject(process.hProcess, INFINITE);
	CloseHandle(process.hProcess);
	return true;
}

static std::wstring ReadText(const std::wstring& path)
{
	HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return L"";
	char buffer[8192];
	DWORD read = 0;
	ReadFile(file, buffer, sizeof(buffer) - 1, &read, nullptr);
	CloseHandle(file);
	int length = MultiByteToWideChar(CP_UTF8, 0, buffer, (int)read, nullptr, 0);
	std::wstring text(length, L' ');
	MultiByteToWideChar(CP_UTF8, 0, buffer, (int)read, text.data(), length);
	while (!text.empty() && (text.back() == L'\n' || text.back() == L'\r'))
		text.pop_back();
	return text;
}

static void WriteText(const std::wstring& path, const std::string& text)
{
	std::wstring temp = path + L".tmp";
	HANDLE file = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return;
	DWORD written = 0;
	WriteFile(file, text.data(), (DWORD)text.size(), &written, nullptr);
	CloseHandle(file);
	MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

static int Serve(const std::wstring& folder)
{
	for (int n = 1;; n++)
	{
		std::wstring number = std::to_wstring(n);
		std::wstring command = folder + L"\\cmd-" + number + L".txt";
		while (GetFileAttributesW(command.c_str()) == INVALID_FILE_ATTRIBUTES)
			Sleep(30);
		std::wstring line = ReadText(command);
		std::wstring out = folder + L"\\out-" + number + L".txt";
		std::wstring code = folder + L"\\code-" + number + L".txt";
		if (line == L"exit")
			ExitProcess(0);
		bool background = !line.empty() && line[0] == L'&';
		if (background)
			line.erase(0, 1);

		SECURITY_ATTRIBUTES inherit{ sizeof(inherit), nullptr, TRUE };
		HANDLE output = CreateFileW(out.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &inherit, CREATE_ALWAYS, 0, nullptr);
		STARTUPINFOW startup{ sizeof(startup) };
		if (output != INVALID_HANDLE_VALUE)
		{
			startup.dwFlags = STARTF_USESTDHANDLES;
			startup.hStdOutput = output;
			startup.hStdError = output;
			startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
		}
		PROCESS_INFORMATION process{};
		BOOL started = CreateProcessW(nullptr, line.data(), nullptr, nullptr, output != INVALID_HANDLE_VALUE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process);
		if (output != INVALID_HANDLE_VALUE)
			CloseHandle(output);
		if (!started)
		{
			WriteText(out, "FakeLoad: can't start the command, error " + std::to_string(GetLastError()));
			WriteText(code, "127");
			continue;
		}
		CloseHandle(process.hThread);
		if (background)
		{
			WriteText(folder + L"\\pid-" + number + L".txt", std::to_string(process.dwProcessId));
			WriteText(code, "0");
		}
		else
		{
			WaitForSingleObject(process.hProcess, INFINITE);
			DWORD exitCode = 1;
			GetExitCodeProcess(process.hProcess, &exitCode);
			WriteText(code, std::to_string(exitCode));
		}
		CloseHandle(process.hProcess);
	}
}

int wmain(int argc, wchar_t** argv)
{
	int megabytes = 0, spikeMegabytes = 0, children = 0;
	double cpu = 0, spikeAt = 0, spikeFor = 0, seconds = 0;
	bool detach = false;
	std::vector<std::pair<bool, std::wstring>> commands;	// wait, command line
	std::wstring self;
	{
		wchar_t path[MAX_PATH];
		GetModuleFileNameW(nullptr, path, MAX_PATH);
		self = path;
	}
	std::wstring childArgs;
	std::wstring serveFolder;

	for (int i = 1; i < argc; i++)
	{
		std::wstring arg = argv[i];
		auto next = [&]() -> std::wstring { return i + 1 < argc ? argv[++i] : L""; };
		if (arg == L"--mb")				{ megabytes = _wtoi(next().c_str()); childArgs += L" --mb " + std::to_wstring(megabytes); }
		else if (arg == L"--spike-mb")	spikeMegabytes = _wtoi(next().c_str());
		else if (arg == L"--spike-at")	spikeAt = _wtof(next().c_str());
		else if (arg == L"--spike-for")	spikeFor = _wtof(next().c_str());
		else if (arg == L"--cpu")		{ cpu = _wtof(next().c_str()); childArgs += L" --cpu " + std::to_wstring(cpu); }
		else if (arg == L"--seconds")	{ seconds = _wtof(next().c_str()); childArgs += L" --seconds " + std::to_wstring((int)seconds); }
		else if (arg == L"--children")	children = _wtoi(next().c_str());
		else if (arg == L"--detach")	detach = true;
		else if (arg == L"--run")		commands.push_back({ true, next() });
		else if (arg == L"--spawn")		commands.push_back({ false, next() });
		else if (arg == L"--serve")		{ serveFolder = next(); childArgs += L" --serve \"" + serveFolder + L"\""; }
		else
		{
			fwprintf(stderr, L"FakeLoad: unknown argument %ls\n", arg.c_str());
			return 2;
		}
	}
	if (megabytes > kMaxMegabytes || megabytes + spikeMegabytes > kMaxMegabytes)
		fwprintf(stderr, L"FakeLoad: capped at %d MB\n", kMaxMegabytes);

	if (detach)
	{
		// The copy runs on its own, outside this console and process group, like a daemon.
		Start(L"\"" + self + L"\"" + childArgs, false, DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP);
		return 0;
	}

	Hold(megabytes);
	if (!serveFolder.empty())
		return Serve(serveFolder);
	for (int i = 0; i < children; i++)
		Start(L"\"" + self + L"\"" + childArgs, false);
	for (const auto& command : commands)
		Start(command.second, command.first);

	ULONGLONG start = GetTickCount64();
	bool spiking = false, spiked = false;
	for (;;)
	{
		double elapsed = (GetTickCount64() - start) / 1000.0;
		if (seconds > 0 && elapsed >= seconds)
			break;
		if (spikeMegabytes && !spiked && elapsed >= spikeAt)
		{
			Hold(spikeMegabytes);
			spiked = spiking = true;
		}
		if (spiking && elapsed >= spikeAt + spikeFor)
		{
			Release();
			spiking = false;
		}
		if (cpu > 0)
		{
			// Busy for cpu * 100 ms of every 100 ms
			ULONGLONG busyUntil = GetTickCount64() + (ULONGLONG)(cpu * 100);
			volatile uint64_t spin = 0;
			while (GetTickCount64() < busyUntil)
				spin = spin + 1;
			Sleep((DWORD)((1 - cpu) * 100));
		}
		else
			Sleep(100);
	}
	return 0;
}
