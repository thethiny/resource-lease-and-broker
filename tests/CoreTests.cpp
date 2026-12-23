// Core tests: the lease book against a fake machine and clock. Run CoreTests.exe; exit code 0 means all passed.

#include "../src/Core/Format.h"
#include "../src/Core/Json.h"
#include "../src/Core/LeaseBook.h"
#include "../src/Core/Machine.h"
#include "../src/Core/Pattern.h"
#include "../src/Core/Protocol.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <crtdbg.h>
#include <map>
#include <set>

static int failures = 0;
static int checks = 0;

#define CHECK(condition) do { checks++; if (!(condition)) { failures++; printf("FAILED %s:%d  %s\n", __FILE__, __LINE__, #condition); } } while (0)
#define CHECK_TEXT(reply, part) do { checks++; if ((reply).text.find(part) == std::string::npos) { failures++; printf("FAILED %s:%d  missing \"%s\" in:\n%s\n", __FILE__, __LINE__, part, (reply).text.c_str()); } } while (0)

// Fakes

class FakeMachine : public ISystem, public IClock
{
public:
	std::map<uint32_t, ProcessKey>				holderOfCaller;	// caller pid -> its Claude Code process
	std::set<uint32_t>							dead;			// holder pids that have exited
	int64_t										now = 1'800'000'000;
	uint64_t									tickOffset = 0;
	std::map<int64_t, std::vector<uint32_t>>	attached;
	std::string									attachError;
	std::set<int64_t>							closedJobs, endedJobs;
	int											suspended = 0;
	std::map<std::string, bool>					paused;
	std::set<std::string>						watched;

	std::optional<ProcessKey> FindHolder(uint32_t callerPid) override
	{
		auto it = holderOfCaller.find(callerPid);
		if (it == holderOfCaller.end())
			return std::nullopt;
		return it->second;
	}
	bool		IsAlive(const ProcessKey& process) override { return !dead.count(process.pid); }
	std::string	AttachToJob(int64_t leaseId, uint32_t pid) override { attached[leaseId].push_back(pid); return attachError; }
	void		CloseJob(int64_t leaseId) override { closedJobs.insert(leaseId); }
	bool		SuspendProcesses(const std::vector<ProcessKey>& processes, bool suspend) override { suspended += suspend ? (int)processes.size() : -(int)processes.size(); return true; }
	bool		EndProcesses(int64_t leaseId, const std::vector<ProcessKey>&) override { endedJobs.insert(leaseId); return true; }
	bool		PauseCompose(const std::string& project, bool pause) override { paused[project] = pause; return true; }
	void		WatchCompose(const std::set<std::string>& projects) override { watched = projects; }
	int64_t		Now() override { return now; }
	uint64_t	NowTicks() override { return UnixToTicks(now) + (tickOffset += 10); }
	std::string	FormatClock(int64_t unixTime) override
	{
		int64_t minutes = unixTime / 60 % (24 * 60);
		char buffer[16];
		snprintf(buffer, sizeof(buffer), "%02lld:%02lld", (long long)(minutes / 60), (long long)(minutes % 60));
		return buffer;
	}
};

// Session A: Claude Code pid 100, its shell commands run as 1001, 1002, ...
// Session B: Claude Code pid 200, commands 2001, ...
static const ProcessKey kHolderA = { 100, 111 };
static const ProcessKey kHolderB = { 200, 222 };

// A machine with 32 GB (20 GB free), 16 cores (2 busy), 8 GB VRAM (1 GB used), and both sessions running.
struct World
{
	FakeMachine		machine;
	LeaseBook		book;
	Config			config;
	MachineSample	sample;
	uint32_t		nextPid = 5000;

	World() : book(machine, machine)
	{
		for (uint32_t pid : { 1001u, 1002u, 1003u })
			machine.holderOfCaller[pid] = kHolderA;
		for (uint32_t pid : { 2001u, 2002u })
			machine.holderOfCaller[pid] = kHolderB;
		config = Config::Defaults(16);
		book.SetConfig(config);
		sample.ramTotal		= 32 * kGB;
		sample.ramAvailable	= 20 * kGB;
		sample.cpuCores		= 16;
		sample.cpuUsed		= 2;
		sample.vramTotal	= 8 * kGB;
		sample.vramUsed		= 1 * kGB;
		AddProcess(kHolderA, 0, "claude.exe", 300 * kMB);
		AddProcess(kHolderB, 0, "claude.exe", 300 * kMB);
		Tick(0);
	}

	void SetConfig()
	{
		book.SetConfig(config);
	}

	ProcessSample& AddProcess(ProcessKey key, uint32_t parent, const char* exe, int64_t ram, double cpu = 0)
	{
		ProcessSample process;
		process.key = key;
		process.parentPid = parent;
		process.exe = exe;
		process.ram = ram;
		process.cpu = cpu;
		sample.processes.push_back(process);
		return sample.processes.back();
	}

	// A process started now under a holder (a child of its shell)
	ProcessKey Start(ProcessKey holder, const char* exe, int64_t ram, double cpu = 0)
	{
		ProcessKey shell = { nextPid++, UnixToTicks(machine.now) + 50000 + machine.tickOffset };
		ProcessKey key = { nextPid++, shell.startTime + 10 };
		AddProcess(shell, holder.pid, "bash.exe", 0);
		AddProcess(key, shell.pid, exe, ram, cpu);
		sample.ramAvailable -= ram;
		return key;
	}

	void Stop(ProcessKey key)
	{
		for (auto it = sample.processes.begin(); it != sample.processes.end(); ++it)
		{
			if (it->key != key)
				continue;
			sample.ramAvailable += it->ram;
			uint32_t parent = it->parentPid;
			sample.processes.erase(it);
			for (auto shell = sample.processes.begin(); shell != sample.processes.end(); ++shell)
			{
				if (shell->key.pid == parent && shell->exe == "bash.exe")
				{
					sample.processes.erase(shell);
					break;
				}
			}
			return;
		}
	}

	ProcessSample* Find(ProcessKey key)
	{
		for (ProcessSample& process : sample.processes)
			if (process.key == key)
				return &process;
		return nullptr;
	}

	void KillHolder(ProcessKey holder)
	{
		machine.dead.insert(holder.pid);
		for (auto it = sample.processes.begin(); it != sample.processes.end(); ++it)
		{
			if (it->key == holder)
			{
				sample.processes.erase(it);
				return;
			}
		}
	}

	void Tick(int64_t seconds)
	{
		machine.now += seconds;
		sample.at = machine.now;
		book.Observe(sample);
	}
};

static AcquireRequest Build(const char* name, const char* req = "")
{
	AcquireRequest request;
	request.name		= name;
	request.req			= req;
	request.want.ram	= 3.0 * kGB;
	request.want.cpu	= 4;
	request.want.gpu	= 0;
	request.want.vram	= 0;
	request.forSeconds	= 15 * 60;
	request.what		= "core build";
	return request;
}

static AcquireRequest Small(const char* name)
{
	AcquireRequest request = Build(name);
	request.want.ram = 200.0 * kMB;
	request.want.cpu = 1;
	request.what = "probe";
	return request;
}

static int64_t LeaseOf(const Reply& reply)
{
	return reply.data["lease"].AsInt();
}

static ReclaimRequest Reclaim(const char* name, int64_t lease)
{
	ReclaimRequest request;
	request.name = name;
	request.leaseId = lease;
	return request;
}

// Basics

static void TestFormat()
{
	CHECK(ParseSize("3G") == 3 * kGB);
	CHECK(ParseSize("512M") == 512 * kMB);
	CHECK(ParseSize("1.5gb") == kGB + 512 * kMB);
	CHECK(ParseSize("0") == 0);
	CHECK(!ParseSize("3X"));
	CHECK(!ParseSize("-1G"));
	CHECK(ParseDuration("15m") == 900);
	CHECK(ParseDuration("1h30m") == 5400);
	CHECK(ParseDuration("90s") == 90);
	CHECK(ParseDuration("10") == 600);
	CHECK(!ParseDuration("5d"));
	CHECK(FormatBytes(3 * kGB) == "3 GB");
	CHECK(FormatBytes(4 * kGB + kGB / 2) == "4.5 GB");
	CHECK(FormatBytes(512 * kMB) == "512 MB");
	CHECK(FormatCores(1) == "1 core");
	CHECK(FormatCores(4) == "4 cores");
}

static void TestJson()
{
	auto value = Json::Parse(R"({"a":1,"b":[true,null,"x\né"],"c":{"d":-2.5}})");
	CHECK(value.has_value());
	CHECK((*value)["a"].AsInt() == 1);
	CHECK((*value)["b"].Size() == 3);
	CHECK((*value)["b"][2].AsString() == "x\n\xC3\xA9");
	CHECK((*value)["c"]["d"].AsDouble() == -2.5);
	CHECK((*value)["missing"].IsNull());
	auto again = Json::Parse(value->Dump());
	CHECK(again && again->Dump() == value->Dump());
	CHECK(!Json::Parse("{\"a\":}"));
	CHECK(!Json::Parse("[1,2"));
	CHECK(!Json::Parse("1 2"));
}

static void TestNamesAndPatterns()
{
	CHECK(LeaseBook::NormalizeName("MyProj/Main/Build") == std::string("myproj/main/build"));
	CHECK(LeaseBook::NormalizeName("webapp/main").has_value());
	CHECK(!LeaseBook::NormalizeName("myproj"));
	CHECK(!LeaseBook::NormalizeName("myproj//build"));
	CHECK(!LeaseBook::NormalizeName("myproj/main/"));
	CHECK(!LeaseBook::NormalizeName("my proj/main"));
	CHECK(LeaseBook::ProjectOf("myproj/main/build") == "myproj");
	CHECK(LeaseBook::FamilyOf("myproj/main/build") == "myproj/main");
	CHECK(LeaseBook::FamilyOf("myproj/main") == "myproj/main");
	CHECK(LeaseBook::TaskOf("myproj/main/build") == "myproj/build");
	CHECK(LeaseBook::TaskOf("myproj/main2/build") == "myproj/build");
	CHECK(LeaseBook::TaskOf("myproj/main") == "myproj");

	CHECK(GlobMatch("Starfall*", "starfallclient-win64-shipping.exe"));
	CHECK(GlobMatch("Starfall*", "StarfallLauncher.exe"));
	CHECK(!GlobMatch("Starfall*", "notstarfall.exe"));
	CHECK(GlobMatch("Brawl2.exe", "brawl2.exe"));
	CHECK(!GlobMatch("Brawl2.exe", "brawl2.exe.bak"));
	CHECK(GlobMatch("*game?.exe", "bigGame1.exe"));
	CHECK(ProposePattern("StarfallClient-Win64-Shipping.exe") == "Starfall*");
	CHECK(ProposePattern("Brawl2.exe") == "Brawl2*");
	CHECK(ProposePattern("Meadow-Win64.exe") == "Meadow*");

	WatchEntry entry{ "Meadow", { "Meadow*" }, { "meadow-helper*" }, {} };
	CHECK(GameMode::EntryMatches(entry, "meadow.exe"));
	CHECK(!GameMode::EntryMatches(entry, "meadow-helper.exe"));
}

// Step 1: names, IDs, replies

static void TestAcquireAndExists()
{
	World world;
	Reply first = world.book.Acquire(Build("myproj/main/build"), 1001);
	CHECK(first.status == ReplyStatus::Granted);
	CHECK(LeaseOf(first) == 1);
	CHECK_TEXT(first, "granted   lease 1, 3 GB / 4 cores until");
	CHECK_TEXT(first, "(medium: 6 GB stays free)");

	Reply again = world.book.Acquire(Build("myproj/main/build"), 1002);
	CHECK(again.status == ReplyStatus::Exists);
	CHECK_TEXT(again, "holder: this session, no work yet");
	CHECK_TEXT(again, "AgentLease reclaim --name myproj/main/build --lease 1");

	Reply other = world.book.Acquire(Build("myproj/main/build"), 2001);
	CHECK(other.status == ReplyStatus::Exists);
	CHECK_TEXT(other, "pick another name");

	CHECK(world.book.Acquire(Small("myproj/main/test"), 1001).status == ReplyStatus::Granted);
}

static void TestMissingEstimates()
{
	World world;
	AcquireRequest request = Build("myproj/main/build");
	request.want.vram.reset();
	CHECK_TEXT(world.book.Acquire(request, 1001), "say your VRAM (--vram) estimate, 0 if none");
	request.want.gpu.reset();
	request.want.cpu.reset();
	CHECK_TEXT(world.book.Acquire(request, 1001), "CPU (--cpu), GPU (--gpu), and VRAM (--vram)");

	request = Build("myproj/main/build");
	request.forSeconds.reset();
	CHECK(world.book.Acquire(request, 1001).status == ReplyStatus::Refused);
	request = Build("myproj/main/build");
	request.want.gpu = 150;
	CHECK(world.book.Acquire(request, 1001).status == ReplyStatus::Refused);
	CHECK(world.book.Acquire(Build("myproj"), 1001).status == ReplyStatus::Error);
}

static void TestRepeat()
{
	World world;
	Reply first = world.book.Acquire(Build("myproj/main/build", "b1"), 1001);
	Reply repeat = world.book.Acquire(Build("myproj/main/build", "b1"), 1002);
	CHECK(repeat.status == ReplyStatus::Granted);
	CHECK(LeaseOf(repeat) == LeaseOf(first));
	CHECK_TEXT(repeat, "(repeat)");
	CHECK(world.book.Acquire(Build("myproj/main/build", "b2"), 1002).status == ReplyStatus::Exists);
	world.Tick(2 * 60 * 60);
	CHECK(world.book.Acquire(Build("myproj/main/build", "b1"), 1002).text.find("(repeat)") == std::string::npos);
}

static void TestReclaimAndRelease()
{
	World world;
	int64_t id = LeaseOf(world.book.Acquire(Build("myproj/main/build"), 1001));

	CHECK(world.book.Reclaim(Reclaim("myproj/main/build", id), 1003).status == ReplyStatus::Granted);
	CHECK_TEXT(world.book.Reclaim(Reclaim("myproj/main/build", id), 2001), "another live session");
	CHECK(world.book.Reclaim(Reclaim("myproj/main/test", id), 1001).status == ReplyStatus::Refused);

	ReclaimRequest down = Reclaim("myproj/main/build", id);
	down.want.ram = 2.0 * kGB;
	Reply lowered = world.book.Reclaim(down, 1001);
	CHECK(lowered.status == ReplyStatus::Granted);
	CHECK(lowered.data["ram"].AsDouble() == 2.0 * kGB);
	CHECK(lowered.data["cpu"].AsDouble() == 4);

	CHECK(world.book.Release(id, 2001).status == ReplyStatus::Refused);
	CHECK_TEXT(world.book.Release(id, 1002), "released  lease 1");
	CHECK(world.book.Release(id, 1001).status == ReplyStatus::Gone);
	CHECK_TEXT(world.book.Reclaim(Reclaim("myproj/main/build", id), 1001), "(released); acquire again");
	CHECK(LeaseOf(world.book.Acquire(Build("myproj/main/build"), 1001)) == id + 1);
	CHECK(world.book.Reclaim(Reclaim("myproj/main/build", 999), 1001).status == ReplyStatus::Error);
}

static void TestMine()
{
	World world;
	world.book.Acquire(Small("myproj/main/build"), 1001);
	world.book.Acquire(Small("myproj/main2/build"), 2001);
	world.book.Acquire(Small("webapp/main/tests"), 2001);
	world.machine.dead.insert(100);

	Reply mine = world.book.Mine("MyProj", 2002);
	CHECK(mine.data["leases"].Size() == 2);
	CHECK_TEXT(mine, "leases    2 in myproj:");
	CHECK_TEXT(mine, "holder gone");
	CHECK_TEXT(mine, "adopt: AgentLease reclaim --name myproj/main/build --lease 1");
	CHECK(mine.text.find("webapp") == std::string::npos);
	CHECK(world.book.Status(2001).data["leases"].Size() == 3);
	CHECK_TEXT(world.book.Mine("nothing", 2001), "none in nothing");
	CHECK(world.book.Mine("", 2001).status == ReplyStatus::Error);
}

// Step 2: liveness by observation

static void TestWorkTreeAndEnd()
{
	World world;
	int64_t id = LeaseOf(world.book.Acquire(Build("myproj/main/build"), 1001));
	world.Tick(3);
	CHECK_TEXT(world.book.Status(1001), "no work yet");

	ProcessKey work = world.Start(kHolderA, "cmake.exe", 2 * kGB, 3);
	world.Tick(3);
	CHECK_TEXT(world.book.Status(1001), "work running (2 processes, 2 GB)");

	// Work ended, the agent thinks for a while (under the grace): the lease stays.
	world.Stop(work);
	world.Tick(60);
	CHECK_TEXT(world.book.Status(1001), "work ended");
	// The next command within the grace keeps it alive.
	ProcessKey next = world.Start(kHolderA, "ctest.exe", 1 * kGB);
	world.Tick(3);
	CHECK_TEXT(world.book.Status(1001), "work running");
	world.Stop(next);

	// No release within the grace: freed, owner told.
	world.Tick(60);
	world.Tick(world.config.timings.workEndedGrace);
	CHECK_TEXT(world.book.Reclaim(Reclaim("myproj/main/build", id), 1001), "its work ended, no release followed");
	CHECK(world.book.View().notices.size() == 1);
	CHECK(world.book.View().notices[0].text.find("didn't release") != std::string::npos);
}

static void TestNeverStarted()
{
	World world;
	int64_t id = LeaseOf(world.book.Acquire(Build("myproj/main/build"), 1001));
	world.Tick(world.config.timings.neverStartedGrace - 5);
	CHECK(world.book.Status(1001).data["leases"].Size() == 1);
	world.Tick(10);
	CHECK_TEXT(world.book.Release(id, 1001), "no work started under it");
}

static void TestOrphanAndAdopt()
{
	World world;
	int64_t id = LeaseOf(world.book.Acquire(Build("myproj/main/build"), 1001));
	world.Start(kHolderA, "cmake.exe", 2 * kGB);
	world.Tick(3);

	// The agent is killed, its work keeps running.
	world.KillHolder(kHolderA);
	world.Tick(3);
	Reply listing = world.book.Mine("myproj", 2001);
	CHECK_TEXT(listing, "orphaned, work running");
	CHECK_TEXT(listing, "holder gone");
	CHECK(world.book.View().notices.size() == 1);

	// A restarted session (B here) adopts it within the window.
	Reply adopted = world.book.Reclaim(Reclaim("myproj/main/build", id), 2001);
	CHECK(adopted.status == ReplyStatus::Granted);
	CHECK_TEXT(adopted, "(adopted)");
	world.Tick(3);
	CHECK(world.book.Status(2001).data["leases"][0]["state"].AsString() == "active");
	CHECK(world.book.Status(2001).data["leases"][0]["holder"].AsString() == "this-session");
}

static void TestOrphanNotAdopted()
{
	World world;
	int64_t id = LeaseOf(world.book.Acquire(Build("myproj/main/build"), 1001));
	world.Start(kHolderA, "cmake.exe", 2 * kGB);
	world.Tick(3);
	world.KillHolder(kHolderA);
	world.Tick(3);
	world.Tick(world.config.timings.adoptWindow);
	CHECK_TEXT(world.book.Release(id, 2001), "not adopted in time");
	bool nobody = false;
	for (const auto& row : world.book.View().processes)
		if (row.exe == "cmake.exe")
			nobody = row.owner == "nobody";
	CHECK(nobody);
}

static void TestHolderGoneNoWork()
{
	World world;
	int64_t id = LeaseOf(world.book.Acquire(Build("myproj/main/build"), 1001));
	world.KillHolder(kHolderA);
	world.Tick(3);
	CHECK_TEXT(world.book.Release(id, 2001), "its agent is gone");
}

static void TestJobRun()
{
	World world;
	int64_t first = LeaseOf(world.book.Acquire(Small("myproj/main/probe"), 1001));
	int64_t second = LeaseOf(world.book.Acquire(Build("myproj/main/build"), 1001));
	CHECK(world.book.Attach(second, 7777, 1001).status == ReplyStatus::Ok);
	CHECK(world.machine.attached[second].size() == 1);
	CHECK(world.book.Attach(second, 7778, 2001).status == ReplyStatus::Refused);

	// The job's process counts for its lease; a tree process goes to the lease without a job.
	ProcessKey jobbed = { 7777, UnixToTicks(world.machine.now) + 900000 };
	world.AddProcess(jobbed, 1001, "cl.exe", 1 * kGB);
	world.sample.jobs[second] = { jobbed };
	world.Start(kHolderA, "probe.exe", 100 * kMB);
	world.Tick(3);
	for (const auto& row : world.book.View().leases)
	{
		if (row.id == second)
			CHECK(row.work.find("1 process, 1 GB") != std::string::npos);
		if (row.id == first)
			CHECK(row.work.find("2 processes") != std::string::npos);	// probe.exe and its shell
	}
	// The job empties: the lease ends after the grace, the job is closed.
	world.sample.jobs[second] = {};
	world.sample.processes.erase(std::remove_if(world.sample.processes.begin(), world.sample.processes.end(),
		[&](const ProcessSample& process) { return process.key == jobbed; }), world.sample.processes.end());
	world.Tick(3 + world.config.timings.workEndedGrace);
	CHECK(world.machine.closedJobs.count(second));

	world.machine.attachError = "access denied";
	int64_t third = LeaseOf(world.book.Acquire(Small("myproj/main/other"), 1001));
	CHECK_TEXT(world.book.Attach(third, 8888, 1001), "can't track the command");
}

static void TestUnknownHolderRenewal()
{
	World world;
	Reply reply = world.book.Acquire(Small("owner/main/build"), 5555);
	CHECK(reply.status == ReplyStatus::Granted);
	CHECK_TEXT(reply, "No Claude Code process found");
	int64_t id = LeaseOf(reply);
	world.Tick(world.config.timings.renewInterval);
	CHECK(world.book.Renew(id, 5555).status == ReplyStatus::Ok);
	world.Tick(world.config.timings.renewInterval + 10);
	CHECK(world.book.Status(5555).data["leases"].Size() == 1);
	world.Tick(world.config.timings.renewInterval);
	CHECK_TEXT(world.book.Release(id, 5555), "stale: no renewal");
}

static void TestOverrunAndOverClaim()
{
	World world;
	AcquireRequest request = Build("myproj/main/build");
	request.forSeconds = 600;
	world.book.Acquire(request, 1001);
	ProcessKey work = world.Start(kHolderA, "cmake.exe", 2 * kGB);
	world.Tick(601);
	CHECK_TEXT(world.book.Status(1001), "note      lease 1 (myproj/main/build) is past its stated time");
	CHECK(world.book.View().notices.empty());
	world.Tick(world.config.timings.overrunOwnerNotice);
	CHECK(world.book.View().notices.size() == 1);
	CHECK(world.book.Status(1001).data["leases"].Size() == 1);	// nothing stopped

	world.Find(work)->ram = 5 * kGB;
	world.Tick(3);
	CHECK(world.book.View().notices.size() == 2);
	CHECK(world.book.View().notices[0].text.find("over its claim of 3 GB") != std::string::npos);
}

// Step 3: tiers, reserves, the budget

static void TestTiers()
{
	World world;
	CHECK_TEXT(world.book.Acquire(Small("myproj/main/probe"), 1001), "(small: 4 GB stays free)");

	AcquireRequest suite = Small("myproj/main/suite");
	suite.want.cpu = 9;		// high CPU, little RAM: medium
	CHECK_TEXT(world.book.Acquire(suite, 1001), "(medium: 6 GB stays free)");

	World other;
	AcquireRequest render = Small("myproj/main/render");
	render.want.gpu = 30;
	render.want.vram = 1.0 * kGB;
	CHECK_TEXT(other.book.Acquire(render, 1001), "(big: 8 GB stays free)");

	World stack;
	AcquireRequest compose = Small("webapp/main/tests");
	compose.compose = "webapp";
	CHECK_TEXT(stack.book.Acquire(compose, 2001), "(big: 8 GB stays free)");
	CHECK(stack.machine.watched.count("webapp"));
}

static void TestBudgetAndCulprits()
{
	World world;
	world.AddProcess({ 6000, 1 }, 1, "node.exe", (int64_t)(4.1 * kGB));
	world.AddProcess({ 6001, 1 }, 1, "vmmemwsl", (int64_t)(5.8 * kGB));
	world.AddProcess({ 6002, 1 }, 1, "tiny.exe", 200 * kMB);
	world.sample.ramAvailable = 14 * kGB;
	world.Tick(3);

	AcquireRequest stack = Build("webapp/main/tests");
	stack.want.ram = 6.0 * kGB;
	CHECK(world.book.Acquire(stack, 2001).status == ReplyStatus::Granted);	// 14 - 6 = 8 left, big keeps 8

	// The reserve is held before the work uses anything: a second big ask doesn't slip through.
	AcquireRequest big = Build("myproj/main/render");
	big.want.ram = 5.0 * kGB;
	big.want.gpu = 20;
	Reply refused = world.book.Acquire(big, 1001);
	CHECK(refused.status == ReplyStatus::Refused);
	CHECK_TEXT(refused, "big task (uses the GPU): needs 5 GB and 8 GB must stay free; 8 GB is free now:");
	CHECK_TEXT(refused, "webapp/main/tests lease 1");
	CHECK_TEXT(refused, "node.exe pid 6000");
	CHECK_TEXT(refused, "no agent owns it");
	CHECK_TEXT(refused, "vmmemwsl");
	CHECK_TEXT(refused, "expected");
	CHECK(refused.text.find("tiny.exe") == std::string::npos);
	CHECK_TEXT(refused, "add --wait");

	// A small one still fits: 8 - 0.2 >= 4.
	CHECK(world.book.Acquire(Small("myproj/main/probe"), 1001).status == ReplyStatus::Granted);
}

static void TestCpuBudget()
{
	World world;
	world.sample.cpuUsed = 9;
	world.Tick(3);
	world.Tick(3);
	AcquireRequest suite = Small("myproj/main/suite");
	suite.want.cpu = 9;
	Reply reply = world.book.Acquire(suite, 1001);
	CHECK(reply.status == ReplyStatus::Refused);
	CHECK_TEXT(reply, "needs 9 cores CPU and 4 cores must stay free");
}

static void TestHistoryRaisesReserve()
{
	World world;
	double peaks[] = { 4.0, 4.4, 4.2 };
	for (double peak : peaks)
	{
		int64_t id = LeaseOf(world.book.Acquire(Build("myproj/main/build"), 1001));
		ProcessKey work = world.Start(kHolderA, "cmake.exe", (int64_t)(peak * kGB));
		world.Tick(3);
		world.Stop(work);
		world.Tick(3);
		CHECK(world.book.Release(id, 1001).status == ReplyStatus::Ok);
	}
	// Another session of the same project shares the task's history.
	Reply reply = world.book.Acquire(Build("myproj/main2/build"), 2001);
	CHECK(reply.status == ReplyStatus::Granted);
	CHECK_TEXT(reply, "Held: ");
	CHECK_TEXT(reply, "since past runs of this task used more than the estimate");
	double held = reply.data["reserveRam"].AsDouble();
	CHECK(held > 4.3 * kGB && held < 5.0 * kGB);

	// An estimate above history wins.
	world.book.Release(LeaseOf(reply), 2001);
	AcquireRequest bigger = Build("myproj/main/build");
	bigger.want.ram = 8.0 * kGB;
	Reply more = world.book.Acquire(bigger, 1001);
	CHECK(more.data["reserveRam"].AsDouble() == 8.0 * kGB);
	CHECK(more.text.find("Held:") == std::string::npos);
}

// Step 4: game mode

static void TestGameMode()
{
	World world;
	world.AddProcess({ 6100, 5 }, 1, "starfallclient-win64-shipping.exe", 6 * kGB);
	world.AddProcess({ 6101, 5 }, 1, "starfalllauncher.exe", 200 * kMB);
	world.Tick(3);
	BookView view = world.book.View();
	CHECK(view.gameActive);
	CHECK(view.gameLine.find("Starfall") != std::string::npos);

	Reply heavy = world.book.Acquire(Build("myproj/main/build"), 1001);
	CHECK(heavy.status == ReplyStatus::Refused);
	CHECK_TEXT(heavy, "the owner is playing Starfall (since");
	CHECK_TEXT(heavy, "it needs the RAM this task would use");
	CHECK(world.book.Acquire(Small("myproj/main/probe"), 1001).status == ReplyStatus::Granted);

	// The game closes: still blocked during the linger, then free.
	for (auto it = world.sample.processes.begin(); it != world.sample.processes.end();)
		it = it->exe.rfind("starfall", 0) == 0 ? world.sample.processes.erase(it) : std::next(it);
	world.Tick(3);
	CHECK_TEXT(world.book.Acquire(Build("myproj/main/build"), 1001), "game mode ends");
	world.Tick(world.config.timings.gameLinger);
	CHECK(world.book.Acquire(Build("myproj/main/build"), 1001).status == ReplyStatus::Granted);
}

static void TestGameNeeds()
{
	// Brawl needs RAM, GPU and VRAM: a CPU-only suite may run, a GPU task may not.
	World world;
	world.AddProcess({ 6200, 5 }, 1, "brawl2.exe", 8 * kGB);
	world.Tick(3);
	AcquireRequest suite = Small("myproj/main/suite");
	suite.want.cpu = 10;
	CHECK(world.book.Acquire(suite, 1001).status == ReplyStatus::Granted);
	AcquireRequest render = Small("myproj/main/render");
	render.want.gpu = 10;
	render.want.vram = 1.0 * kGB;
	Reply refused = world.book.Acquire(render, 1001);
	CHECK_TEXT(refused, "big task (uses the GPU): the owner is playing Brawl");
	CHECK_TEXT(refused, "GPU and VRAM");
}

static void TestAgentStartedGameIsNotGameMode()
{
	World world;
	int64_t id = LeaseOf(world.book.Acquire(Build("myproj/main/gametest"), 1001));
	CHECK(world.book.Attach(id, 6300, 1001).status == ReplyStatus::Ok);
	ProcessKey game = { 6300, UnixToTicks(world.machine.now) + 900000 };
	world.AddProcess(game, 1001, "brawl2.exe", 6 * kGB);
	world.sample.jobs[id] = { game };
	world.Tick(3);
	CHECK(!world.book.View().gameActive);
	CHECK(world.book.Acquire(Build("myproj/main/build"), 1001).status == ReplyStatus::Granted);
}

static void TestManualGameMode()
{
	World world;
	world.book.OwnerSetGame(true);
	CHECK(world.book.View().gameActive);
	CHECK_TEXT(world.book.Acquire(Build("myproj/main/build"), 1001), "the owner switched game mode on");
	world.Tick(3);
	CHECK(world.book.View().gameActive);
	world.book.OwnerSetGame(false);
	CHECK(!world.book.View().gameActive);
	CHECK(world.book.Acquire(Build("myproj/main/build"), 1001).status == ReplyStatus::Granted);
}

// Step 5: the queue

static void TestQueue()
{
	World world;
	world.book.OwnerSetGame(true);
	AcquireRequest request = Build("myproj/main/build", "q1");
	request.wait = true;
	Reply queued = world.book.Acquire(request, 1001);
	CHECK(queued.status == ReplyStatus::Queued);
	CHECK_TEXT(queued, "Place 1");
	int64_t ticket = queued.data["ticket"].AsInt();
	CHECK(!world.book.TakeTicket(ticket));

	// Same name, same session: joins the ticket. Another live session: refused.
	AcquireRequest again = Build("myproj/main/build", "q1b");
	again.wait = true;
	CHECK(world.book.Acquire(again, 1002).data["ticket"].AsInt() == ticket);
	AcquireRequest stolen = Build("myproj/main/build");
	stolen.wait = true;
	CHECK_TEXT(world.book.Acquire(stolen, 2001), "already waiting in the queue for another session");

	world.book.OwnerSetGame(false);
	auto granted = world.book.TakeTicket(ticket);
	CHECK(granted && granted->status == ReplyStatus::Granted);
	if (granted)
		CHECK_TEXT(*granted, "after waiting");
	CHECK(!world.book.HasTicket(ticket));
	// The request ID now repeats the grant.
	CHECK_TEXT(world.book.Acquire(Build("myproj/main/build", "q1"), 1001), "(repeat)");
}

static void TestQueueOrderAndFamilies()
{
	World world;
	world.config.familyMaxLeases = 5;
	world.config.familyMaxBig = 5;
	world.SetConfig();
	world.sample.ramAvailable = 9 * kGB;		// room for one 3 GB medium lease at a time (6 GB stays free)
	world.Tick(3);
	int64_t holder = LeaseOf(world.book.Acquire(Build("other/main/build"), 2001));
	CHECK(holder > 0);

	auto wait = [&](const char* name, uint32_t pid)
	{
		AcquireRequest request = Build(name);
		request.wait = true;
		return world.book.Acquire(request, pid).data["ticket"].AsInt();
	};
	int64_t helperA1 = wait("myproj/main/a1", 1001);
	int64_t helperA2 = wait("myproj/main/a2", 1001);
	int64_t helperB1 = wait("webapp/main/b1", 2001);
	int64_t sessionB = wait("webapp/main", 2001);
	CHECK(helperA1 && helperA2 && helperB1 && sessionB);

	auto releaseOnly = [&](uint32_t pid)
	{
		Reply status = world.book.Status(pid);
		for (const Json& lease : status.data["leases"].Items())
			world.book.Release(lease["lease"].AsInt(), pid);
	};

	// A session outranks helpers.
	world.Tick(1);
	world.book.Release(holder, 2001);
	CHECK(world.book.TakeTicket(sessionB).has_value());
	CHECK(!world.book.TakeTicket(helperA1).has_value());
	world.Tick(1);
	releaseOnly(2001);
	CHECK(world.book.TakeTicket(helperA1).has_value());
	world.Tick(1);

	// Families take turns: after myproj was served, webapp's helper goes before myproj's second.
	releaseOnly(1001);
	CHECK(world.book.TakeTicket(helperB1).has_value());
	CHECK(world.book.HasTicket(helperA2));

	// The waiter leaves (its AgentLease went away): its ticket is gone.
	world.book.CancelTicket(helperA2);
	CHECK(!world.book.HasTicket(helperA2));
}

static void TestBlockedHeadHoldsNewcomers()
{
	World world;
	world.sample.ramAvailable = 9 * kGB;
	world.Tick(3);
	world.book.Acquire(Build("other/main/build"), 2001);
	AcquireRequest waiting = Build("myproj/main/build");
	waiting.wait = true;
	CHECK(world.book.Acquire(waiting, 1001).status == ReplyStatus::Queued);
	// A small newcomer of the same rank would fit, but may not pass the earlier waiter.
	Reply held = world.book.Acquire(Small("myproj/main/probe"), 1001);
	CHECK(held.status == ReplyStatus::Refused);
	CHECK_TEXT(held, "earlier requests are waiting");
}

static void TestFamilyLimits()
{
	World world;
	CHECK(world.book.Acquire(Small("myproj/main/a"), 1001).status == ReplyStatus::Granted);
	CHECK(world.book.Acquire(Small("myproj/main/b"), 1001).status == ReplyStatus::Granted);
	CHECK_TEXT(world.book.Acquire(Small("myproj/main/c"), 1001), "myproj/main already holds 2 leases");
	CHECK(world.book.Acquire(Small("myproj/main2/c"), 1001).status == ReplyStatus::Granted);

	World gpu;
	AcquireRequest render = Small("myproj/main/render");
	render.want.gpu = 10;
	CHECK(gpu.book.Acquire(render, 1001).status == ReplyStatus::Granted);
	AcquireRequest render2 = render;
	render2.name = "myproj/main/render2";
	CHECK_TEXT(gpu.book.Acquire(render2, 1001), "already holds a big lease");
}

static void TestOwnerActions()
{
	World world;
	world.book.OwnerSetGame(true);
	AcquireRequest request = Build("myproj/main/build");
	request.wait = true;
	int64_t ticket = world.book.Acquire(request, 1001).data["ticket"].AsInt();
	CHECK(world.book.OwnerGrant(ticket).status == ReplyStatus::Ok);
	auto granted = world.book.TakeTicket(ticket);
	CHECK(granted && granted->text.find("let through by the owner") != std::string::npos);
	int64_t id = granted ? LeaseOf(*granted) : 0;

	world.Start(kHolderA, "cmake.exe", 1 * kGB);
	world.AddProcess({ 6400, UnixToTicks(world.machine.now) + 900000 }, 100, "vmmemwsl", 100 * kMB);
	world.Tick(3);
	CHECK(world.book.OwnerSuspend(id, true).status == ReplyStatus::Ok);
	CHECK(world.machine.suspended == 2);	// cmake and its shell, never vmmem
	CHECK(world.book.View().leases[0].suspended);
	world.book.OwnerSuspend(id, false);
	CHECK(world.machine.suspended == 0);
	CHECK(world.book.OwnerEndWork(id).status == ReplyStatus::Ok);
	CHECK(world.machine.endedJobs.count(id));
	CHECK(world.book.OwnerRelease(id).status == ReplyStatus::Ok);
	CHECK(world.book.OwnerRelease(id).status == ReplyStatus::Gone);

	world.book.Acquire(Small("webapp/main/x"), 2001);
	world.Start(kHolderB, "x.exe", 1 * kGB);
	world.Tick(3);
	world.KillHolder(kHolderB);
	world.Tick(3);
	auto notices = world.book.View().notices;
	CHECK(!notices.empty());
	if (!notices.empty())
	{
		world.book.OwnerDismiss(notices[0].id);
		CHECK(world.book.View().notices.size() == notices.size() - 1);
	}
}

static void TestCompose()
{
	World world;
	world.AddProcess({ 6500, 1 }, 1, "vmmemwsl", 2 * kGB);
	world.Tick(3);
	AcquireRequest request = Small("webapp/main/tests");
	request.compose = "WebApp";
	int64_t id = LeaseOf(world.book.Acquire(request, 2001));
	CHECK(world.machine.watched.count("webapp"));
	world.Find({ 6500, 1 })->ram = 5 * kGB;
	world.sample.compose["webapp"].running = 3;
	world.Tick(3);
	BookView view = world.book.View();
	CHECK(view.leases[0].use.find("3 GB") == 0);
	CHECK(view.leases[0].work.find("stack webapp running") != std::string::npos);

	// The stack stops: the work ended.
	world.sample.compose["webapp"].running = 0;
	world.Tick(3 + world.config.timings.workEndedGrace);
	CHECK(world.book.Release(id, 2001).status == ReplyStatus::Gone);
}

static void TestSimulation()
{
	World world;
	world.config.simulation.enabled = true;
	world.config.simulation.ramTotal = 450 * kMB;
	world.config.simulation.cpuCores = 4;
	world.config.simulation.vramTotal = 100 * kMB;
	world.config.simulation.count = { "FakeLoad*" };
	world.config.limits[kRam] = { 30.0 * kMB, 100.0 * kMB, { 50.0 * kMB, 100.0 * kMB, 150.0 * kMB } };
	world.config.limits[kCpu].keepFree = { 0, 1, 1 };
	world.config.listAbove = 20 * kMB;
	world.SetConfig();
	world.AddProcess({ 6600, 1 }, 1, "fakeload.exe", 200 * kMB);
	world.Tick(3);

	AcquireRequest request = Small("myproj/main/sim");
	request.want.ram = 120.0 * kMB;
	Reply refused = world.book.Acquire(request, 1001);
	CHECK(refused.status == ReplyStatus::Refused);
	CHECK_TEXT(refused, "needs 120 MB and 150 MB must stay free; 250 MB is free now:");
	CHECK_TEXT(refused, "fakeload.exe pid 6600");
	CHECK(refused.text.find("claude.exe") == std::string::npos);
	request.want.ram = 90.0 * kMB;
	CHECK(world.book.Acquire(request, 1001).status == ReplyStatus::Granted);
}

static void TestSaveAndLoad()
{
	World world;
	world.book.Acquire(Build("myproj/main/build"), 1001);
	int64_t released = LeaseOf(world.book.Acquire(Small("myproj/main/test"), 1001));
	world.Start(kHolderA, "x.exe", 1 * kGB);
	world.Tick(3);
	world.book.Release(released, 1001);
	world.book.Acquire(Small("webapp/main/tests"), 2001);
	world.book.OwnerSetGame(true);

	auto state = Json::Parse(world.book.Save().Dump());
	CHECK(state.has_value());
	LeaseBook restored(world.machine, world.machine);
	CHECK(restored.Load(*state));
	CHECK(restored.Status(1001).data["leases"].Size() == 2);
	CHECK(restored.Acquire(Build("myproj/main/build"), 1002).status == ReplyStatus::Exists);
	CHECK(restored.Release(released, 1001).status == ReplyStatus::Gone);
	CHECK_TEXT(restored.Acquire(Build("myproj/main/build"), 1002), "holder: this session");
	CHECK(restored.View().gameActive);
	restored.OwnerSetGame(false);
	CHECK(LeaseOf(restored.Acquire(Small("other/main"), 1001)) == 4);

	// History survives: the released test (its work peaked at 1 GB) raises a new 200 MB claim.
	Reply raised = restored.Acquire(Small("myproj/main2/test"), 1001);
	CHECK(raised.data["reserveRam"].AsDouble() >= 1.0 * kGB);

	// Duplicate names in a damaged file: the first wins, and the dropped ID stays used.
	Json damaged = *state;
	Json leases = Json::Array();
	leases.Push((*state)["leases"][0]);
	Json copy = (*state)["leases"][0];
	copy.Set("id", 77);
	leases.Push(copy);
	damaged.Set("leases", leases);
	LeaseBook fixed(world.machine, world.machine);
	CHECK(fixed.Load(damaged));
	CHECK(fixed.Status(1001).data["leases"].Size() == 1);
	CHECK(LeaseOf(fixed.Acquire(Small("new/main"), 1001)) == 78);
	CHECK(!fixed.Load(Json::Object()));

	// Settings round trip
	Config config = Config::Defaults(16);
	config.watchList.push_back({ "Test", { "T*" }, { "Tx*" }, { false, true, false, false } });
	config.simulation.enabled = true;
	config.simulation.count = { "FakeLoad*" };
	Config back = Config::Load(*Json::Parse(config.Save().Dump()), 16);
	CHECK(back.watchList.size() == 4);
	CHECK(back.watchList[3].exceptions[0] == "Tx*");
	CHECK(back.watchList[3].needs[kCpu] && !back.watchList[3].needs[kRam]);
	CHECK(back.limits[kRam].keepFree[kBig] == 8.0 * kGB);
	CHECK(back.limits[kCpu].mediumFrom == 9);
	CHECK(back.simulation.enabled && back.simulation.count[0] == "FakeLoad*");
}

static void TestProtocol()
{
	World world;
	auto request = Json::Parse(R"({"cmd":"acquire","name":"myproj/main/build","req":"x","ram":3221225472,"cpu":4,"gpu":0,"vram":0,"forSeconds":900,"what":"core build"})");
	Json reply = ReplyToJson(HandleRequest(world.book, *request, 1001, false));
	CHECK(reply["status"].AsString() == "granted");
	CHECK(reply["data"]["lease"].AsInt() == 1);
	CHECK(HandleRequest(world.book, *Json::Parse(R"({"cmd":"renew","lease":1})"), 1001, false).status == ReplyStatus::Ok);
	CHECK(HandleRequest(world.book, *Json::Parse(R"({"cmd":"attach","lease":1})"), 1001, false).status == ReplyStatus::Error);
	CHECK(HandleRequest(world.book, *Json::Parse(R"({"cmd":"owner-game","on":true})"), 1001, false).status == ReplyStatus::Error);
	CHECK(HandleRequest(world.book, *Json::Parse(R"({"cmd":"owner-game","on":true})"), 1001, true).status == ReplyStatus::Ok);
	CHECK(ReplyToJson(HandleRequest(world.book, *Json::Parse(R"({"cmd":"release","lease":1})"), 1001, false))["status"].AsString() == "ok");
	CHECK(HandleRequest(world.book, *Json::Parse(R"({"cmd":"release"})"), 1001, false).status == ReplyStatus::Error);
	CHECK(HandleRequest(world.book, *Json::Parse(R"({"cmd":"fly"})"), 1001, false).status == ReplyStatus::Error);
	CHECK(HandleRequest(world.book, Json(3), 1001, false).status == ReplyStatus::Error);
}

static bool Trace()
{
	char* value = nullptr;
	size_t length = 0;
	_dupenv_s(&value, &length, "TRACE");
	bool on = value != nullptr;
	free(value);
	return on;
}

#define RUN(test) do { if (Trace()) printf("%s\n", #test); fflush(stdout); test(); } while (0)

int main()
{
	// Report asserts on stderr instead of a dialog box, so an unattended run never hangs.
	_CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
	_CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
	_CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
	_CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
	_set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);

	RUN(TestFormat);
	RUN(TestJson);
	RUN(TestNamesAndPatterns);
	RUN(TestAcquireAndExists);
	RUN(TestMissingEstimates);
	RUN(TestRepeat);
	RUN(TestReclaimAndRelease);
	RUN(TestMine);
	RUN(TestWorkTreeAndEnd);
	RUN(TestNeverStarted);
	RUN(TestOrphanAndAdopt);
	RUN(TestOrphanNotAdopted);
	RUN(TestHolderGoneNoWork);
	RUN(TestJobRun);
	RUN(TestUnknownHolderRenewal);
	RUN(TestOverrunAndOverClaim);
	RUN(TestTiers);
	RUN(TestBudgetAndCulprits);
	RUN(TestCpuBudget);
	RUN(TestHistoryRaisesReserve);
	RUN(TestGameMode);
	RUN(TestGameNeeds);
	RUN(TestAgentStartedGameIsNotGameMode);
	RUN(TestManualGameMode);
	RUN(TestQueue);
	RUN(TestQueueOrderAndFamilies);
	RUN(TestBlockedHeadHoldsNewcomers);
	RUN(TestFamilyLimits);
	RUN(TestOwnerActions);
	RUN(TestCompose);
	RUN(TestSimulation);
	RUN(TestSaveAndLoad);
	RUN(TestProtocol);

	printf("%d checks, %d failed\n", checks, failures);
	return failures ? 1 : 0;
}
