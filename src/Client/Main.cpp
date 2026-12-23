// AgentLease.exe: sends one request to the broker, prints the reply, exits.
// It keeps no state; the broker works out who is calling from this process.

#include "../Core/Format.h"
#include "../Core/Json.h"
#include "../Platform/Pipe.h"
#include "../Platform/WinSystem.h"
#include <windows.h>
#include <cstdio>
#include <map>
#include <set>
#include <string>

// Exit codes
enum : int
{
	kExitOk			= 0,	// granted, released, listed
	kExitRefused	= 1,
	kExitExists		= 2,
	kExitGone		= 3,
	kExitError		= 4,	// bad arguments or a bad request
	kExitNoBroker	= 5,
};

static const char* const kUsage =
	"AgentLease: ask the agent resource broker before heavy work.\n"
	"\n"
	"  AgentLease acquire --name P/S[/T] --ram 3G --cpu 4 --gpu 0 --vram 0 --for 15m [--what TEXT] [--req ID]\n"
	"                     [--compose STACK] [--wait]\n"
	"  AgentLease run     --lease N -- COMMAND [ARGS...]\n"
	"  AgentLease reclaim --name P/S[/T] --lease N [--ram ..] [--cpu ..] [--gpu ..] [--vram ..] [--for ..] [--req ID]\n"
	"  AgentLease release --lease N\n"
	"  AgentLease renew   --lease N\n"
	"  AgentLease mine    --project P\n"
	"  AgentLease status\n"
	"\n"
	"  Sizes: 3G, 512M (a bare number is GB). --cpu is cores, --gpu a percent of the GPU (0 if none).\n"
	"  Durations: 15m, 2h, 90s, 1h30m. --wait queues a refused request and returns when it's granted.\n"
	"  run starts the command inside the lease, so the broker tracks exactly its processes; it returns the\n"
	"  command's own exit code. Add --json to print the raw reply.\n"
	"  Exit codes: 0 ok, 1 refused, 2 exists, 3 gone, 4 error, 5 broker not running.\n";

static int Fail(const std::string& text)
{
	printf("error     %s\n", text.c_str());
	return kExitError;
}

static int ExitCodeOf(const std::string& status)
{
	if (status == "granted" || status == "ok")	return kExitOk;
	if (status == "refused")					return kExitRefused;
	if (status == "exists")						return kExitExists;
	if (status == "gone")						return kExitGone;
	return kExitError;
}

// Sends a request, prints every reply ("queued" first for --wait), returns the final status.
static int Send(const Json& request, bool rawJson, Json* finalReply = nullptr)
{
	std::string error, status = "error";
	bool unreadable = false;
	bool ok = CallBroker(PipeName(), request.Dump(), [&](const std::string& text)
	{
		auto reply = Json::Parse(text);
		if (!reply)
		{
			unreadable = true;
			return false;
		}
		printf("%s\n", rawJson ? text.c_str() : (*reply)["text"].AsString().c_str());
		fflush(stdout);
		status = (*reply)["status"].AsString();
		if (finalReply)
			*finalReply = *reply;
		return status == "queued";
	}, error);
	if (!ok)
	{
		printf("error     %s\n", error.c_str());
		return kExitNoBroker;
	}
	if (unreadable)
		return Fail("the broker sent an unreadable reply.");
	return ExitCodeOf(status);
}

// Windows command-line quoting for one argument
static std::wstring Quote(const std::wstring& arg)
{
	if (!arg.empty() && arg.find_first_of(L" \t\"") == std::wstring::npos)
		return arg;
	std::wstring out = L"\"";
	size_t slashes = 0;
	for (wchar_t c : arg)
	{
		if (c == L'\\')
		{
			slashes++;
			continue;
		}
		if (c == L'"')
			out.append(slashes * 2 + 1, L'\\');
		else
			out.append(slashes, L'\\');
		slashes = 0;
		out += c;
	}
	out.append(slashes * 2, L'\\');
	return out + L"\"";
}

// run: start the command suspended, have the broker put it in the lease's job, then let it go and wait for it.
static int Run(int64_t leaseId, int argc, wchar_t** argv, int first)
{
	if (first >= argc)
		return Fail("say the command after --, e.g. AgentLease run --lease 41 -- cmake --build build");
	std::wstring commandLine;
	for (int i = first; i < argc; i++)
		commandLine += (i > first ? L" " : L"") + Quote(argv[i]);

	STARTUPINFOW startup{ sizeof(startup) };
	PROCESS_INFORMATION process{};
	if (!CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, TRUE, CREATE_SUSPENDED, nullptr, nullptr, &startup, &process))
		return Fail("can't start " + Utf8(argv[first]) + " (error " + std::to_string(GetLastError()) + ").");

	Json request = Json::Object();
	request.Set("cmd", "attach");
	request.Set("lease", leaseId);
	request.Set("pid", (int64_t)process.dwProcessId);
	Json reply;
	std::string error, status;
	bool ok = CallBroker(PipeName(), request.Dump(), [&](const std::string& text)
	{
		if (auto parsed = Json::Parse(text))
			reply = *parsed;
		return false;
	}, error);
	status = reply["status"].AsString();
	if (!ok || status != "ok")
	{
		TerminateProcess(process.hProcess, 1);
		CloseHandle(process.hThread);
		CloseHandle(process.hProcess);
		if (!ok)
		{
			printf("error     %s\n", error.c_str());
			return kExitNoBroker;
		}
		printf("%s\n", reply["text"].AsString().c_str());
		return ExitCodeOf(status);
	}

	ResumeThread(process.hThread);
	CloseHandle(process.hThread);
	WaitForSingleObject(process.hProcess, INFINITE);
	DWORD code = 1;
	GetExitCodeProcess(process.hProcess, &code);
	CloseHandle(process.hProcess);
	return (int)code;
}

int wmain(int argc, wchar_t** argv)
{
	SetConsoleOutputCP(CP_UTF8);
	if (argc < 2 || std::wstring(argv[1]) == L"--help" || std::wstring(argv[1]) == L"-h" || std::wstring(argv[1]) == L"help")
	{
		printf("%s", kUsage);
		return argc < 2 ? kExitError : kExitOk;
	}

	std::string cmd = ToLower(Utf8(argv[1]));

	// Owner commands, accepted only by a broker started with --test: owner game on|off, owner release N,
	// owner grant TICKET, owner suspend N on|off, owner end N, owner self.
	if (cmd == "owner")
	{
		if (argc < 3)
			return Fail("owner needs a command.");
		std::string what = ToLower(Utf8(argv[2]));
		std::string value = argc > 3 ? Utf8(argv[3]) : "";
		std::string flag = argc > 4 ? ToLower(Utf8(argv[4])) : "";
		Json request = Json::Object();
		request.Set("cmd", "owner-" + what);
		if (what == "game")
			request.Set("on", ToLower(value) == "on");
		else if (what == "grant")
			request.Set("ticket", (int64_t)atoll(value.c_str()));
		else if (what != "self")
			request.Set("lease", (int64_t)atoll(value.c_str()));
		if (what == "suspend")
			request.Set("on", flag != "off");
		return Send(request, false);
	}

	static const std::map<std::string, std::set<std::string>> kFlags =
	{
		{ "acquire",	{ "name", "req", "ram", "cpu", "gpu", "vram", "for", "what", "compose", "wait" } },
		{ "reclaim",	{ "name", "lease", "req", "ram", "cpu", "gpu", "vram", "for" } },
		{ "release",	{ "lease" } },
		{ "renew",		{ "lease" } },
		{ "run",		{ "lease" } },
		{ "mine",		{ "project" } },
		{ "status",		{} },
	};
	static const std::set<std::string> kSwitches = { "wait", "json" };
	auto flags = kFlags.find(cmd);
	if (flags == kFlags.end())
		return Fail("unknown command \"" + cmd + "\". Run AgentLease --help.");

	bool rawJson = false;
	int commandAt = argc;
	std::map<std::string, std::string> values;
	for (int i = 2; i < argc; i++)
	{
		std::string arg = Utf8(argv[i]);
		if (arg == "--" && cmd == "run")
		{
			commandAt = i + 1;
			break;
		}
		if (arg.rfind("--", 0) != 0)
			return Fail("unexpected \"" + arg + "\". Run AgentLease --help.");
		std::string key = arg.substr(2);
		std::string value;
		size_t equals = key.find('=');
		if (equals != std::string::npos)
		{
			value = key.substr(equals + 1);
			key = key.substr(0, equals);
		}
		else if (kSwitches.count(key))
			value = "1";
		else if (i + 1 < argc)
			value = Utf8(argv[++i]);
		else
			return Fail("--" + key + " needs a value.");
		if (key == "json")
		{
			rawJson = true;
			continue;
		}
		if (!flags->second.count(key))
			return Fail("--" + key + " doesn't apply to " + cmd + ". Run AgentLease --help.");
		values[key] = value;
	}

	Json request = Json::Object();
	request.Set("cmd", cmd);
	for (const auto& [key, value] : values)
	{
		if (key == "ram" || key == "vram")
		{
			auto bytes = ParseSize(value);
			if (!bytes)
				return Fail("--" + key + " \"" + value + "\" isn't a size; use e.g. 3G or 512M.");
			request.Set(key, *bytes);
		}
		else if (key == "cpu")
		{
			char* end = nullptr;
			double cores = strtod(value.c_str(), &end);
			if (value.empty() || *end || cores < 0)
				return Fail("--cpu \"" + value + "\" isn't a number of cores.");
			request.Set(key, cores);
		}
		else if (key == "gpu")
		{
			std::string number = value;
			if (!number.empty() && number.back() == '%')
				number.pop_back();
			char* end = nullptr;
			double percent = strtod(number.c_str(), &end);
			if (number.empty() || *end || percent < 0 || percent > 100)
				return Fail("--gpu \"" + value + "\" isn't a percent from 0 to 100.");
			request.Set(key, percent);
		}
		else if (key == "for")
		{
			auto seconds = ParseDuration(value);
			if (!seconds)
				return Fail("--for \"" + value + "\" isn't a duration; use e.g. 15m or 2h.");
			request.Set("forSeconds", *seconds);
		}
		else if (key == "lease")
		{
			char* end = nullptr;
			long long id = strtoll(value.c_str(), &end, 10);
			if (value.empty() || *end || id <= 0)
				return Fail("--lease \"" + value + "\" isn't a lease ID.");
			request.Set(key, (int64_t)id);
		}
		else if (key == "wait")
			request.Set(key, true);
		else
			request.Set(key, value);
	}

	if (cmd == "run")
	{
		if (!request.Has("lease"))
			return Fail("say which lease, e.g. AgentLease run --lease 41 -- cmake --build build");
		return Run(request["lease"].AsInt(), argc, argv, commandAt);
	}
	return Send(request, rawJson);
}
