#include "Broker.h"
#include "../Core/Format.h"
#include "../Core/Protocol.h"
#include "../Platform/Pipe.h"
#include <psapi.h>
#include <cstdio>
#include <fstream>
#include <sstream>

static std::optional<Json> ReadJsonFile(const std::wstring& path)
{
	std::ifstream file(path, std::ios::binary);
	if (!file)
		return std::nullopt;
	std::stringstream text;
	text << file.rdbuf();
	return Json::Parse(text.str());
}

// Write a temp file and swap it in, so a crash mid-write keeps the old file.
static bool WriteTextFile(const std::wstring& path, const std::string& text)
{
	std::wstring tempPath = path + L".tmp";
	{
		std::ofstream file(tempPath, std::ios::binary | std::ios::trunc);
		file << text;
		if (!file)
			return false;
	}
	return MoveFileExW(tempPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

static std::wstring JobPrefix(const std::wstring& pipeName)
{
	size_t slash = pipeName.find_last_of(L'\\');
	std::wstring name = slash == std::wstring::npos ? pipeName : pipeName.substr(slash + 1);
	return L"AgentResourceBroker." + name;
}

Broker::Broker(Options options)
	: options(std::move(options)),
	system(JobPrefix(this->options.pipeName), [this] { Wake(); }),
	book(system, system)
{
}

Broker::~Broker()
{
	Stop();
}

void Broker::Start()
{
	saver = std::thread(&Broker::SaveLoop, this);
	std::lock_guard<std::mutex> guard(lock);
	double cores = (double)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
	auto configJson = ReadJsonFile(options.configPath);
	book.SetConfig(configJson ? Config::Load(*configJson, cores) : Config::Defaults(cores));
	if (!configJson)
		SaveConfig();
	savedConfig = book.ConfigRevision();

	if (auto state = ReadJsonFile(options.statePath))
	{
		if (!book.Load(*state))
			printf("state file %s is unreadable; starting empty\n", Utf8(options.statePath).c_str());
		for (int64_t id : book.JobLeaseIds())
			if (!system.ReopenJob(id))
				printf("lease %lld: its job is gone (its work ended while the broker was down)\n", (long long)id);
	}
	savedRevision = book.Revision();
	book.Observe(system.Sample(book.WantsGpuDetail()));
	AfterChange();
	sampler = std::thread(&Broker::SampleLoop, this);
}

void Broker::Stop()
{
	// Once stopping, no sample is applied and no request is answered, so nothing changes after the saver's last write.
	{
		std::lock_guard<std::mutex> guard(lock);
		stopping = true;
	}
	Wake();
	if (sampler.joinable())
		sampler.join();
	{
		std::lock_guard<std::mutex> guard(saveLock);
		saveWake.notify_one();
	}
	if (saver.joinable())
		saver.join();	// writes what is still pending first
}

void Broker::Wake()
{
	wakeSampler = true;
	changed.notify_all();
}

void Broker::SampleLoop()
{
	while (!stopping)
	{
		bool gpuDetail;
		{
			std::unique_lock<std::mutex> guard(lock);
			auto interval = std::chrono::seconds(book.GetConfig().timings.sample);
			changed.wait_for(guard, interval, [this] { return wakeSampler || stopping; });
			wakeSampler = false;
			gpuDetail = book.WantsGpuDetail() || dialogVisible;
		}
		if (stopping)
			return;
		ULONGLONG started = GetTickCount64();
		MachineSample sample = system.Sample(gpuDetail);	// outside the lock: requests aren't held up by it
		ULONGLONG sampled = GetTickCount64();
		std::lock_guard<std::mutex> guard(lock);
		if (stopping)
			return;	// a sample taken while the broker was told to stop: not applied (the saver may be done)
		ULONGLONG locked = GetTickCount64();
		book.Observe(sample);
		AfterChange();
		ULONGLONG done = GetTickCount64();
		if (done - started > 2000)
			printf("slow sample: taking it %llu ms, waiting for the lock %llu ms, applying it %llu ms\n",
				sampled - started, locked - sampled, done - locked);
	}
}

void Broker::AfterChange()
{
	if (book.Revision() != savedRevision)
		SaveState();
	if (book.ConfigRevision() != savedConfig)
		SaveConfig();

	const auto& log = book.Log();
	uint64_t total = book.LogTotal();
	uint64_t first = total - log.size();
	for (uint64_t line = std::max<uint64_t>(printedLog, first); line < total; line++)
		printf("%s\n", log[(size_t)(line - first)].c_str());
	printedLog = (size_t)total;
	fflush(stdout);
	changed.notify_all();
}

// Under the lock: only the text is made here; SaveLoop writes it.
void Broker::SaveState()
{
	std::string text = book.Save().Dump();
	savedRevision = book.Revision();
	std::lock_guard<std::mutex> guard(saveLock);
	pendingState = std::move(text);
	saveWake.notify_one();
}

void Broker::SaveConfig()
{
	std::string text = book.GetConfig().Save().Dump();
	savedConfig = book.ConfigRevision();
	std::lock_guard<std::mutex> guard(saveLock);
	pendingConfig = std::move(text);
	saveWake.notify_one();
}

void Broker::SaveLoop()
{
	std::unique_lock<std::mutex> guard(saveLock);
	for (;;)
	{
		saveWake.wait(guard, [this] { return stopping || !pendingState.empty() || !pendingConfig.empty(); });
		std::string state, config;
		state.swap(pendingState);
		config.swap(pendingConfig);
		if (state.empty() && config.empty() && stopping)
			return;
		guard.unlock();
		auto write = [](const std::wstring& path, const std::string& text)
		{
			if (!WriteTextFile(path, text))
				printf("can't write %s (error %lu)\n", Utf8(path).c_str(), GetLastError());
		};
		if (!state.empty())
			write(options.statePath, state);
		if (!config.empty())
			write(options.configPath, config);
		guard.lock();
	}
}

std::string Broker::SelfReport()
{
	PROCESS_MEMORY_COUNTERS_EX memory{};
	memory.cb = sizeof(memory);
	GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&memory, sizeof(memory));
	FILETIME created, exited, kernel, user;
	GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
	auto ticks = [](const FILETIME& time) { return ((uint64_t)time.dwHighDateTime << 32) | time.dwLowDateTime; };
	FILETIME now;
	GetSystemTimeAsFileTime(&now);
	double cpuSeconds = (double)(ticks(kernel) + ticks(user)) / 1e7;
	double aliveSeconds = (double)(ticks(now) - ticks(created)) / 1e7;
	char text[256];
	snprintf(text, sizeof(text), "private %.1f MB, working set %.1f MB, CPU %.2f s over %.0f s (%.3f %% of one core)",
		memory.PrivateUsage / 1048576.0, memory.WorkingSetSize / 1048576.0, cpuSeconds, aliveSeconds,
		aliveSeconds > 0 ? cpuSeconds / aliveSeconds * 100 : 0.0);
	return text;
}

void Broker::Serve(HANDLE pipe)
{
	std::string message;
	ULONG clientPid = 0;
	if (!ReadMessage(pipe, message) || !GetNamedPipeClientProcessId(pipe, &clientPid))
	{
		DisconnectNamedPipe(pipe);
		CloseHandle(pipe);
		return;
	}

	Reply reply;
	{
		std::lock_guard<std::mutex> guard(lock);
		auto request = Json::Parse(message);
		if (stopping)
		{
			reply.status = ReplyStatus::Error;
			reply.text = "error     the broker is stopping; ask again when it runs.";
		}
		else if (!request)
		{
			reply.status = ReplyStatus::Error;
			reply.text = "error     the request is not valid JSON.";
		}
		else if (options.test && (*request)["cmd"].AsString() == "owner-self")
		{
			reply.status = ReplyStatus::Ok;
			reply.text = "broker    " + SelfReport();
		}
		else
			reply = HandleRequest(book, *request, clientPid, options.test);
		AfterChange();
	}

	if (reply.status == ReplyStatus::Queued)
	{
		// The waiter keeps its connection: "queued" now, the answer when its turn comes.
		int64_t ticket = reply.data["ticket"].AsInt();
		bool alive = WriteMessage(pipe, ReplyToJson(reply).Dump());
		std::unique_lock<std::mutex> guard(lock);
		for (;;)
		{
			// A result that is ready is given even while stopping (a grant is already in the saved state; taking it
			// changes only the queue, which isn't saved).
			if (auto result = book.TakeTicket(ticket))
			{
				reply = *result;
				AfterChange();
				break;
			}
			// Stopping: answer without touching the queue (a cancel could grant someone after the last save).
			if (stopping)
			{
				reply = Reply{ ReplyStatus::Error, "error     the broker is stopping; ask again when it runs." };
				break;
			}
			if (!book.HasTicket(ticket))
			{
				reply = Reply{ ReplyStatus::Error, "error     your place in the queue was dropped; acquire again." };
				break;
			}
			// A waiter that went away (its AgentLease was stopped) leaves the queue.
			DWORD available = 0;
			if (!alive || !PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr))
			{
				book.CancelTicket(ticket);
				AfterChange();
				guard.unlock();
				DisconnectNamedPipe(pipe);
				CloseHandle(pipe);
				return;
			}
			changed.wait_for(guard, std::chrono::seconds(book.GetConfig().timings.waiterCheck));
		}
	}

	WriteMessage(pipe, ReplyToJson(reply).Dump());
	FlushFileBuffers(pipe);
	DisconnectNamedPipe(pipe);
	CloseHandle(pipe);
}

// Owner

BookView Broker::View()
{
	std::lock_guard<std::mutex> guard(lock);
	return book.View();
}

Reply Broker::OwnerRelease(int64_t leaseId)
{
	std::lock_guard<std::mutex> guard(lock);
	Reply reply = book.OwnerRelease(leaseId);
	AfterChange();
	return reply;
}

Reply Broker::OwnerGrant(int64_t ticket)
{
	std::lock_guard<std::mutex> guard(lock);
	Reply reply = book.OwnerGrant(ticket);
	AfterChange();
	return reply;
}

void Broker::OwnerDropTicket(int64_t ticket)
{
	std::lock_guard<std::mutex> guard(lock);
	book.DropTicket(ticket);
	AfterChange();
}

Reply Broker::OwnerSuspend(int64_t leaseId, bool suspend)
{
	std::lock_guard<std::mutex> guard(lock);
	Reply reply = book.OwnerSuspend(leaseId, suspend);
	AfterChange();
	return reply;
}

Reply Broker::OwnerEndWork(int64_t leaseId)
{
	std::lock_guard<std::mutex> guard(lock);
	Reply reply = book.OwnerEndWork(leaseId);
	AfterChange();
	return reply;
}

void Broker::OwnerSetGame(bool on)
{
	std::lock_guard<std::mutex> guard(lock);
	book.OwnerSetGame(on);
	AfterChange();
}

void Broker::OwnerDismiss(int64_t noticeId)
{
	std::lock_guard<std::mutex> guard(lock);
	book.OwnerDismiss(noticeId);
	AfterChange();
}

void Broker::OwnerSetConfig(const Config& config)
{
	std::lock_guard<std::mutex> guard(lock);
	book.SetConfig(config);
	AfterChange();
	Wake();
}
