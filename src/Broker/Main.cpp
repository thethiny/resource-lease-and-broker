// AgentResourceBroker.exe: owns every lease and answers AgentLease over a named pipe.
// A Windows program (no console) living in the tray; output still goes to stdout when it's redirected (the tests).

#include "Broker.h"
#include "Dialog.h"
#include "Setup.h"
#include "Updater.h"
#include "../Core/Protocol.h"
#include "../Platform/Pipe.h"
#include "../Platform/WinSystem.h"
#include <windows.h>
#include <shlobj.h>
#include <cstdio>
#include <thread>

static std::wstring FullPath(const std::wstring& path)
{
	wchar_t full[MAX_PATH * 2] = {};
	DWORD length = GetFullPathNameW(path.c_str(), MAX_PATH * 2, full, nullptr);
	return length && length < MAX_PATH * 2 ? full : path;
}

static std::wstring SystemFolder()
{
	wchar_t folder[MAX_PATH] = {};
	UINT length = GetSystemDirectoryW(folder, MAX_PATH);
	return length && length < MAX_PATH ? folder : L"C:\\Windows\\System32";
}

static std::wstring DataFolder()
{
	std::wstring path = SettingsFolder();
	if (!path.empty())
		SHCreateDirectoryExW(nullptr, path.c_str(), nullptr);
	return path;
}

static const char* const kUsage =
	"usage: AgentResourceBroker [--pipe NAME] [--state FILE] [--config FILE] [--hidden] [--no-dialog] [--test]\n"
	"  --state, --config  default to %%LOCALAPPDATA%%\\AgentResourceBroker\\state.json and config.json\n"
	"  --hidden           start in the tray with the window closed (how Start with Windows runs it)\n"
	"  --portable         run from here without asking to install\n"
	"  --install [--startup|--no-startup]  install for this user (PATH; Start with Windows on/off; neither: as it is)\n"
	"  --uninstall [--remove-settings]     undo the install (--remove-settings: delete the settings files too)\n"
	"  --check-update     print the latest release's version\n"
	"  --update-now       install the latest release if it's newer (as the tray's Update does)\n"
	"  --no-dialog        run without the window or the tray icon\n"
	"  --test             accept owner commands over the pipe (integration tests only)\n"
	"  --screenshot DIR   test only: after 8 seconds save each dialog page as a PNG in DIR, then exit\n";

int wmain(int argc, wchar_t** argv)
{
	Broker::Options options;
	options.pipeName = PipeName();
	bool dialog = true;
	bool hidden = false;
	bool portable = false;		// don't ask "install or portable?"
	int setupAction = 0;		// 1 --install, 2 --uninstall (scripted, and the tests)
	int startup = -1;			// --startup 1, --no-startup 0; neither: an existing install keeps its choice (new: off)
	bool keepSettings = true;	// --uninstall --remove-settings: delete them too
	bool updating = false;		// --install --update: started by the updater, so it shows a failure in a box
	unsigned long long waitHandle = 0;	// --finish-uninstall <handle>
	std::wstring installId;				// --install-id <id> ("none": an install from before install.id)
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
		else if (arg == L"--portable")
			portable = true;
		else if (arg == L"--install")
			setupAction = 1;
		else if (arg == L"--startup")
			startup = 1;
		else if (arg == L"--no-startup")
			startup = 0;
		else if (arg == L"--uninstall")
			setupAction = 2;
		else if (arg == L"--remove-settings")
			keepSettings = false;
		else if (arg == L"--finish-uninstall" && i + 1 < argc)
		{
			setupAction = 3;
			waitHandle = wcstoull(argv[++i], nullptr, 10);
		}
		else if (arg == L"--install-id" && i + 1 < argc)
		{
			installId = argv[++i];
			if (installId == L"none")
				installId.clear();
		}
		else if (arg == L"--update")
			updating = true;
		else if (arg == L"--check-update")
			setupAction = 4;
		else if (arg == L"--update-now")
			setupAction = 5;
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
	// One working folder for every broker, whoever started it: a program's current folder can't be removed while it
	// runs, and the install folder must be removable. Paths given relative are made full first.
	InstallFolder();	// reads AGENT_BROKER_SETUP_TEST now, while a relative one still means what it says
	for (std::wstring* path : { &options.statePath, &options.configPath, &screenshots })
		if (!path->empty())
			*path = FullPath(*path);
	SetCurrentDirectoryW(SystemFolder().c_str());

	if (setupAction == 3)
		return FinishUninstall(waitHandle, installId, !keepSettings);
	if (setupAction == 4 || setupAction == 5)
	{
		// Scripts and the tests: what GitHub has, and (--update-now) install it as the tray's Update does.
		Updater updater;
		std::string error;
		auto release = updater.Check(error);
		if (!release)
		{
			printf("couldn't check: %s\n", error.c_str());
			return 1;
		}
		bool newer = IsNewerVersion(release->version, Updater::CurrentVersion());
		printf("latest %s, this is %s%s\n", release->version.c_str(), Updater::CurrentVersion(), newer ? " (newer available)" : "");
		if (setupAction == 4 || !newer)
			return 0;
		if (!IsInstalledCopy() && GetFileAttributesW((InstallFolder() + L"\\AgentResourceBroker.exe").c_str()) == INVALID_FILE_ATTRIBUTES)
		{
			printf("not installed: install it first (--install)\n");
			return 1;
		}
		std::wstring problem = updater.Apply(*release, startup == -1 ? InstalledStartsWithWindows() : startup == 1);
		printf("%s\n", problem.empty() ? "updating" : Utf8(problem).c_str());
		return problem.empty() ? 0 : 1;
	}
	// Installing: asked on a normal start of a copy that isn't the installed one, the window opening as usual after
	// "Run portable" (Start with Windows starts the installed copy with --hidden: straight to the tray, never asked).
	// --install / --uninstall do it without asking.
	// Tests never put a box on the owner's screen (the installer tests run with AGENT_BROKER_SETUP_TEST, the
	// integration tests with --test).
	bool quiet = options.test || IsSetupTest();
	if (setupAction == 0 && dialog && !hidden && !portable && !quiet && screenshots.empty() && !IsInstalledCopy())
	{
		bool startWithWindows = DefaultStartWithWindows();
		StartChoice choice = AskInstallOrPortable(startWithWindows);
		if (choice == StartChoice::Cancel)
			return 0;
		if (choice == StartChoice::Install)
		{
			std::wstring problem = Install(startWithWindows);
			if (!problem.empty())
			{
				MessageBoxW(nullptr, problem.c_str(), L"Agent Resource Broker", MB_OK | MB_ICONWARNING);
				return 1;
			}
			return 0;	// the installed copy is starting, with its window open
		}
	}
	if (setupAction == 1)
	{
		std::wstring problem = Install(startup == -1 ? InstalledStartsWithWindows() : startup == 1);
		printf("%s\n", problem.empty() ? "installed" : Utf8(problem).c_str());
		if (updating && !problem.empty() && !quiet)
			MessageBoxW(nullptr, (L"The update wasn't installed. " + problem).c_str(), L"Agent Resource Broker", MB_OK | MB_ICONWARNING);
		return problem.empty() ? 0 : 1;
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

	if (setupAction == 2)
	{
		std::wstring note;
		std::wstring problem = Uninstall(keepSettings, false, &note);
		printf("%s\n", problem.empty() ? "uninstalled" : Utf8(problem).c_str());
		if (!note.empty())
			printf("%s\n", Utf8(note).c_str());
		return problem.empty() ? 0 : 1;
	}

	// FILE_FLAG_FIRST_PIPE_INSTANCE: a second broker fails here instead of sharing the pipe.
	PipeSecurity security;
	auto makePipe = [&](bool first)
	{
		return CreateNamedPipeW(options.pipeName.c_str(),
			PIPE_ACCESS_DUPLEX | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
			PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
			PIPE_UNLIMITED_INSTANCES, kMaxMessageBytes, kMaxMessageBytes, 0, security.descriptor ? &security.attributes : nullptr);
	};
	HANDLE pipe = makePipe(true);
	if (pipe == INVALID_HANDLE_VALUE)
	{
		DWORD code = GetLastError();
		printf(code == ERROR_ACCESS_DENIED ? "another broker is already running on %s\n" : "can't create %s\n", Utf8(options.pipeName).c_str());
		// Started again by hand (no console to print to): bring the running one's window up, or say why not.
		// (A second --hidden start, e.g. two autostart entries, stays quiet.)
		if (dialog && !hidden && screenshots.empty() && !quiet && !(code == ERROR_ACCESS_DENIED && ShowRunningBroker()))
			MessageBoxW(nullptr, code == ERROR_ACCESS_DENIED
				? L"The broker is already running, but without a window here: it was started without one, or another program "
				  L"(perhaps another Windows user's) holds its connection. Restarting the PC clears the second case."
				: L"The broker couldn't open its pipe.",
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
