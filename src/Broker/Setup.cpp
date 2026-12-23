#include "Setup.h"
#include "../Core/PathList.h"
#include "../Core/Protocol.h"
#include "../Platform/Pipe.h"
#include <windows.h>
#include <commctrl.h>
#include <shlobj.h>
#include <fstream>
#include <optional>
#include <iterator>
#include <string>
#include <vector>

const wchar_t* const kShowMessageName = L"AgentResourceBroker.Show";
const wchar_t* const kExitMessageName = L"AgentResourceBroker.Exit";
const wchar_t* const kUninstallFolderPrefix = L"AgentResourceBroker-uninstall-";

namespace
{
	const wchar_t* const kPrograms[] = { L"AgentResourceBroker.exe", L"AgentLease.exe" };
	const wchar_t* const kSettingsFiles[] = { L"config.json", L"state.json", L"update.json" };
	const wchar_t* const kRunValue = L"AgentResourceBroker";
	const wchar_t* const kInstallIdFile = L"install.id";

	struct Target
	{
		std::wstring	folder;		// where the programs are installed
		std::wstring	settings;	// config.json and state.json
		std::wstring	envKey;		// HKCU key holding the user's PATH ("Environment")
		std::wstring	runKey;		// HKCU key holding Start with Windows entries
		std::wstring	runOnceKey;	// HKCU key for finishing an uninstall at the next sign-in
		bool			test = false;
	};

	std::wstring KnownFolder(REFKNOWNFOLDERID id)
	{
		PWSTR path = nullptr;
		std::wstring result;
		if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &path)) && path && *path)
			result = path;
		CoTaskMemFree(path);
		return result;
	}

	std::wstring Environment(const wchar_t* name)
	{
		DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
		if (size == 0)
			return L"";
		std::wstring value(size, L'\0');
		DWORD length = GetEnvironmentVariableW(name, value.data(), size);
		value.resize(length < size ? length : 0);
		return value;
	}

	const Target& TargetOf()
	{
		static const Target target = []
		{
			Target t;
			std::wstring scratch = Environment(L"AGENT_BROKER_SETUP_TEST");
			if (!scratch.empty())
			{
				wchar_t full[MAX_PATH * 2] = {};
				DWORD length = GetFullPathNameW(scratch.c_str(), MAX_PATH * 2, full, nullptr);
				if (length && length < MAX_PATH * 2)
					scratch = full;
				t.runOnceKey = L"Software\\AgentResourceBroker\\TestRunOnce";
				t.folder = scratch + L"\\Programs\\AgentResourceBroker";
				t.settings = scratch + L"\\Settings";
				t.envKey = L"Software\\AgentResourceBroker\\TestEnvironment";
				t.runKey = L"Software\\AgentResourceBroker\\TestRun";
				t.test = true;
				return t;
			}
			// %LOCALAPPDATA%\Programs: per-user programs, no admin rights. An empty base stays empty: setup refuses
			// rather than work on a folder at the root of the drive.
			std::wstring programs = KnownFolder(FOLDERID_UserProgramFiles), data = KnownFolder(FOLDERID_LocalAppData);
			if (!programs.empty())
				t.folder = programs + L"\\AgentResourceBroker";
			if (!data.empty())
				t.settings = data + L"\\AgentResourceBroker";
			t.envKey = L"Environment";
			t.runKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
			t.runOnceKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\RunOnce";
			return t;
		}();
		return target;
	}

	std::wstring ThisExe()
	{
		std::wstring path(MAX_PATH, L'\0');
		for (;;)
		{
			DWORD length = GetModuleFileNameW(nullptr, path.data(), (DWORD)path.size());
			if (length < path.size())
			{
				path.resize(length);
				return path;
			}
			path.resize(path.size() * 2);
		}
	}

	std::wstring FolderOf(const std::wstring& file)
	{
		size_t slash = file.find_last_of(L"\\/");
		return slash == std::wstring::npos ? L"." : file.substr(0, slash);
	}

	std::wstring SystemFolder()
	{
		wchar_t folder[MAX_PATH] = {};
		UINT length = GetSystemDirectoryW(folder, MAX_PATH);
		return length && length < MAX_PATH ? folder : L"C:\\Windows\\System32";
	}

	bool Exists(const std::wstring& path)
	{
		return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
	}

	// The same folder by identity (volume and file ID), so a short 8.3 name, a junction or another spelling of the
	// same folder still matches. Spelling alone when either can't be opened.
	bool SameFolder(const std::wstring& a, const std::wstring& b)
	{
		auto identity = [](const std::wstring& path, BY_HANDLE_FILE_INFORMATION& info)
		{
			HANDLE handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
				nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
			if (handle == INVALID_HANDLE_VALUE)
				return false;
			bool ok = GetFileInformationByHandle(handle, &info) != FALSE;
			CloseHandle(handle);
			return ok;
		};
		BY_HANDLE_FILE_INFORMATION one{}, two{};
		if (identity(a, one) && identity(b, two))
			return one.dwVolumeSerialNumber == two.dwVolumeSerialNumber && one.nFileIndexHigh == two.nFileIndexHigh
				&& one.nFileIndexLow == two.nFileIndexLow;
		return HasFolder(a, b);		// PathList's comparison: case and a trailing slash ignored
	}

	std::wstring RunCommandFor(const std::wstring& exe)
	{
		return L"\"" + exe + L"\" --hidden";
	}

	bool ReadRunEntry(std::wstring& command)
	{
		command.clear();
		DWORD size = 0;
		if (RegGetValueW(HKEY_CURRENT_USER, TargetOf().runKey.c_str(), kRunValue, RRF_RT_REG_SZ, nullptr, nullptr, &size) != ERROR_SUCCESS)
			return false;
		std::wstring value(size / sizeof(wchar_t) + 1, L'\0');
		if (RegGetValueW(HKEY_CURRENT_USER, TargetOf().runKey.c_str(), kRunValue, RRF_RT_REG_SZ, nullptr, value.data(), &size) != ERROR_SUCCESS)
			return false;
		command = value.c_str();
		return true;
	}

	bool SetRunEntry(bool on, const std::wstring& exe)
	{
		HKEY key = nullptr;
		if (RegCreateKeyExW(HKEY_CURRENT_USER, TargetOf().runKey.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
			return false;
		LSTATUS status;
		if (on)
		{
			std::wstring command = RunCommandFor(exe);
			status = RegSetValueExW(key, kRunValue, 0, REG_SZ, (const BYTE*)command.c_str(), (DWORD)((command.size() + 1) * sizeof(wchar_t)));
		}
		else
		{
			status = RegDeleteValueW(key, kRunValue);
			if (status == ERROR_FILE_NOT_FOUND)
				status = ERROR_SUCCESS;
		}
		RegCloseKey(key);
		return status == ERROR_SUCCESS;
	}

	// The user's PATH, unexpanded, and its type (kept when written back: REG_EXPAND_SZ unless it was plain).
	bool ReadUserPath(std::wstring& path, DWORD& type)
	{
		path.clear();
		type = REG_EXPAND_SZ;
		HKEY key = nullptr;
		if (RegCreateKeyExW(HKEY_CURRENT_USER, TargetOf().envKey.c_str(), 0, nullptr, 0, KEY_QUERY_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
			return false;
		DWORD size = 0;
		LSTATUS status = RegQueryValueExW(key, L"Path", nullptr, &type, nullptr, &size);
		if (status == ERROR_SUCCESS && size > 0)
		{
			std::wstring buffer(size / sizeof(wchar_t) + 1, L'\0');
			status = RegQueryValueExW(key, L"Path", nullptr, &type, (BYTE*)buffer.data(), &size);
			if (status == ERROR_SUCCESS)
				path = buffer.c_str();
		}
		RegCloseKey(key);
		return status == ERROR_SUCCESS || status == ERROR_FILE_NOT_FOUND;
	}

	bool WriteUserPath(const std::wstring& path, DWORD type)
	{
		HKEY key = nullptr;
		if (RegCreateKeyExW(HKEY_CURRENT_USER, TargetOf().envKey.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
			return false;
		LSTATUS status = path.empty() ? RegDeleteValueW(key, L"Path")
			: RegSetValueExW(key, L"Path", 0, type == REG_SZ ? REG_SZ : REG_EXPAND_SZ, (const BYTE*)path.c_str(), (DWORD)((path.size() + 1) * sizeof(wchar_t)));
		RegCloseKey(key);
		if (status == ERROR_FILE_NOT_FOUND)
			status = ERROR_SUCCESS;
		// Open programs (Explorer, new terminals) pick the new PATH up from this.
		if (status == ERROR_SUCCESS && !TargetOf().test)
			SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, (LPARAM)L"Environment", SMTO_ABORTIFHUNG, 2000, nullptr);
		return status == ERROR_SUCCESS;
	}

	// PATH with or without the install folder; written only when that changes it.
	bool SetPathEntry(bool on)
	{
		std::wstring path;
		DWORD type;
		if (!ReadUserPath(path, type))
			return false;
		std::wstring changed = on ? WithFolder(path, InstallFolder()) : WithoutFolder(path, InstallFolder());
		return changed == path || WriteUserPath(changed, type);
	}

	bool PipeGone(const std::wstring& pipe)
	{
		return !WaitNamedPipeW(pipe.c_str(), 0) && GetLastError() == ERROR_FILE_NOT_FOUND;
	}

	// Starts the installed broker. Its current folder is System32: a program's current folder can't be removed while
	// it runs, and the install folder has to be removable by an uninstall.
	void StartInstalledBroker()
	{
		if (TargetOf().test)
			return;
		std::wstring command = L"\"" + InstallFolder() + L"\\AgentResourceBroker.exe\"";
		std::wstring cwd = SystemFolder();
		STARTUPINFOW startup{ sizeof(startup) };
		PROCESS_INFORMATION process{};
		// The owner just chose Install here: the installed broker may take the foreground (Windows would otherwise
		// open it behind whatever is in front, as the owner saw).
		AllowSetForegroundWindow(ASFW_ANY);
		if (CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, cwd.c_str(), &startup, &process))
		{
			CloseHandle(process.hThread);
			CloseHandle(process.hProcess);
		}
	}

	// A file can be held for a moment after its program exits (or while antivirus scans it): a few tries.
	template <typename Step> bool Retry(Step step)
	{
		for (int i = 0; i < 10; i++)
		{
			if (step())
				return true;
			Sleep(200);
		}
		return false;
	}

	// Programs left aside by earlier updates (".old-<n>"); the ones still running stay until the next try.
	void DeleteSetAside(const std::wstring& folder)
	{
		WIN32_FIND_DATAW found;
		HANDLE search = FindFirstFileW((folder + L"\\*.exe.old-*").c_str(), &found);
		if (search == INVALID_HANDLE_VALUE)
			return;
		do
			DeleteFileW((folder + L"\\" + found.cFileName).c_str());
		while (FindNextFileW(search, &found));
		FindClose(search);
	}

	std::wstring TempFolder()
	{
		wchar_t temp[MAX_PATH + 1] = {};
		DWORD length = GetTempPathW(MAX_PATH + 1, temp);
		std::wstring folder = length && length <= MAX_PATH ? temp : L"";
		while (!folder.empty() && folder.back() == L'\\')
			folder.pop_back();
		return folder;
	}

	bool InUse(const std::wstring& path);

	// Starts exe hidden, handing it the one handle given (inheritable) and no other.
	bool StartHidden(const std::wstring& exe, const std::wstring& args, HANDLE inherit = nullptr)
	{
		std::wstring command = L"\"" + exe + L"\" " + args, cwd = SystemFolder();
		STARTUPINFOEXW startup{};
		startup.StartupInfo.cb = sizeof(startup);
		std::vector<char> attributes;
		DWORD flags = CREATE_NO_WINDOW;
		if (inherit)
		{
			SIZE_T size = 0;
			InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
			attributes.resize(size);
			startup.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)attributes.data();
			if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size)
				|| !UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &inherit, sizeof(inherit), nullptr, nullptr))
				return false;
			flags |= EXTENDED_STARTUPINFO_PRESENT;
		}
		PROCESS_INFORMATION process{};
		BOOL ok = CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, inherit != nullptr, flags, nullptr, cwd.c_str(),
			&startup.StartupInfo, &process);
		if (inherit)
			DeleteProcThreadAttributeList(startup.lpAttributeList);
		if (!ok)
			return false;
		CloseHandle(process.hThread);
		CloseHandle(process.hProcess);
		return true;
	}

	// install.id on a command line: digits and dashes, or "none" for an install from before install.id existed.
	std::wstring InstallIdArgument(const std::wstring& id)
	{
		return id.empty() ? L"none" : id;
	}

	// The uninstall helper's own copy, once it's done: a hidden cmd deletes its folder after it has exited. The path
	// goes in through the environment and delayed expansion (!...!), which cmd never parses again, so no character in
	// it can break the command. Only a folder that is plainly a helper's.
	void DeleteHelperLater()
	{
		std::wstring folder = FolderOf(ThisExe());
		std::wstring name = folder.substr(folder.find_last_of(L'\\') + 1);
		if (name.rfind(kUninstallFolderPrefix, 0) != 0)
			return;
		SetEnvironmentVariableW(L"AGENT_BROKER_HELPER_FOLDER", folder.c_str());
		std::wstring cmd = SystemFolder() + L"\\cmd.exe";
		StartHidden(cmd, L"/d /e:on /v:on /c \"ping -n 3 127.0.0.1 >nul & rmdir /s /q \"!AGENT_BROKER_HELPER_FOLDER!\"\"");
	}

	// A program set aside by an update that an agent still runs.
	bool AnySetAsideInUse(const std::wstring& folder)
	{
		WIN32_FIND_DATAW found;
		HANDLE search = FindFirstFileW((folder + L"\\*.exe.old-*").c_str(), &found);
		if (search == INVALID_HANDLE_VALUE)
			return false;
		bool any = false;
		do
			any = any || InUse(folder + L"\\" + found.cFileName);
		while (FindNextFileW(search, &found));
		FindClose(search);
		return any;
	}

	// A running program's file can't be opened for writing (opening it for DELETE works; the delete itself fails).
	bool InUse(const std::wstring& path)
	{
		HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
		if (file == INVALID_HANDLE_VALUE)
			return GetLastError() == ERROR_SHARING_VIOLATION || GetLastError() == ERROR_ACCESS_DENIED;
		CloseHandle(file);
		return false;
	}

	// The broker's own files in its folder (the programs, staged copies, programs set aside), then the folder if
	// that left it empty. True when none of the broker's files is left.
	bool RemoveOwnFiles(const std::wstring& folder)
	{
		bool all = true;
		for (const wchar_t* pattern : { L"AgentResourceBroker.exe", L"AgentLease.exe", L"*.exe.new", L"*.exe.old-*" })
		{
			WIN32_FIND_DATAW found;
			HANDLE search = FindFirstFileW((folder + L"\\" + pattern).c_str(), &found);
			if (search == INVALID_HANDLE_VALUE)
				continue;
			do
				if (!DeleteFileW((folder + L"\\" + found.cFileName).c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND)
					all = false;
			while (FindNextFileW(search, &found));
			FindClose(search);
		}
		if (all)
		{
			DeleteFileW((folder + L"\\" + kInstallIdFile).c_str());
			DeleteFileW((folder + L"\\" + kInstallIdFile + L".new").c_str());	// left by an install that failed to write it
		}
		RemoveDirectoryW(folder.c_str());
		return all;
	}

	// install.id: written by every install, so an uninstall helper still at work knows the files are no longer the
	// ones it was asked to remove. "" when there is none (an install from before install.id); nothing when it's there
	// but can't be read right now (an antivirus scan): the helper then tries again on its next pass.
	std::optional<std::wstring> ReadInstallId(const std::wstring& folder)
	{
		std::wstring path = folder + L"\\" + kInstallIdFile;
		HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
		if (file == INVALID_HANDLE_VALUE)
		{
			DWORD code = GetLastError();
			if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)
				return std::wstring();
			return std::nullopt;
		}
		char buffer[64] = {};
		DWORD read = 0;
		BOOL ok = ReadFile(file, buffer, sizeof(buffer) - 1, &read, nullptr);
		CloseHandle(file);
		if (!ok)
			return std::nullopt;
		return std::wstring(buffer, buffer + read);
	}

	// Written whole (a temp file moved over the old one); false when it couldn't be (and nothing is left behind).
	bool WriteInstallId(const std::wstring& folder)
	{
		std::string id = std::to_string(GetCurrentProcessId()) + "-" + std::to_string(GetTickCount64());
		std::wstring path = folder + L"\\" + kInstallIdFile;
		bool written;
		{
			std::ofstream out(path + L".new", std::ios::binary | std::ios::trunc);
			out << id;
			written = out.good();
		}
		if (written && Retry([&] { return MoveFileExW((path + L".new").c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE; }))
			return true;
		DeleteFileW((path + L".new").c_str());
		return false;
	}

	// Held by an install from staging to the end of its swap, and by each pass of an uninstall helper: one never
	// works in the folder while the other is halfway. A file beside the install folder, opened by one at a time, so
	// it holds across sign-in sessions (an agent over SSH) and nobody else can take it first (the folder is the
	// user's own). Gone when closed.
	class SetupLock
	{
	public:
		SetupLock()
		{
			std::wstring path = InstallFolder() + L".setup.lock";
			for (int i = 0; i < 600 && !InstallFolder().empty(); i++)	// up to 60 s
			{
				handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
					FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
				if (handle != INVALID_HANDLE_VALUE)
					return;
				if (GetLastError() != ERROR_SHARING_VIOLATION && GetLastError() != ERROR_ACCESS_DENIED)
				{
					SHCreateDirectoryExW(nullptr, FolderOf(path).c_str(), nullptr);	// its parent may not exist yet
				}
				Sleep(100);
			}
		}
		~SetupLock()
		{
			if (handle != INVALID_HANDLE_VALUE)
				CloseHandle(handle);
		}
		SetupLock(const SetupLock&) = delete;
		SetupLock& operator=(const SetupLock&) = delete;
		bool Held() const { return handle != INVALID_HANDLE_VALUE; }

	private:
		HANDLE	handle = INVALID_HANDLE_VALUE;
	};

	// HKCU RunOnce (no admin rights): an uninstall that couldn't finish finishes at the next sign-in. Empty: clear it.
	void SetRunOnce(const std::wstring& command)
	{
		HKEY key = nullptr;
		if (RegCreateKeyExW(HKEY_CURRENT_USER, TargetOf().runOnceKey.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
			return;
		if (command.empty())
			RegDeleteValueW(key, L"AgentResourceBroker.Uninstall");
		else
			RegSetValueExW(key, L"AgentResourceBroker.Uninstall", 0, REG_SZ, (const BYTE*)command.c_str(), (DWORD)((command.size() + 1) * sizeof(wchar_t)));
		RegCloseKey(key);
	}

	std::wstring PathAndStartup(bool startWithWindows, const std::wstring& installed)
	{
		if (!SetPathEntry(true))
			return L"The programs are installed, but your PATH couldn't be changed: add " + InstallFolder() + L" to it yourself.";
		if (!SetRunEntry(startWithWindows, installed))
			return L"Installed, but Start with Windows couldn't be changed: tick it in the tray menu.";
		return L"";
	}
}

std::wstring InstallFolder()
{
	return TargetOf().folder;
}

std::wstring SettingsFolder()
{
	return TargetOf().settings;
}

std::wstring WorkFolder()
{
	return TargetOf().test ? FolderOf(TargetOf().settings) : TempFolder();
}

bool IsInstalledCopy()
{
	return !InstallFolder().empty() && Exists(InstallFolder()) && SameFolder(FolderOf(ThisExe()), InstallFolder());
}

bool DefaultStartWithWindows()
{
	std::wstring command;
	return !Exists(InstallFolder() + L"\\AgentResourceBroker.exe") || ReadRunEntry(command);
}

bool StartsWithWindows()
{
	// Ticked only when the entry starts this exe: one left by a copy elsewhere is changed by ticking it again.
	std::wstring command;
	return ReadRunEntry(command) && _wcsicmp(command.c_str(), RunCommandFor(ThisExe()).c_str()) == 0;
}

bool InstalledStartsWithWindows()
{
	std::wstring command;
	return !InstallFolder().empty() && ReadRunEntry(command)
		&& _wcsicmp(command.c_str(), RunCommandFor(InstallFolder() + L"\\AgentResourceBroker.exe").c_str()) == 0;
}

bool SetStartWithWindows(bool on)
{
	return SetRunEntry(on, ThisExe());
}

bool UninstallPending()
{
	HKEY key = nullptr;
	if (RegOpenKeyExW(HKEY_CURRENT_USER, TargetOf().runOnceKey.c_str(), 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
		return false;
	bool pending = RegQueryValueExW(key, L"AgentResourceBroker.Uninstall", nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
	RegCloseKey(key);
	return pending;
}

bool IsSetupTest()
{
	return TargetOf().test;
}

std::wstring BrokerWindowClass()
{
	// From the pipe's name, which holds the user's SID: two users' brokers on one desktop never share a class.
	std::wstring pipe = PipeName();
	return L"AgentBrokerWindow " + pipe.substr(pipe.find_last_of(L'\\') + 1);
}

bool ShowRunningBroker()
{
	HWND other = FindWindowW(BrokerWindowClass().c_str(), nullptr);
	return other && PostMessageW(other, RegisterWindowMessageW(kShowMessageName), 0, 0);
}

// The process serving a pipe (0 when none answers). Connecting and closing at once: a broker drops a connection that
// sends nothing.
static DWORD PipeServer(const std::wstring& pipe)
{
	for (int attempt = 0; attempt < 3; attempt++)
	{
		HANDLE handle = CreateFileW(pipe.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
		if (handle != INVALID_HANDLE_VALUE)
		{
			ULONG pid = 0;
			GetNamedPipeServerProcessId(handle, &pid);
			CloseHandle(handle);
			return pid;
		}
		if (GetLastError() != ERROR_PIPE_BUSY || !WaitNamedPipeW(pipe.c_str(), 1000))
			return 0;
	}
	return 0;
}

// The broker window of that very process: never another broker's (another user's on this desktop, or the owner's
// while the tests run).
static HWND WindowOf(DWORD pid, const std::wstring& windowClass)
{
	struct Search { DWORD pid; const std::wstring* windowClass; HWND found; } search{ pid, &windowClass, nullptr };
	EnumWindows([](HWND window, LPARAM data) -> BOOL
	{
		auto* s = (Search*)data;
		DWORD owner = 0;
		wchar_t name[256] = {};
		GetWindowThreadProcessId(window, &owner);
		if (owner == s->pid && GetClassNameW(window, name, ARRAYSIZE(name)) && *s->windowClass == name)
		{
			s->found = window;
			return FALSE;
		}
		return TRUE;
	}, (LPARAM)&search);
	return search.found;
}

// Asks the broker serving pipe to exit and waits until its pipe is gone. legacy: a 1.0 broker, which knows no exit
// message; WM_ENDSESSION (Windows signing out) makes it save and exit the same way. One without a window here (run
// with --no-dialog, or another user's on this PC) can't be asked: false, or for a 1.0 one true (it isn't this user's
// broker of today, and leaving it alone is all that can be done).
static bool ExitBroker(const std::wstring& pipe, const std::wstring& windowClass, bool legacy)
{
	if (PipeGone(pipe))
		return true;
	DWORD pid = PipeServer(pipe);
	// A broker opens its pipe before its window: one that has just started gets a moment to make it.
	HWND other = nullptr;
	for (int i = 0; i < 30 && pid && !(other = WindowOf(pid, windowClass)); i++)
		Sleep(100);
	if (!other)
		return legacy;
	if (legacy)
		PostMessageW(other, WM_ENDSESSION, TRUE, 0);
	else
		PostMessageW(other, RegisterWindowMessageW(kExitMessageName), 0, 0);
	// It exits at once, even with one of its boxes open, but saves its state and stops its sampler first.
	for (int i = 0; i < 200; i++)	// up to 20 s
	{
		if (PipeGone(pipe))
			return true;
		Sleep(100);
	}
	return false;
}

bool ExitRunningBroker()
{
	// Tests on the owner's pipe would close the owner's broker.
	if (TargetOf().test && _wcsicmp(PipeName().c_str(), DefaultPipeName().c_str()) == 0)
		return false;
	// Brokers up to 1.0 served one fixed pipe for everyone, with a fixed window class. Updating from one: ask it to
	// exit too, or it would keep running beside the new one. (The tests point it at a 1.0 broker of their own.)
	std::wstring legacyPipe = TargetOf().test ? Environment(L"AGENT_BROKER_LEGACY_PIPE") : std::wstring(kDefaultPipeName);
	if (!legacyPipe.empty() && legacyPipe.rfind(L"\\\\.\\pipe\\", 0) != 0)
		legacyPipe = L"\\\\.\\pipe\\" + legacyPipe;
	if (!legacyPipe.empty() && !ExitBroker(legacyPipe, L"AgentBrokerWindow", true))
		return false;
	return ExitBroker(PipeName(), BrokerWindowClass(), false);
}

std::wstring Install(bool startWithWindows)
{
	std::wstring from = FolderOf(ThisExe()), to = InstallFolder();
	if (to.empty())
		return L"Windows didn't say where your programs go, so nothing was installed.";
	std::wstring installed = to + L"\\AgentResourceBroker.exe";
	// Run on the installed copy itself (PATH finds it): nothing to copy, and the running broker stays.
	if (IsInstalledCopy())
		return PathAndStartup(startWithWindows, installed);

	// The broker installed is this very exe (a download may be named "AgentResourceBroker (1).exe"); AgentLease is
	// the one next to it.
	auto sourceOf = [&](const wchar_t* program)
	{
		return std::wstring(program) == kPrograms[0] ? ThisExe() : from + L"\\" + program;
	};
	if (!Exists(sourceOf(kPrograms[1])))
		return std::wstring(kPrograms[1]) + L" isn't next to this program, so it can't be installed from here.";
	SetupLock lock;		// no uninstall helper works in the folder until this install is done
	if (!lock.Held())
		return L"Another install or uninstall is still at work. Try again in a minute.";
	int made = SHCreateDirectoryExW(nullptr, to.c_str(), nullptr);	// under the lock: a helper's last pass removes it
	if (made != ERROR_SUCCESS && made != ERROR_ALREADY_EXISTS && made != ERROR_FILE_EXISTS)
		return L"Couldn't create " + to + L".";
	DeleteSetAside(to);

	// Stage both programs beside the old ones: nothing running is touched until both copies are in place.
	auto dropStaged = [&]
	{
		for (const wchar_t* program : kPrograms)
			DeleteFileW((to + L"\\" + program + L".new").c_str());
	};
	for (const wchar_t* program : kPrograms)
	{
		std::wstring source = sourceOf(program), staged = to + L"\\" + program + L".new";
		if (!Retry([&] { return CopyFileW(source.c_str(), staged.c_str(), FALSE) != FALSE; }))
		{
			dropStaged();
			return std::wstring(L"Couldn't copy ") + program + L" to " + to + L"; nothing was changed.";
		}
	}

	// An installed broker that runs is replaced: ask it to exit first (it keeps its leases in its state file).
	if (!ExitRunningBroker())
	{
		dropStaged();
		return L"The broker that's running didn't exit, so nothing was changed. Exit it (from its tray icon, or end it "
			L"if it runs without one), then install again.";
	}
	// A new install.id before any program changes: an uninstall helper still waiting then leaves this folder alone.
	if (!WriteInstallId(to))
	{
		dropStaged();
		StartInstalledBroker();
		return L"Couldn't write to " + to + L", so nothing was changed. Try again in a moment.";
	}

	// Swap: each old program is renamed aside (a running AgentLease can be renamed, not overwritten), then the new one
	// takes its name. A failed swap puts the old ones back.
	struct Swapped { std::wstring target, aside; bool hadOld; };
	std::vector<Swapped> done;
	std::wstring suffix = L".old-" + std::to_wstring(GetTickCount64());
	bool failed = false, restored = true;
	for (const wchar_t* program : kPrograms)
	{
		Swapped swap{ to + L"\\" + program, to + L"\\" + program + suffix, false };
		swap.hadOld = Exists(swap.target);
		if (swap.hadOld && !Retry([&] { return MoveFileExW(swap.target.c_str(), swap.aside.c_str(), 0) != FALSE; }))
		{
			failed = true;
			break;
		}
		if (!Retry([&] { return MoveFileExW((swap.target + L".new").c_str(), swap.target.c_str(), 0) != FALSE; }))
		{
			if (swap.hadOld)
				restored = Retry([&] { return MoveFileExW(swap.aside.c_str(), swap.target.c_str(), 0) != FALSE; }) && restored;
			failed = true;
			break;
		}
		done.push_back(swap);
	}
	if (failed)
	{
		for (auto it = done.rbegin(); it != done.rend(); ++it)
		{
			if (it->hadOld)
				restored = Retry([&] { return MoveFileExW(it->target.c_str(), (it->target + L".new").c_str(), MOVEFILE_REPLACE_EXISTING) != FALSE; })
					&& Retry([&] { return MoveFileExW(it->aside.c_str(), it->target.c_str(), 0) != FALSE; }) && restored;
		}
		dropStaged();
		if (Exists(installed))
			StartInstalledBroker();		// the old one, as it was
		if (!restored)
			return L"The update failed halfway and the old programs couldn't all be put back. Run the installer again.";
		return L"Couldn't put the new programs in " + to + L"; the old ones are kept. Try again in a moment.";
	}
	DeleteSetAside(to);
	// An uninstall left for the next sign-in is over: this install replaced it. (Only now, once it has: a failed
	// install leaves it to finish. Its install.id check would stop it anyway.)
	SetRunOnce(L"");

	std::wstring problem = PathAndStartup(startWithWindows, installed);
	StartInstalledBroker();
	return problem;
}

std::wstring Uninstall(bool keepSettings, bool fromThisBroker, std::wstring* note)
{
	std::wstring folder = InstallFolder(), settings = SettingsFolder();
	if (folder.empty())
		return L"Windows didn't say where your programs are, so nothing was removed.";
	if (!fromThisBroker && !ExitRunningBroker())
		return L"The broker that's running didn't exit, so nothing was removed. Exit it (from its tray icon, or end it "
			L"if it runs without one), then uninstall again.";
	// The install this removes, named before anything changes (and before a reinstall could replace it).
	std::optional<std::wstring> installId;
	if (!Retry([&] { return (installId = ReadInstallId(folder)).has_value(); }))
		return L"The broker's folder couldn't be read just now, so nothing was removed. Try again in a moment.";
	if (!SetPathEntry(false))
		return L"Your PATH couldn't be changed; nothing was removed.";
	// Only an entry that starts the installed copy: one for a portable copy elsewhere is the owner's own.
	std::wstring command;
	if (ReadRunEntry(command) && _wcsicmp(command.c_str(), RunCommandFor(folder + L"\\AgentResourceBroker.exe").c_str()) == 0
		&& !SetRunEntry(false, folder))
		return L"The Start with Windows entry couldn't be removed; nothing else was removed.";

	// A running program can't delete itself: a copy of this exe, in a folder of its own under %TEMP%, finishes the
	// job (FinishUninstall) once this process has ended. No cmd script: a path is never parsed by a shell (a user
	// name may hold % or !). It waits on a handle to this process handed down to it, not on a process ID that
	// Windows could give to another program in the meantime.
	std::wstring temp = WorkFolder();
	std::wstring unremoved = L"PATH and Start with Windows are undone, but the programs couldn't be removed: delete " + folder + L" yourself.";
	if (temp.empty())
		return unremoved;
	std::wstring helperFolder = temp + L"\\" + kUninstallFolderPrefix + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
	std::wstring helper = helperFolder + L"\\AgentResourceBroker.exe";
	HANDLE self = nullptr;
	if (!CreateDirectoryW(helperFolder.c_str(), nullptr) || !CopyFileW(ThisExe().c_str(), helper.c_str(), FALSE)
		|| !DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &self, SYNCHRONIZE, TRUE, 0))
		return unremoved;
	// The install it removes, named now (before this broker exits and a reinstall could replace it).
	std::wstring args = L"--finish-uninstall " + std::to_wstring((unsigned long long)(uintptr_t)self) + L" --install-id "
		+ InstallIdArgument(*installId) + (keepSettings ? L"" : L" --remove-settings");
	bool started = StartHidden(helper, args, self);
	CloseHandle(self);
	if (!started)
		return unremoved;
	if (note && (InUse(folder + L"\\AgentLease.exe") || AnySetAsideInUse(folder)))
		*note = L"An agent's AgentLease is still running: its file is removed when that work ends (at the latest at your next sign-in).";
	return L"";
}

int FinishUninstall(unsigned long long waitHandle, const std::wstring& installId, bool removeSettings)
{
	std::wstring folder = InstallFolder(), settings = SettingsFolder();
	if (folder.empty())
		return 1;
	// The broker saves its state as it exits: wait for it (however long its last box stays open), so the settings
	// can't be written back after they're gone.
	if (waitHandle)
	{
		HANDLE process = (HANDLE)(uintptr_t)waitHandle;
		DWORD waited = WaitForSingleObject(process, INFINITE);
		CloseHandle(process);
		if (waited != WAIT_OBJECT_0)
			return 1;	// not a handle it can wait on: the broker may still run, so touch nothing
	}
	if (removeSettings && !settings.empty())
	{
		for (const wchar_t* file : kSettingsFiles)
			DeleteFileW((settings + L"\\" + file).c_str());
		RemoveDirectoryW(settings.c_str());		// only when that left it empty
	}
	// Only the broker's own files; the folder goes only when that leaves it empty. An AgentLease an agent still runs
	// can't be deleted: keep trying for 10 minutes, then hand the rest to the next sign-in. Installed again meanwhile
	// (install.id changed): those files are the new install's, so stop. (Not by file times: a file renamed into a
	// name just freed takes over that name's creation time.)
	for (int i = 0; i < 300; i++)
	{
		{
			SetupLock lock;
			auto current = lock.Held() ? ReadInstallId(folder) : std::nullopt;
			if (current)	// else an install holds the folder, or install.id can't be read now: the next pass tries again
			{
				if (*current != installId)
				{
					DeleteHelperLater();	// installed again: nothing of the old install is left to remove
					return 0;
				}
				if (RemoveOwnFiles(folder))
				{
					SetRunOnce(L"");
					DeleteHelperLater();
					return 0;
				}
				if (i == 299)	// the last pass: the next sign-in finishes, for this very install (checked again then)
				{
					SetRunOnce(L"\"" + ThisExe() + L"\" --finish-uninstall 0 --install-id " + InstallIdArgument(installId));
					return 1;
				}
			}
		}
		Sleep(2000);
	}
	// The last pass couldn't look (the folder was busy): hand over to the next sign-in all the same, under the lock
	// and only while it's still this install (an install in between cleared the hand-off and must keep it cleared).
	SetupLock lock;
	auto current = lock.Held() ? ReadInstallId(folder) : std::nullopt;
	if (!current || *current == installId)
		SetRunOnce(L"\"" + ThisExe() + L"\" --finish-uninstall 0 --install-id " + InstallIdArgument(installId));
	else
		DeleteHelperLater();	// installed again: nothing left to hand over
	return 1;
}

StartChoice AskInstallOrPortable(bool& startWithWindows)
{
	std::wstring where = L"Installs for you only, in " + InstallFolder() + L", and adds AgentLease to your PATH. No admin rights; "
		L"nothing else on the PC changes.";
	TASKDIALOG_BUTTON buttons[] =
	{
		{ 100, L"Install\n" },
		{ 101, L"Run portable\nRuns from here this time. Only its settings are saved." },
	};
	std::wstring install = L"Install\n" + where;
	buttons[0].pszButtonText = install.c_str();
	TASKDIALOGCONFIG config{ sizeof(config) };
	config.dwFlags = TDF_USE_COMMAND_LINKS | TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
	if (startWithWindows)
		config.dwFlags |= TDF_VERIFICATION_FLAG_CHECKED;
	config.hInstance = GetModuleHandleW(nullptr);
	config.pszWindowTitle = L"Agent Resource Broker";
	config.pszMainIcon = MAKEINTRESOURCEW(1);	// kAppIcon
	config.pszMainInstruction = L"Install the broker, or run it portable?";
	config.pButtons = buttons;
	config.cButtons = ARRAYSIZE(buttons);
	config.dwCommonButtons = TDCBF_CANCEL_BUTTON;
	config.pszVerificationText = L"Start with Windows";
	int chosen = 0;
	BOOL checked = startWithWindows;
	if (FAILED(TaskDialogIndirect(&config, &chosen, nullptr, &checked)))
		return StartChoice::Portable;
	startWithWindows = checked != FALSE;
	return chosen == 100 ? StartChoice::Install : chosen == 101 ? StartChoice::Portable : StartChoice::Cancel;
}
