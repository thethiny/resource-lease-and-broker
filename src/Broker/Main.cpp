// AgentResourceBroker.exe: owns every lease and answers AgentLease over a named pipe.
// A Windows program (no console) living in the tray; output still goes to stdout when it's redirected (the tests).

#include "Broker.h"
#include "Dialog.h"
#include "../Core/Protocol.h"
#include "../Platform/Pipe.h"
#include "../Platform/WinSystem.h"
#include <windows.h>
#include <shlobj.h>
#include <cstdio>
#include <thread>

static std::wstring DataFolder()
{
	PWSTR folder = nullptr;
	std::wstring path;
	if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &folder)))
	{
		path = std::wstring(folder) + L"\\AgentResourceBroker";
		CreateDirectoryW(path.c_str(), nullptr);
	}
	CoTaskMemFree(folder);
	return path;
}

static const char* const kUsage =
	"usage: AgentResourceBroker [--pipe NAME] [--state FILE] [--config FILE] [--hidden] [--no-dialog] [--test]\n"
	"  --state, --config  default to %%LOCALAPPDATA%%\\AgentResourceBroker\\state.json and config.json\n"
	"  --hidden           start in the tray with the window closed (how Start with Windows runs it)\n"
	"  --no-dialog        run without the window or the tray icon\n"
	"  --test             accept owner commands over the pipe (integration tests only)\n"
	"  --screenshot DIR   test only: after 8 seconds save each dialog page as a PNG in DIR, then exit\n";

int wmain(int argc, wchar_t** argv)
{
	Broker::Options options;
	options.pipeName = PipeName();
	bool dialog = true;
	bool hidden = false;
	std::wstring screenshots;
	for (int i = 1; i < argc; i++)
	{
		std::wstring arg = argv[i];
		if (arg == L"--pipe" && i + 1 < argc)
		{
			SetEnvironmentVariableW(kPipeEnvironment, argv[++i]);
			options.pipeName = PipeName();
		}
		else if (arg == L"--state" && i + 1 < argc)
			options.statePath = argv[++i];
		else if (arg == L"--config" && i + 1 < argc)
			options.configPath = argv[++i];
		else if (arg == L"--no-dialog")
			dialog = false;
		else if (arg == L"--hidden")
			hidden = true;
		else if (arg == L"--test")
			options.test = true;
		else if (arg == L"--screenshot" && i + 1 < argc)
			screenshots = argv[++i];
		else
		{
			printf(kUsage);
			return 2;
		}
	}
	if (options.statePath.empty() || options.configPath.empty())
	{
		std::wstring folder = DataFolder();
		if (folder.empty())
		{
			printf("can't find the local app data folder; pass --state and --config\n");
			return 1;
		}
		if (options.statePath.empty())
			options.statePath = folder + L"\\state.json";
		if (options.configPath.empty())
			options.configPath = folder + L"\\config.json";
	}

	// FILE_FLAG_FIRST_PIPE_INSTANCE: a second broker fails here instead of sharing the pipe.
	auto makePipe = [&](bool first)
	{
		return CreateNamedPipeW(options.pipeName.c_str(),
			PIPE_ACCESS_DUPLEX | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
			PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
			PIPE_UNLIMITED_INSTANCES, kMaxMessageBytes, kMaxMessageBytes, 0, nullptr);
	};
	HANDLE pipe = makePipe(true);
	if (pipe == INVALID_HANDLE_VALUE)
	{
		DWORD code = GetLastError();
		printf(code == ERROR_ACCESS_DENIED ? "another broker is already running on %s\n" : "can't create %s\n", Utf8(options.pipeName).c_str());
		// Started again by hand (no console to print to): bring the running one's window up, or say why not.
		// (A second --hidden start, e.g. two autostart entries, stays quiet.)
		if (dialog && !hidden && screenshots.empty() && !options.test && !(code == ERROR_ACCESS_DENIED && ShowRunningBroker()))
			MessageBoxW(nullptr, code == ERROR_ACCESS_DENIED ? L"The broker is already running." : L"The broker couldn't open its pipe.",
				L"Agent Resource Broker", MB_OK | MB_ICONINFORMATION);
		return 1;
	}

	Broker broker(options);
	broker.Start();
	printf("listening on %s, state in %s, settings in %s%s\n", Utf8(options.pipeName).c_str(), Utf8(options.statePath).c_str(),
		Utf8(options.configPath).c_str(), options.test ? " (test mode)" : "");
	fflush(stdout);

	std::thread window;
	if (dialog)
		window = std::thread([&] { RunDialog(broker, screenshots, hidden); });

	for (;;)
	{
		if (pipe == INVALID_HANDLE_VALUE)
		{
			pipe = makePipe(false);
			if (pipe == INVALID_HANDLE_VALUE)
			{
				Sleep(100);
				continue;
			}
		}
		if (!ConnectNamedPipe(pipe, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED)
		{
			CloseHandle(pipe);
			pipe = INVALID_HANDLE_VALUE;
			continue;
		}
		std::thread([&broker, pipe] { broker.Serve(pipe); }).detach();
		pipe = INVALID_HANDLE_VALUE;
	}
}
