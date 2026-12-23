#include "WinSystem.h"
#include <windows.h>
#include <tlhelp32.h>
#include <winternl.h>
#include <ctime>
#include <unordered_map>
#include <vector>

std::string Utf8(const std::wstring& text)
{
	if (text.empty())
		return {};
	int length = WideCharToMultiByte(CP_UTF8, 0, text.data(), (int)text.size(), nullptr, 0, nullptr, nullptr);
	std::string out(length, '\0');
	WideCharToMultiByte(CP_UTF8, 0, text.data(), (int)text.size(), out.data(), length, nullptr, nullptr);
	return out;
}

std::wstring Wide(const std::string& text)
{
	if (text.empty())
		return {};
	int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), (int)text.size(), nullptr, 0);
	std::wstring out(length, L'\0');
	MultiByteToWideChar(CP_UTF8, 0, text.data(), (int)text.size(), out.data(), length);
	return out;
}

namespace
{
	struct Handle
	{
		HANDLE value = nullptr;
		explicit Handle(HANDLE handle) : value(handle == INVALID_HANDLE_VALUE ? nullptr : handle) {}
		~Handle() { if (value) CloseHandle(value); }
		Handle(const Handle&) = delete;
		Handle& operator=(const Handle&) = delete;
		explicit operator bool() const { return value != nullptr; }
	};

	struct ProcessEntry
	{
		uint32_t		parentPid = 0;
		std::wstring	exeName;	// lower case
	};

	uint64_t StartTimeOf(HANDLE process)
	{
		FILETIME created, exited, kernel, user;
		if (!GetProcessTimes(process, &created, &exited, &kernel, &user))
			return 0;
		return ((uint64_t)created.dwHighDateTime << 32) | created.dwLowDateTime;
	}

	uint64_t StartTimeOf(uint32_t pid)
	{
		Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
		return process ? StartTimeOf(process.value) : 0;
	}

	std::wstring Lower(std::wstring text)
	{
		for (wchar_t& c : text)
			c = (wchar_t)towlower(c);
		return text;
	}

	std::wstring CommandLineOf(uint32_t pid)
	{
		using QueryFn = NTSTATUS(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
		static QueryFn query = (QueryFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess");
		constexpr ULONG kProcessCommandLineInformation = 60;	// Windows 8.1+
		if (!query)
			return {};
		Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
		if (!process)
			return {};
		ULONG needed = 0;
		query(process.value, kProcessCommandLineInformation, nullptr, 0, &needed);
		if (needed == 0 || needed > 1 << 20)
			return {};
		std::vector<BYTE> buffer(needed);
		if (query(process.value, kProcessCommandLineInformation, buffer.data(), needed, &needed) < 0)
			return {};
		const UNICODE_STRING* line = (const UNICODE_STRING*)buffer.data();
		return std::wstring(line->Buffer, line->Length / sizeof(wchar_t));
	}

	// Claude Code runs as its own claude.exe, or as a Node/Bun script with "claude" in its command line.
	// Acceptance test 1 checks this from Git Bash, the main session and a helper.
	bool IsClaudeCode(uint32_t pid, const std::wstring& exeName)
	{
		if (exeName == L"claude.exe")
			return true;
		if (exeName == L"node.exe" || exeName == L"bun.exe")
			return Lower(CommandLineOf(pid)).find(L"claude") != std::wstring::npos;
		return false;
	}
}

std::optional<ProcessKey> WinSystem::FindHolder(uint32_t callerPid)
{
	std::unordered_map<uint32_t, ProcessEntry> processes;
	{
		Handle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
		if (!snapshot)
			return std::nullopt;
		PROCESSENTRY32W entry{ sizeof(entry) };
		for (BOOL ok = Process32FirstW(snapshot.value, &entry); ok; ok = Process32NextW(snapshot.value, &entry))
			processes[entry.th32ProcessID] = { entry.th32ParentProcessID, Lower(entry.szExeFile) };
	}

	uint32_t pid = callerPid;
	uint64_t startTime = StartTimeOf(pid);
	for (int depth = 0; depth < 32 && startTime; depth++)
	{
		auto it = processes.find(pid);
		if (it == processes.end())
			break;
		if (IsClaudeCode(pid, it->second.exeName))
			return ProcessKey{ pid, startTime };

		// A parent ID can point at a newer process that reused the ID after the real parent exited.
		uint32_t parentPid = it->second.parentPid;
		uint64_t parentStart = StartTimeOf(parentPid);
		if (parentPid == 0 || parentPid == pid || !parentStart || parentStart > startTime)
			break;
		pid = parentPid;
		startTime = parentStart;
	}
	return std::nullopt;
}

bool WinSystem::IsAlive(const ProcessKey& process)
{
	Handle handle(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process.pid));
	if (!handle)
		return false;
	DWORD exitCode = 0;
	if (!GetExitCodeProcess(handle.value, &exitCode) || exitCode != STILL_ACTIVE)
		return false;
	return StartTimeOf(handle.value) == process.startTime;
}

WinSystem::WinSystem(const std::wstring& jobPrefix, std::function<void()> onChange)
	: jobs(jobPrefix, onChange), docker(onChange)
{
}

std::string WinSystem::AttachToJob(int64_t leaseId, uint32_t pid)
{
	return jobs.Attach(leaseId, pid);
}

void WinSystem::CloseJob(int64_t leaseId)
{
	jobs.Close(leaseId);
}

bool WinSystem::SuspendProcesses(const std::vector<ProcessKey>& processes, bool suspend)
{
	using SuspendFn = NTSTATUS(NTAPI*)(HANDLE);
	static SuspendFn suspendProcess = (SuspendFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSuspendProcess");
	static SuspendFn resumeProcess = (SuspendFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtResumeProcess");
	SuspendFn call = suspend ? suspendProcess : resumeProcess;
	if (!call)
		return false;
	bool ok = true;
	for (const ProcessKey& key : processes)
	{
		Handle process(OpenProcess(PROCESS_SUSPEND_RESUME | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, key.pid));
		if (!process || StartTimeOf(process.value) != key.startTime)
		{
			ok = false;
			continue;
		}
		ok = call(process.value) >= 0 && ok;
	}
	return ok;
}

bool WinSystem::EndProcesses(int64_t leaseId, const std::vector<ProcessKey>& processes)
{
	bool ok = jobs.Terminate(leaseId);
	for (const ProcessKey& key : processes)
	{
		Handle process(OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, key.pid));
		if (process && StartTimeOf(process.value) == key.startTime)
			ok = TerminateProcess(process.value, 1) || ok;
	}
	return ok || processes.empty();
}

bool WinSystem::PauseCompose(const std::string& project, bool pause)
{
	return docker.Pause(project, pause);
}

void WinSystem::WatchCompose(const std::set<std::string>& projects)
{
	docker.Watch(projects);
}

MachineSample WinSystem::Sample(bool gpuDetail)
{
	MachineSample sample = sampler.Take(gpuDetail);
	std::map<uint32_t, ProcessKey> keys;
	for (const ProcessSample& process : sample.processes)
		keys[process.key.pid] = process.key;
	for (const auto& job : jobs.Members())
	{
		std::vector<ProcessKey>& members = sample.jobs[job.first];
		for (uint32_t pid : job.second)
		{
			auto it = keys.find(pid);
			if (it != keys.end())
				members.push_back(it->second);
		}
	}
	sample.compose = docker.Read();
	return sample;
}

uint64_t WinSystem::NowTicks()
{
	FILETIME now;
	GetSystemTimeAsFileTime(&now);
	return ((uint64_t)now.dwHighDateTime << 32) | now.dwLowDateTime;
}

int64_t WinSystem::Now()
{
	return (int64_t)time(nullptr);
}

std::string WinSystem::FormatClock(int64_t unixTime)
{
	time_t value = (time_t)unixTime;
	tm local{};
	localtime_s(&local, &value);
	char buffer[16];
	strftime(buffer, sizeof(buffer), "%H:%M", &local);
	return buffer;
}
