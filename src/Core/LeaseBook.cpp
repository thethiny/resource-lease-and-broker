#include "LeaseBook.h"
#include "Format.h"
#include "Pattern.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <functional>

// Limits
constexpr int64_t kRepeatKeepSeconds	= 60 * 60;
constexpr int64_t kTombstoneKeepSeconds	= 24 * 60 * 60;
constexpr int64_t kGpuAskedKeepSeconds	= 60;		// keep measuring GPU % this long after a GPU request needed it
constexpr int64_t kForMaxSeconds		= 7 * 24 * 60 * 60;	// --for beyond a week is a mistake (and overflows the clock math)
constexpr double  kEstimateMax			= 1e15;		// no estimate is bigger than this (1 PB, 1e15 cores); keeps the formatting sane
constexpr size_t  kTombstoneKeepCount	= 500;
constexpr size_t  kLogKeepCount			= 200;
constexpr size_t  kNoticeKeepCount		= 100;
constexpr size_t  kNameMaxLength		= 120;
constexpr size_t  kCulpritLines			= 8;
constexpr double  kHistoryWeight		= 0.3;		// each new run moves the average 30 % of the way
constexpr double  kOverClaimFloor		= 64.0 * kMB;	// ignore over-claims smaller than this
constexpr double  kGpuNoiseVram			= 256.0 * kMB;	// below these, a task that said no GPU isn't taken as using it
constexpr double  kGpuNoisePercent		= 5;
constexpr double  kVramLowFloor			= 512.0 * kMB;	// less VRAM free than this: the PC itself is low
constexpr ResourceValues kAgentShownFloor	= { 50.0 * kMB, 0.1, 1, 50.0 * kMB };	// less than this isn't "an agent using it"

const char* AvailabilityText(Availability availability)
{
	switch (availability)
	{
	case Availability::Free:		return "free for agents";
	case Availability::InUse:		return "an agent is using it";
	case Availability::AgentsFull:	return "not free for agents";
	default:						return "not free for agents nor you";
	}
}

const char* ReplyStatusName(ReplyStatus status)
{
	switch (status)
	{
	case ReplyStatus::Granted:	return "granted";
	case ReplyStatus::Refused:	return "refused";
	case ReplyStatus::Exists:	return "exists";
	case ReplyStatus::Gone:		return "gone";
	case ReplyStatus::Ok:		return "ok";
	case ReplyStatus::Queued:	return "queued";
	default:					return "error";
	}
}

const char* LeaseStateName(LeaseState state)
{
	switch (state)
	{
	case LeaseState::Active:	return "active";
	case LeaseState::Orphaned:	return "orphaned";
	default:					return "ended";
	}
}

static std::optional<LeaseState> LeaseStateFromName(const std::string& name)
{
	if (name == "active")	return LeaseState::Active;
	if (name == "orphaned")	return LeaseState::Orphaned;
	if (name == "ended")	return LeaseState::Ended;
	return std::nullopt;
}

// Reply text: a status word padded to one column, later lines indented under it.
static std::string Head(const char* word)
{
	std::string head = word;
	head.resize(10, ' ');
	return head;
}

static const char* const kIndent = "\n          ";

static Reply MakeReply(ReplyStatus status, const char* word, const std::string& text)
{
	Reply reply;
	reply.status = status;
	reply.text = Head(word) + text;
	return reply;
}

static std::string Pad(std::string text, size_t width)
{
	if (text.size() < width)
		text.resize(width, ' ');
	else
		text += "  ";
	return text;
}

// "A", "A and B", "A, B, and C"
static std::string JoinList(const std::vector<std::string>& items)
{
	std::string list;
	for (size_t i = 0; i < items.size(); i++)
	{
		if (i)
			list += items.size() == 2 ? " and " : (i + 1 == items.size() ? ", and " : ", ");
		list += items[i];
	}
	return list;
}

LeaseBook::LeaseBook(ISystem& system, IClock& clock) : system(system), clock(clock), config(Config::Defaults(16))
{
}

// Names

std::optional<std::string> LeaseBook::NormalizeName(const std::string& name)
{
	std::string value = ToLower(name);
	if (value.empty() || value.size() > kNameMaxLength)
		return std::nullopt;
	int segments = 1;
	size_t segmentLength = 0;
	for (char c : value)
	{
		if (c == '/')
		{
			if (segmentLength == 0)
				return std::nullopt;
			segments++;
			segmentLength = 0;
			continue;
		}
		if (!std::isalnum((unsigned char)c) && c != '-' && c != '_' && c != '.')
			return std::nullopt;
		segmentLength++;
	}
	if (segmentLength == 0 || segments < 2)
		return std::nullopt;
	return value;
}

std::string LeaseBook::ProjectOf(const std::string& name)
{
	return name.substr(0, name.find('/'));
}

std::string LeaseBook::FamilyOf(const std::string& name)
{
	size_t first = name.find('/');
	size_t second = first == std::string::npos ? std::string::npos : name.find('/', first + 1);
	return second == std::string::npos ? name : name.substr(0, second);
}

std::string LeaseBook::TaskOf(const std::string& name)
{
	size_t first = name.find('/');
	if (first == std::string::npos)
		return name;
	size_t second = name.find('/', first + 1);
	if (second == std::string::npos)
		return name.substr(0, first);		// a session's own lease: "myproj/main" -> "myproj"
	return name.substr(0, first) + name.substr(second);
}

static std::string BadName(const std::string& name)
{
	return "\"" + name + "\" is not a lease name. Use <project>/<session>, or <project>/<session>/<task> for a helper"
		" (letters, digits, - _ .), e.g. myproj/main or myproj/main/build.";
}

static int RankOf(const std::string& name, bool holderFound)
{
	if (!holderFound)
		return 0;	// started by the owner, not under Claude Code
	return std::count(name.begin(), name.end(), '/') == 1 ? 1 : 2;
}

// Lifecycle

bool LeaseBook::Transition(Lease& lease, LeaseState to, const std::string& reason)
{
	struct Allowed { LeaseState from, to; };
	static const Allowed kTable[] =
	{
		{ LeaseState::Active,	LeaseState::Orphaned },
		{ LeaseState::Orphaned,	LeaseState::Active },
		{ LeaseState::Active,	LeaseState::Ended },
		{ LeaseState::Orphaned,	LeaseState::Ended },
	};

	bool allowed = false;
	for (const Allowed& entry : kTable)
		if (entry.from == lease.state && entry.to == to)
			allowed = true;
	if (!allowed)
	{
		Note("refused transition of lease " + std::to_string(lease.id) + " from " + LeaseStateName(lease.state) + " to " + LeaseStateName(to));
		return false;
	}

	int64_t now = clock.Now();
	Note("lease " + std::to_string(lease.id) + " " + lease.name + ": " + LeaseStateName(lease.state) + " -> " + LeaseStateName(to) + " (" + reason + ")");
	lease.state = to;
	if (to == LeaseState::Orphaned)
		lease.orphanedAt = now;
	if (to == LeaseState::Active)
		lease.orphanedAt = 0;
	Touch();

	if (to == LeaseState::Ended)
	{
		if (lease.workSeen)
			RecordHistory(lease);
		if (lease.usesJob)
			system.CloseJob(lease.id);
		ended[lease.id] = { lease.name, now, reason };
		bool stack = !lease.compose.empty();
		leases.erase(lease.id);	// lease is dangling from here on
		if (stack)
			WatchStacks();	// a stack left running after its lease isn't followed any more
	}
	return true;
}

void LeaseBook::WatchStacks()
{
	std::set<std::string> projects;
	for (const auto& entry : leases)
		if (!entry.second.compose.empty())
			projects.insert(entry.second.compose);
	system.WatchCompose(projects);
}

Lease* LeaseBook::FindLive(int64_t id)
{
	auto it = leases.find(id);
	return it == leases.end() ? nullptr : &it->second;
}

Lease* LeaseBook::FindLiveByName(const std::string& name)
{
	for (auto& entry : leases)
		if (entry.second.name == name)
			return &entry.second;
	return nullptr;
}

HolderStatus LeaseBook::HolderOf(const Lease& lease, const std::optional<ProcessKey>& caller)
{
	if (!lease.holder)
		return HolderStatus::Unknown;
	if (caller && *caller == *lease.holder)
		return HolderStatus::ThisSession;
	return system.IsAlive(*lease.holder) ? HolderStatus::Alive : HolderStatus::Gone;
}

bool LeaseBook::HolderAliveInSample(const Lease& lease) const
{
	if (!lease.holder)
		return true;
	for (const ProcessSample& process : last.processes)
		if (process.key == *lease.holder)
			return true;
	return false;
}

// Invariants: one live lease per name (every caller checks FindLiveByName first, and this is the only place leases
// are created); lease IDs are never reused (nextLeaseId only grows).
Lease& LeaseBook::CreateLease(const std::string& name, const AcquireRequest& request, const ResourceValues& reserve, const std::optional<ProcessKey>& holder)
{
	int64_t now = clock.Now();
	Lease lease;
	lease.id			= nextLeaseId++;
	lease.name			= name;
	lease.holder		= holder;
	lease.estimate		= { *request.want.ram, *request.want.cpu, *request.want.gpu, *request.want.vram };
	lease.reserve		= reserve;
	lease.what			= request.what;
	lease.compose		= ToLower(request.compose);
	lease.grantedAt		= now;
	lease.grantedTicks	= clock.NowTicks();
	lease.endsAt		= now + *request.forSeconds;
	lease.lastRenew		= now;
	lease.lastProgressAt = now;
	if (!lease.compose.empty())
	{
		for (const ProcessSample& process : last.processes)
			if (GlobMatch("vmmem*", process.exe))
				lease.vmmemBaseline += process.ram;
	}
	Lease& stored = leases[lease.id] = lease;
	Touch();
	Note("granted lease " + std::to_string(lease.id) + " " + lease.name + " " + Describe(lease) + (holder ? "" : " (holder not found)"));

	if (!stored.compose.empty())
		WatchStacks();
	return stored;
}

Reply LeaseBook::GrantedReply(const Lease& lease, bool historyRaised, bool holderFound)
{
	int tier = TierOf(lease.reserve, !lease.compose.empty());
	std::string keep = FormatAmount(kRam, config.limits[kRam].keepFree[tier]);
	Reply reply = MakeReply(ReplyStatus::Granted, "granted", "lease " + std::to_string(lease.id) + ", " + Describe(lease)
		+ " until " + clock.FormatClock(lease.endsAt) + " (" + TierName(tier) + ": " + keep + " stays free)");
	if (historyRaised)
		reply.text += kIndent + std::string("Held: ") + DescribeValues(lease.reserve) + ", since past runs of this task used more than the estimate.";
	if (!holderFound)
		reply.text += kIndent + std::string("No Claude Code process found above this command: renew every 5 minutes (AgentLease renew --lease ")
			+ std::to_string(lease.id) + "), or run the work with AgentLease run.";
	reply.data = LeaseJson(lease, holderFound ? HolderStatus::ThisSession : HolderStatus::Unknown);
	return reply;
}

// Reserves and history

ResourceValues LeaseBook::ReserveFor(const std::string& name, const ResourceValues& estimate, bool& historyRaised) const
{
	historyRaised = false;
	ResourceValues reserve = estimate;
	auto it = history.find(TaskOf(name));
	if (it == history.end() || it->second.count == 0)
		return reserve;
	const HistoryEntry& entry = it->second;
	ResourceValues total = { (double)last.ramTotal, last.cpuCores, 100, (double)last.vramTotal };
	// Memory only (RAM and VRAM: running out is what breaks the PC). CPU and GPU peaks are one busy moment: a build
	// that once took 15 of 16 cores would make every later run of it impossible to grant, while sharing cores only
	// slows things down. Those stay at the agent's estimate.
	for (int r : { kRam, kVram })
	{
		// 1 or 2 runs: the highest peak; 3 or more: the average plus twice the spread.
		double expected = entry.count < 3 ? entry.highest[r] : entry.mean[r] + 2 * entry.spread[r];
		// History alone never asks for more than a big task could get with every lease ended (what programs outside any
		// lease use stays): otherwise it would wait for good, e.g. VRAM the desktop always holds.
		if (last.at != 0 && total[r] > 0)
		{
			double used = r == kRam ? (double)(last.ramTotal - last.ramAvailable) : (double)last.vramUsed;
			for (const auto& lease : leases)
				used -= lease.second.actual[r];
			expected = std::min(expected, total[r] - config.limits[r].keepFree[kBig] - std::max(0.0, used));
		}
		if (expected > reserve[r])
		{
			if (expected > reserve[r] * 1.05 + kMB)
				historyRaised = true;
			reserve[r] = expected;
		}
	}
	return reserve;
}

void LeaseBook::RecordHistory(const Lease& lease)
{
	HistoryEntry& entry = history[TaskOf(lease.name)];
	entry.count++;
	for (int r = 0; r < kResourceCount; r++)
	{
		double peak = lease.peak[r];
		// GPU use is only measured while the GPU is watched (the dialog open, a GPU lease): a CPU task's few MB of VRAM
		// seen then would make every later run of it a big GPU task.
		if (lease.estimate[r] <= 0 && ((r == kVram && peak < kGpuNoiseVram) || (r == kGpu && peak < kGpuNoisePercent)))
			peak = 0;
		if (entry.count == 1)
		{
			entry.mean[r] = peak;
			entry.spread[r] = 0;
		}
		else
		{
			double difference = peak - entry.mean[r];
			entry.mean[r] += kHistoryWeight * difference;
			entry.spread[r] = (1 - kHistoryWeight) * entry.spread[r] + kHistoryWeight * std::fabs(difference);
		}
		entry.highest[r] = std::max(entry.highest[r], peak);
	}
}

// Tiers and the budget

int LeaseBook::TierOf(const ResourceValues& values, bool compose) const
{
	int tier = compose ? kBig : kSmall;
	for (int r = 0; r < kResourceCount; r++)
	{
		if (values[r] <= 0)
			continue;
		if (values[r] >= config.limits[r].bigFrom)
			tier = kBig;
		else if (values[r] >= config.limits[r].mediumFrom)
			tier = std::max(tier, (int)kMedium);
	}
	return tier;
}

std::string LeaseBook::TierWhy(const ResourceValues& values, bool compose) const
{
	int tier = TierOf(values, compose);
	if (tier == kBig)
	{
		if (values[kGpu] > 0 && values[kGpu] >= config.limits[kGpu].bigFrom)		return " (uses the GPU)";
		if (values[kVram] > 0 && values[kVram] >= config.limits[kVram].bigFrom)	return " (uses VRAM)";
		if (compose)															return " (a whole stack)";
		if (values[kCpu] >= config.limits[kCpu].bigFrom)						return " (" + FormatCores(values[kCpu]) + ")";
	}
	if (tier == kMedium && values[kCpu] >= config.limits[kCpu].mediumFrom && values[kRam] < config.limits[kRam].mediumFrom)
		return " (high CPU)";
	return "";
}

ResourceValues LeaseBook::Counts(const Lease& lease) const
{
	ResourceValues counts;
	for (int r = 0; r < kResourceCount; r++)
		counts[r] = std::max(lease.reserve[r], lease.actual[r]);
	return counts;
}

std::string LeaseBook::FormatAmount(int resource, double value) const
{
	if (resource == kRam || resource == kVram)
		return FormatBytes((int64_t)std::max(0.0, value));
	if (resource == kCpu)
		return FormatCores(std::round(std::max(0.0, value) * 10) / 10);
	char buffer[16];
	snprintf(buffer, sizeof(buffer), "%.0f %%", std::max(0.0, value));
	return buffer;
}

std::string LeaseBook::DescribeValues(const ResourceValues& values) const
{
	std::string text = FormatAmount(kRam, values[kRam]) + " / " + FormatAmount(kCpu, values[kCpu]);
	if (values[kGpu] > 0)
		text += ", GPU " + FormatAmount(kGpu, values[kGpu]);
	if (values[kVram] > 0)
		text += ", " + FormatAmount(kVram, values[kVram]) + " VRAM";
	return text;
}

std::optional<LeaseBook::Refusal> LeaseBook::Admit(const std::string& name, const ResourceValues& reserve, bool compose, const Lease* replacing, bool brief)
{
	int tier = TierOf(reserve, compose);
	std::string task = std::string(TierName(tier)) + " task" + TierWhy(reserve, compose);

	// More than the PC could give even when idle: said first, before game mode or family limits, so it is never queued.
	ResourceValues total = { (double)last.ramTotal, last.cpuCores, 100, (double)last.vramTotal };
	for (int r = 0; r < kResourceCount && last.at != 0; r++)
	{
		double keep = config.limits[r].keepFree[tier];
		if ((r == kRam || reserve[r] > 0) && total[r] > 0 && reserve[r] > total[r] - keep)
			return Refusal{ Refusal::Never, task + ": needs " + FormatAmount(r, reserve[r]) + (r == kRam ? "" : std::string(" ") + ResourceName(r))
				+ (keep > 0 ? " and " + FormatAmount(r, keep) + " must stay free" : std::string()) + ", but this PC has " + FormatAmount(r, total[r])
				+ " in all: it can never be granted. Ask for less." };
	}

	// The owner first: leases heavy on what the running game needs wait.
	if (game.Active())
	{
		std::vector<std::string> overlap;
		for (int r = 0; r < kResourceCount; r++)
		{
			bool heavy = (r == kGpu || r == kVram) ? reserve[r] > 0 : reserve[r] >= config.limits[r].mediumFrom;
			if (r == kRam && compose)
				heavy = true;
			if (heavy && game.Needs()[r])
				overlap.push_back(ResourceName(r));
		}
		if (!overlap.empty())
		{
			std::string when = game.State() == GameState::Lingering
				? " (it just closed; game mode ends " + clock.FormatClock(game.LingerEnds()) + ")"
				: " (since " + clock.FormatClock(game.Since()) + ")";
			return Refusal{ Refusal::Game, task + ": " + game.Who() + when + ", and it needs the " + JoinList(overlap) + " this task would use." };
		}
	}

	// Family limits (a re-claim that raises a lease is checked as if that lease weren't held yet)
	{
		std::string family = FamilyOf(name);
		int count = 0, big = 0;
		for (const auto& entry : leases)
		{
			if (FamilyOf(entry.second.name) != family || &entry.second == replacing)
				continue;
			count++;
			if (TierOf(entry.second.reserve, !entry.second.compose.empty()) == kBig)
				big++;
		}
		if (count >= config.familyMaxLeases)
			return Refusal{ Refusal::Family, family + " already holds " + std::to_string(count) + " leases, the most one session and its helpers may hold at once." };
		if (tier == kBig && big >= config.familyMaxBig)
			return Refusal{ Refusal::Family, task + ": " + family + " already holds a big lease, the most one session and its helpers may hold at once." };
	}

	// The budget: what is free now, minus what granted leases hold but don't use yet.
	// No sample yet (just started, or the first listing failed): nothing can be judged, so nothing is granted. It
	// doesn't hold anyone back, and a waiter is served by the first sample.
	if (last.at == 0)
		return Refusal{ Refusal::Measuring, task + ": the PC is being measured; it's known within a few seconds: try again then"
			+ std::string(replacing ? "." : ", or add --wait.") };
	ResourceValues free =
	{
		(double)last.ramAvailable,
		last.cpuCores - cpuSmoothed,
		100 - last.gpuUsed,
		(double)(last.vramTotal - last.vramUsed),
	};
	ResourceValues freeWithoutLeases = free;	// what would be free if every lease ended: the rest is outside any lease
	for (const auto& entry : leases)
	{
		if (&entry.second == replacing)
			continue;	// its own use is already counted through `need` below
		for (int r = 0; r < kResourceCount; r++)
			freeWithoutLeases[r] += entry.second.actual[r];
		for (int r = 0; r < kResourceCount; r++)
			free[r] -= std::max(0.0, entry.second.reserve[r] - entry.second.actual[r]);
	}
	// Every shortage is collected, so a waiter is known to be short of all it needs (the queue holds back only those
	// asking for the same). The first one found gives the reply its text.
	uint32_t shortOf = 0;
	uint32_t blocksOf = 0;		// shortages leases cause: only these hold back the requests behind it
	bool onlyOutside = true;	// short even with every lease ended, for each shortage: waiting on programs outside leases
	std::string text;
	auto shortage = [&](uint32_t mask, bool outside, const std::string& why, int culpritsOf)
	{
		if (text.empty())
		{
			text = why;
			std::string culprits = brief ? std::string() : Culprits(culpritsOf);
			text += culprits.empty() ? "." : ":" + culprits;
		}
		shortOf |= mask;
		if (!outside)
			blocksOf |= mask;
		onlyOutside = onlyOutside && outside;
	};

	// A GPU task starts only while little VRAM is in use (counting what other leases hold but don't use yet). A raise
	// of a running lease is held to it only when it raises the GPU or VRAM, and its own use doesn't count.
	bool startsGpu = reserve[kGpu] > 0 || reserve[kVram] > 0;
	if (replacing)
		startsGpu = reserve[kGpu] > replacing->reserve[kGpu] || reserve[kVram] > replacing->reserve[kVram];
	if (startsGpu && total[kVram] > 0 && config.gpuStartVramUsed > 0)
	{
		double used = total[kVram] - free[kVram] - (replacing ? replacing->actual[kVram] : 0);
		if (used > (double)config.gpuStartVramUsed)
			shortage(GpuMask(), total[kVram] - freeWithoutLeases[kVram] > (double)config.gpuStartVramUsed,
				task + ": " + FormatAmount(kVram, used) + " of VRAM is in use, and a GPU task starts only while at most "
				+ FormatAmount(kVram, (double)config.gpuStartVramUsed) + " is", kVram);
	}
	for (int r = 0; r < kResourceCount; r++)
	{
		bool asks = r == kRam || reserve[r] > 0;
		if (!asks || total[r] <= 0)
			continue;
		// GPU % is only measured while a GPU lease or waiter exists (it costs): until then the GPU would look idle. When
		// it's already short of something else, that is the answer; the reading comes while it waits.
		if (r == kGpu && last.gpuMeasurable && !last.gpuDetail)
		{
			gpuAskedAt = clock.Now();	// measure it from the next samples, also for a request that doesn't wait
			if (shortOf)
				continue;
			return Refusal{ Refusal::Measuring, task + ": the GPU's use is being measured; it's known within a few seconds: try again then"
				+ std::string(replacing ? "." : ", or add --wait.") };
		}
		double need = replacing ? std::max(0.0, reserve[r] - replacing->actual[r]) : reserve[r];
		double keep = config.limits[r].keepFree[tier];
		if (free[r] - need >= keep)
			continue;
		// Short even if every lease ended: it waits on programs no lease holds (the owner's, Windows), which may never
		// shrink. It may wait, but it doesn't hold up the requests behind it.
		shortage(1u << r, freeWithoutLeases[r] - need < keep, task + ": needs " + FormatAmount(r, reserve[r])
			+ (r == kRam ? "" : std::string(" ") + ResourceName(r)) + (keep > 0 ? " and " + FormatAmount(r, keep) + " must stay free" : std::string())
			+ "; " + FormatAmount(r, free[r]) + " is free now", r);
	}
	if (shortOf)
		return Refusal{ onlyOutside ? Refusal::Outside : Refusal::Budget, text, onlyOutside ? shortOf : blocksOf };
	return std::nullopt;
}

std::string LeaseBook::Culprits(int resource) const
{
	struct Item { std::string label; double value; std::string tag; };
	std::vector<Item> items;
	auto valueOf = [resource](const ProcessSample& process) -> double
	{
		switch (resource)
		{
		case kRam:	return (double)process.ram;
		case kCpu:	return process.cpu;
		case kGpu:	return process.gpu;
		default:	return (double)process.vram;
		}
	};

	std::set<uint32_t> owned;
	for (const auto& entry : leases)
	{
		const Lease& lease = entry.second;
		for (const ProcessKey& key : lease.work)
			owned.insert(key.pid);
		items.push_back({ lease.name + " lease " + std::to_string(lease.id), Counts(lease)[resource], "until " + clock.FormatClock(lease.endsAt) });
	}

	std::map<std::string, Item> grouped;	// games and expected programs, one line each
	std::map<std::string, int> groupCount;
	for (const ProcessSample& process : last.processes)
	{
		if (owned.count(process.key.pid))
			continue;
		if (config.simulation.enabled && !MatchesAny(config.simulation.count, process.exe))
			continue;
		double value = valueOf(process);
		if (value <= 0)
			continue;
		const WatchEntry* watched = nullptr;
		for (const WatchEntry& entry : config.watchList)
			if (GameMode::EntryMatches(entry, process.exe))
				watched = &entry;
		if (watched)
		{
			Item& item = grouped["watched:" + watched->name];
			item.label = watched->name;
			item.value += value;
			item.tag = "watch list";
			groupCount["watched:" + watched->name]++;
		}
		else if (MatchesAny(config.expected, process.exe))
		{
			Item& item = grouped["expected:" + process.exe];
			item.label = process.exe;
			item.value += value;
			item.tag = "expected";
			groupCount["expected:" + process.exe]++;
		}
		else
			items.push_back({ process.exe + " pid " + std::to_string(process.key.pid), value, "no agent owns it" });
	}
	for (auto& entry : grouped)
	{
		int count = groupCount[entry.first];
		if (count > 1)
			entry.second.label += " (" + std::to_string(count) + " processes)";
		items.push_back(entry.second);
	}

	double floor = resource == kCpu ? 1.0 : resource == kGpu ? 10.0 : (double)config.listAbove;
	items.erase(std::remove_if(items.begin(), items.end(), [floor](const Item& item) { return item.value < floor; }), items.end());
	std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.value > b.value; });
	if (items.size() > kCulpritLines)
		items.resize(kCulpritLines);

	std::string text;
	for (const Item& item : items)
		text += kIndent + std::string("  ") + Pad(item.label, 28) + Pad(FormatAmount(resource, item.value), 10) + item.tag;
	return text;
}

// Observation

void LeaseBook::Observe(const MachineSample& raw)
{
	MachineSample sample = raw;
	const Simulation& sim = config.simulation;
	if (sim.enabled)
	{
		// Test only: the machine is as big as the simulation says, and only matching programs use it.
		int64_t ram = 0, vram = 0;
		double cpu = 0;
		for (const ProcessSample& process : sample.processes)
		{
			if (!MatchesAny(sim.count, process.exe))
				continue;
			ram += process.ram;
			cpu += process.cpu;
			vram += process.vram;
		}
		sample.ramTotal		= sim.ramTotal;
		sample.ramAvailable	= std::max<int64_t>(0, sim.ramTotal - ram);
		sample.cpuCores		= sim.cpuCores;
		sample.cpuUsed		= cpu;
		sample.vramTotal	= sim.vramTotal;
		sample.vramUsed		= sim.vramUsed + vram;
		sample.gpuUsed		= sim.gpuUsed;
		sample.gpuDetail	= true;
		sample.gpuMeasurable	= true;
	}
	// A failed process listing comes back empty: judged on it, every holder would look gone and every lease would end.
	if (sample.processes.empty())
	{
		Note("a sample came back without processes; skipped");
		return;
	}
	cpuSmoothed = last.at == 0 ? sample.cpuUsed : (cpuSmoothed + sample.cpuUsed) / 2;
	last = std::move(sample);

	Attribute(last);

	std::set<uint32_t> owned;
	for (const auto& entry : leases)
		for (const ProcessKey& key : entry.second.work)
			owned.insert(key.pid);
	// A command AgentLease run just started is still on its way into its lease's job: not the owner's game.
	std::set<uint32_t> agentLeases;
	for (const ProcessSample& process : last.processes)
		if (process.exe == "agentlease.exe")
			agentLeases.insert(process.key.pid);
	for (const ProcessSample& process : last.processes)
		if (agentLeases.count(process.parentPid))
			owned.insert(process.key.pid);
	bool wasActive = game.Active();
	game.Observe(last, owned, config, last.at);
	if (game.Active() != wasActive)
		Note(game.Active() ? "game mode on: " + game.Who() : "game mode off");

	CheckLiveness(last);
	ServeQueue();
	Availability now = JudgeAvailability();
	if (now != availability)
	{
		availability = now;
		Note(std::string("tray: ") + AvailabilityText(now));
	}
	Prune();
}

void LeaseBook::Attribute(const MachineSample& sample)
{
	std::map<uint32_t, size_t> index;
	for (size_t i = 0; i < sample.processes.size(); i++)
		index[sample.processes[i].key.pid] = i;

	std::map<uint32_t, int64_t> inJob;
	for (const auto& job : sample.jobs)
		for (const ProcessKey& key : job.second)
			inJob[key.pid] = job.first;

	auto present = [&](const ProcessKey& key)
	{
		auto it = index.find(key.pid);
		return it != index.end() && sample.processes[it->second].key == key;
	};

	// A process keeps the lease it was given while it runs, so work stays attributed after its agent dies or another
	// session adopts the lease. AgentLease run jobs override.
	std::map<uint32_t, int64_t> assigned;
	std::map<int64_t, std::vector<ProcessKey>> before;
	for (auto& entry : leases)
	{
		before[entry.first] = entry.second.work;
		for (const ProcessKey& key : entry.second.work)
			if (present(key))
				assigned[key.pid] = entry.first;
		entry.second.work.clear();
		entry.second.actual = {};
	}
	for (const auto& job : sample.jobs)
	{
		Lease* lease = FindLive(job.first);
		if (!lease)
			continue;
		lease->usesJob = true;
		for (const ProcessKey& key : job.second)
			if (present(key))
				assigned[key.pid] = job.first;
	}

	std::vector<std::vector<size_t>> children(sample.processes.size());
	for (size_t i = 0; i < sample.processes.size(); i++)
	{
		auto parent = index.find(sample.processes[i].parentPid);
		if (parent == index.end() || parent->second == i)
			continue;
		if (sample.processes[parent->second].key.startTime > sample.processes[i].key.startTime)
			continue;	// the parent ID was reused by a newer process
		children[parent->second].push_back(i);
	}

	// Children of an attributed process belong to the same lease.
	{
		std::vector<std::pair<size_t, int64_t>> stack;
		for (const auto& entry : assigned)
			stack.push_back({ index[entry.first], entry.second });
		while (!stack.empty())
		{
			auto [i, leaseId] = stack.back();
			stack.pop_back();
			for (size_t child : children[i])
			{
				uint32_t pid = sample.processes[child].key.pid;
				if (assigned.count(pid) || sample.processes[child].exe == "agentlease.exe")
					continue;
				assigned[pid] = leaseId;
				stack.push_back({ child, leaseId });
			}
		}
	}

	// New processes under the holder's Claude Code started after the grant: each to the latest lease of that holder
	// granted before it started.
	std::map<ProcessKey, std::vector<Lease*>> byHolder;
	for (auto& entry : leases)
		if (entry.second.holder && !entry.second.usesJob)
			byHolder[*entry.second.holder].push_back(&entry.second);
	for (auto& group : byHolder)
	{
		auto root = index.find(group.first.pid);
		if (root == index.end() || sample.processes[root->second].key != group.first)
			continue;
		std::vector<Lease*>& holderLeases = group.second;
		std::sort(holderLeases.begin(), holderLeases.end(), [](const Lease* a, const Lease* b) { return a->grantedTicks < b->grantedTicks; });
		std::vector<size_t> stack(children[root->second].begin(), children[root->second].end());
		while (!stack.empty())
		{
			size_t i = stack.back();
			stack.pop_back();
			const ProcessSample& process = sample.processes[i];
			// AgentLease and what it starts (its console; a run command is in a job) are not the lease's work.
			if (process.exe == "agentlease.exe")
				continue;
			for (size_t child : children[i])
				stack.push_back(child);
			if (inJob.count(process.key.pid) || assigned.count(process.key.pid))
				continue;
			Lease* owner = nullptr;
			for (Lease* lease : holderLeases)
				if (lease->grantedTicks <= process.key.startTime)
					owner = lease;
			if (owner)
				assigned[process.key.pid] = owner->id;
		}
	}
	for (const auto& entry : assigned)
		if (Lease* lease = FindLive(entry.second))
			lease->work.push_back(sample.processes[index[entry.first]].key);
	// The state file keeps each lease's processes, so a restarted broker picks its work up again: save when they change.
	for (auto& entry : leases)
	{
		std::vector<ProcessKey> now = entry.second.work;
		std::sort(now.begin(), now.end());
		std::sort(before[entry.first].begin(), before[entry.first].end());
		if (now != before[entry.first])
			Touch();
	}

	// Sum what each lease uses
	int composeLeases = 0;
	int64_t vmmem = 0;
	for (const auto& entry : leases)
		if (!entry.second.compose.empty())
			composeLeases++;
	if (composeLeases)
		for (const ProcessSample& process : sample.processes)
			if (GlobMatch("vmmem*", process.exe))
				vmmem += process.ram;

	for (auto& entry : leases)
	{
		Lease& lease = entry.second;
		uint64_t io = 0;
		int suspended = 0;
		for (const ProcessKey& key : lease.work)
		{
			auto it = index.find(key.pid);
			if (it == index.end())
				continue;
			const ProcessSample& process = sample.processes[it->second];
			lease.actual[kRam]	+= (double)process.ram;
			lease.actual[kCpu]	+= process.cpu;
			lease.actual[kGpu]	+= process.gpu;
			lease.actual[kVram]	+= (double)process.vram;
			io += process.io;
			if (process.suspended)
				suspended++;
		}
		lease.workSuspended = !lease.work.empty() && suspended == (int)lease.work.size();

		bool stackRunning = false;
		lease.stackUnknown = false;
		if (!lease.compose.empty())
		{
			auto stack = sample.compose.find(lease.compose);
			if (stack != sample.compose.end())
			{
				stackRunning = stack->second.known && stack->second.running > 0;
				lease.stackUnknown = !stack->second.known;
				// One stack: charge WSL's growth since the grant. Several: they can't be split, use container numbers.
				if (composeLeases == 1)
					lease.actual[kRam] += (double)std::max<int64_t>(0, vmmem - lease.vmmemBaseline);
				else if (stack->second.ramKnown)
					lease.actual[kRam] += (double)stack->second.ram;
			}
		}

		for (int r = 0; r < kResourceCount; r++)
			lease.peak[r] = std::max(lease.peak[r], lease.actual[r]);

		bool alive = !lease.work.empty() || stackRunning;
		if (alive)
		{
			if (!lease.workSeen)
				Touch();
			lease.workSeen = true;
			lease.lastWorkAt = sample.at;
			if (lease.actual[kCpu] > 0.02 || io != lease.lastIo)
				lease.lastProgressAt = sample.at;
		}
		else
			lease.lastProgressAt = sample.at;
		lease.lastIo = io;

		if (lease.holder)
		{
			auto it = index.find(lease.holder->pid);
			lease.holderSuspended = it != index.end() && sample.processes[it->second].suspended;
		}
	}
}

void LeaseBook::CheckLiveness(const MachineSample& sample)
{
	int64_t now = sample.at;
	const Timings& t = config.timings;
	std::vector<int64_t> ids;
	for (const auto& entry : leases)
		ids.push_back(entry.first);

	for (int64_t id : ids)
	{
		Lease* lease = FindLive(id);
		if (!lease)
			continue;
		std::string label = lease->name + " (lease " + std::to_string(id) + ")";
		// Docker hasn't answered for its stack yet (just started, restarting): not "stopped", for a grace only, so a
		// stopped Docker Desktop doesn't keep the lease forever.
		bool unknownHolds = lease->stackUnknown && now - (lease->workSeen ? lease->lastWorkAt : lease->grantedAt) < t.neverStartedGrace;
		bool workAlive = (lease->lastWorkAt == now && lease->workSeen) || unknownHolds;
		bool holderAlive = HolderAliveInSample(*lease);

		// Overrun and over-claim notices first: ending the lease below would lose them.
		if (now > lease->endsAt + t.overrunOwnerNotice && !lease->overrunNoticed)
		{
			lease->overrunNoticed = true;
			Notify(label + " is " + FormatDuration(now - lease->endsAt) + " past its stated time (until " + clock.FormatClock(lease->endsAt) + "). Nothing was stopped.");
		}
		if (!lease->overClaimNoticed && lease->actual[kRam] > lease->reserve[kRam] * (1 + config.overClaimMargin)
			&& lease->actual[kRam] - lease->reserve[kRam] > std::min(kOverClaimFloor, (double)config.listAbove))
		{
			lease->overClaimNoticed = true;
			Notify(label + " uses " + FormatBytes((int64_t)lease->actual[kRam]) + ", over its claim of " + FormatBytes((int64_t)lease->reserve[kRam]) + ".");
		}

		if (lease->state == LeaseState::Active)
		{
			if (lease->holder && !holderAlive)
			{
				if (workAlive)
				{
					Transition(*lease, LeaseState::Orphaned, "its agent is gone, work still running");
					Notify(label + ": its agent is gone while its work runs. Another session of " + ProjectOf(lease->name)
						+ " can adopt it until " + clock.FormatClock(now + t.adoptWindow) + "; then it's freed.");
				}
				else
					Transition(*lease, LeaseState::Ended, "its agent is gone");
				continue;
			}
			// Without a holder there is no tree to watch: renewals keep the lease instead (stale below).
			if (lease->holder && !lease->workSeen && !unknownHolds && now - lease->grantedAt >= t.neverStartedGrace)
			{
				Transition(*lease, LeaseState::Ended, "no work started under it");
				continue;
			}
			if (lease->workSeen && !workAlive && now - lease->lastWorkAt >= t.workEndedGrace)
			{
				Transition(*lease, LeaseState::Ended, "its work ended, no release followed");
				Notify(label + " didn't release after its work ended (unresponsive agent?); it was freed.");
				continue;
			}
			if (!lease->holder && !workAlive && now - lease->lastRenew >= 2 * t.renewInterval)
			{
				Transition(*lease, LeaseState::Ended, "stale: no renewal");
				continue;
			}
		}
		else if (lease->state == LeaseState::Orphaned)
		{
			if (!workAlive)
				Transition(*lease, LeaseState::Ended, "its work ended while orphaned");
			else if (now - lease->orphanedAt >= t.adoptWindow)
			{
				Transition(*lease, LeaseState::Ended, "not adopted in time");
				Notify(label + " wasn't adopted; it was freed and its programs now show as \"no agent owns it\".");
			}
		}
	}
}

void LeaseBook::ServeQueue()
{
	if (queue.empty())
		return;
	std::vector<Waiter*> order;
	for (Waiter& waiter : queue)
		if (!waiter.result)
			order.push_back(&waiter);
	auto served = [this](const Waiter* waiter)
	{
		auto it = familyServed.find(FamilyOf(waiter->name));
		return it == familyServed.end() ? 0 : it->second;
	};
	// Owner first, then sessions, then helpers; within a rank the family served longest ago, then first come.
	std::stable_sort(order.begin(), order.end(), [&](const Waiter* a, const Waiter* b)
	{
		if (a->rank != b->rank)
			return a->rank < b->rank;
		int64_t servedA = served(a), servedB = served(b);
		if (servedA != servedB)
			return servedA < servedB;
		return a->ticket < b->ticket;
	});

	int place = 1;
	uint32_t blocked = 0;	// what earlier waiters are short of: later ones asking for it may not pass them
	for (Waiter* waiter : order)
	{
		if (Lease* taken = FindLiveByName(waiter->name))
		{
			waiter->result = MakeReply(ReplyStatus::Exists, "exists", waiter->name + " holds lease " + std::to_string(taken->id)
				+ " now." + kIndent + "If this is your work: AgentLease reclaim --name " + waiter->name + " --lease " + std::to_string(taken->id));
			continue;
		}
		// Its reserve is worked out again against the machine as it is now, held back or not (the owner may let it
		// through, and the tray shows it): history's cap moves with what runs outside leases, and a waiter queued
		// before the first sample had no cap at all.
		const ResourceRequest& want = waiter->request.want;
		waiter->reserve = ReserveFor(waiter->name, { *want.ram, *want.cpu, *want.gpu, *want.vram }, waiter->historyRaised);
		if (blocked & AskMask(waiter->reserve))
		{
			waiter->place = place++;
			waiter->reason = "waiting for an earlier request";
			waiter->blocking = false;	// the earlier waiter holds newcomers itself (shortOf only counts while blocking)
			continue;
		}
		auto refusal = Admit(waiter->name, waiter->reserve, !waiter->request.compose.empty(), nullptr);
		if (!refusal)
		{
			int64_t waited = clock.Now() - waiter->since;
			Lease& lease = CreateLease(waiter->name, waiter->request, waiter->reserve, waiter->holder);
			waiter->result = GrantedReply(lease, waiter->historyRaised, waiter->holder.has_value());
			waiter->result->text.insert(waiter->result->text.find('\n') == std::string::npos ? waiter->result->text.size() : waiter->result->text.find('\n'),
				" after waiting " + FormatDuration(waited));
			familyServed[FamilyOf(waiter->name)] = clock.Now();
			continue;
		}
		if (refusal->kind == Refusal::Never)
		{
			// The machine or the limits changed since it queued: waiting can't help it, and it mustn't hold up the rest.
			waiter->result = MakeReply(ReplyStatus::Refused, "refused", refusal->text);
			continue;
		}
		waiter->place = place++;
		waiter->reason = WaitingReason(*refusal);
		waiter->blocking = refusal->kind == Refusal::Budget;
		waiter->shortOf = refusal->shortOf;
		if (waiter->blocking)
			blocked |= waiter->shortOf;
	}
}

// Why a waiter waits, as it and the tray see it: a measurement it waits for isn't something to try again.
std::string LeaseBook::WaitingReason(const Refusal& refusal)
{
	if (refusal.kind == Refusal::Measuring)
		return refusal.text.substr(0, refusal.text.find(':')) + ": waiting for the first reading (a few seconds).";
	return refusal.text;
}

// A request doesn't pass a waiter that the queue serves before it (higher rank; or the same rank, its family served no
// more recently) and that is short of something it asks for (`asks`, a mask). The same order as ServeQueue's, so
// asking with or without --wait gets the same answer.
std::optional<LeaseBook::Refusal> LeaseBook::QueueAhead(const std::string& name, int rank, uint32_t asks) const
{
	auto servedAt = [this](const std::string& waiterName)
	{
		auto it = familyServed.find(FamilyOf(waiterName));
		return it == familyServed.end() ? 0 : it->second;
	};
	for (const Waiter& waiter : queue)
	{
		bool ahead = waiter.rank < rank || (waiter.rank == rank && servedAt(waiter.name) <= servedAt(name));
		if (!waiter.result && ahead && waiter.blocking && (waiter.shortOf & asks))
			return Refusal{ Refusal::Budget, "earlier requests are waiting for the same resources.", waiter.shortOf & asks };
	}
	return std::nullopt;
}

// What a request asks for, as a mask of resources: RAM always; a GPU task (GPU % or VRAM) counts as asking for both.
uint32_t LeaseBook::AskMask(const ResourceValues& values)
{
	uint32_t mask = 1u << kRam;
	if (values[kCpu] > 0)
		mask |= 1u << kCpu;
	if (values[kGpu] > 0 || values[kVram] > 0)
		mask |= GpuMask();
	return mask;
}

// Per resource for the window: the PC's total use, the agents' share and who, and a shade: red when agents can't get
// a normal amount of it now (or the owner's game needs it), orange while an agent uses it, else blue.
std::vector<BookView::ResourceRow> LeaseBook::ResourceRows() const
{
	using Row = BookView::ResourceRow;
	std::vector<Row> rows;
	if (last.at == 0)
		return rows;
	ResourceValues total = { (double)last.ramTotal, last.cpuCores, 100, (double)last.vramTotal };
	ResourceValues used = { (double)(last.ramTotal - last.ramAvailable), cpuSmoothed, last.gpuUsed, (double)last.vramUsed };
	ResourceValues agents{}, held{};	// what leases use; what they hold but don't use yet
	std::array<std::vector<std::pair<double, std::string>>, kResourceCount> who;
	for (const auto& entry : leases)
	{
		const Lease& lease = entry.second;
		for (int r = 0; r < kResourceCount; r++)
		{
			agents[r] += lease.actual[r];
			held[r] += std::max(0.0, lease.reserve[r] - lease.actual[r]);
			if (lease.actual[r] > kAgentShownFloor[r])
				who[r].push_back({ lease.actual[r], lease.name });
		}
	}
	// A normal task's share of each resource: what agents can't get now makes the bar red.
	ResourceValues normal = { config.limits[kRam].mediumFrom, 1, 0, 0 };
	for (int r = 0; r < kResourceCount; r++)
	{
		Row row;
		row.name = ResourceName(r);
		row.known = total[r] > 0 && (r != kGpu || last.gpuDetail);
		if (row.known)
		{
			row.used = std::clamp(used[r] / total[r], 0.0, 1.0);
			row.agentsUsed = std::clamp(agents[r] / total[r], 0.0, row.used);
		}
		switch (r)
		{
		case kRam:	row.amount = FormatAmount(r, used[r]) + " of " + FormatAmount(r, total[r]) + " used"; break;
		case kCpu:
		{
			char text[48];
			snprintf(text, sizeof(text), "%.1f of %.0f cores busy", used[r], total[r]);
			row.amount = text;
			break;
		}
		case kGpu:	row.amount = row.known ? FormatAmount(r, used[r]) + " busy" : "not measured"; break;
		default:	row.amount = total[r] > 0 ? FormatAmount(r, used[r]) + " of " + FormatAmount(r, total[r]) + " used" : "no graphics card memory reported"; break;
		}
		std::sort(who[r].rbegin(), who[r].rend());
		if (who[r].empty())
			row.agents = "no agent";
		else
		{
			row.agents = "agents " + FormatAmount(r, agents[r]) + ": " + who[r][0].second;
			if (who[r].size() > 1)
				row.agents += " and " + std::to_string(who[r].size() - 1) + " more";
		}
		double free = total[r] - used[r] - held[r];
		bool noRoom = false;
		if (game.Active() && game.Needs()[r])
			noRoom = true;
		else if (r == kRam || r == kCpu)
			noRoom = free - normal[r] < config.limits[r].keepFree[kMedium];
		else if (total[kVram] > 0)
			noRoom = (double)last.vramUsed + held[kVram] > (double)config.gpuStartVramUsed;	// GPU starts wait (both GPU rows)
		row.shade = noRoom ? Row::NoRoom : !who[r].empty() ? Row::AgentUsing : Row::Idle;
		rows.push_back(row);
	}
	return rows;
}

Availability LeaseBook::JudgeAvailability()
{
	// Not even the owner's own line holds: less RAM free than a small task must leave free, or the VRAM nearly full.
	// (An integrated GPU reports a small dedicated VRAM, e.g. 128 MB: the floor is a tenth of the card there.)
	bool vramLow = last.vramTotal > 0 && (double)(last.vramTotal - last.vramUsed) < std::min(kVramLowFloor, 0.1 * (double)last.vramTotal);
	if ((double)last.ramAvailable < config.limits[kRam].keepFree[kSmall] || vramLow)
		return Availability::PcLow;
	bool waiting = std::any_of(queue.begin(), queue.end(), [](const Waiter& waiter) { return !waiter.result; });
	// A normal task: a medium build (the RAM that makes a task medium, one core, no GPU), asked by nobody's family.
	ResourceValues normal = { config.limits[kRam].mediumFrom, 1, 0, 0 };
	if (game.Active() || waiting || Admit("broker/tray-check", normal, false, nullptr, true))
		return Availability::AgentsFull;
	return leases.empty() ? Availability::Free : Availability::InUse;
}

void LeaseBook::Notify(const std::string& text)
{
	notices.push_back({ nextNotice++, clock.Now(), text });
	while (notices.size() > kNoticeKeepCount)
		notices.pop_front();
	Note("owner notice: " + text);
	Touch();
}

void LeaseBook::AddAgentNotes(Reply& reply, const std::optional<ProcessKey>& caller)
{
	if (!caller)
		return;
	int64_t now = clock.Now();
	for (const auto& entry : leases)
	{
		const Lease& lease = entry.second;
		if (lease.holder && *lease.holder == *caller && now > lease.endsAt)
			reply.text += "\n" + Head("note") + "lease " + std::to_string(lease.id) + " (" + lease.name + ") is past its stated time (until "
				+ clock.FormatClock(lease.endsAt) + "): re-claim with --for, or release it.";
	}
}

// Text

std::string LeaseBook::Describe(const Lease& lease) const
{
	return DescribeValues(lease.estimate);
}

std::string LeaseBook::DescribeHolder(HolderStatus status) const
{
	switch (status)
	{
	case HolderStatus::ThisSession:	return "holder: this session";
	case HolderStatus::Alive:		return "holder alive";
	case HolderStatus::Gone:		return "holder gone";
	default:						return "holder unknown";
	}
}

std::string LeaseBook::DescribeWork(const Lease& lease) const
{
	std::string text;
	if (lease.state == LeaseState::Orphaned)
		text = "orphaned, ";
	if (!lease.work.empty())
	{
		text += "work running (" + std::to_string(lease.work.size()) + (lease.work.size() == 1 ? " process, " : " processes, ")
			+ FormatBytes((int64_t)lease.actual[kRam]) + ")";
		if (lease.workSuspended)
			text += ", suspended";
		else if (last.at - lease.lastProgressAt >= config.timings.hungAfter)
			text += ", no progress for " + FormatDuration(last.at - lease.lastProgressAt);
	}
	else if (!lease.compose.empty() && lease.lastWorkAt == last.at && lease.workSeen)
		text += "stack " + lease.compose + " running";
	else if (lease.workSeen)
		text += "work ended " + clock.FormatClock(lease.lastWorkAt);
	else
		text += "no work yet";
	if (lease.holderSuspended)
		text += ", holder suspended";
	return text;
}

Json LeaseBook::LeaseJson(const Lease& lease, HolderStatus holder) const
{
	static const char* const kHolder[] = { "this-session", "alive", "gone", "unknown" };
	Json item = Json::Object();
	item.Set("lease", lease.id);
	item.Set("name", lease.name);
	item.Set("state", LeaseStateName(lease.state));
	item.Set("holder", kHolder[(int)holder]);
	item.Set("ram", lease.estimate[kRam]);
	item.Set("cpu", lease.estimate[kCpu]);
	item.Set("gpu", lease.estimate[kGpu]);
	item.Set("vram", lease.estimate[kVram]);
	item.Set("reserveRam", lease.reserve[kRam]);
	item.Set("useRam", lease.actual[kRam]);
	item.Set("work", DescribeWork(lease));
	item.Set("processes", (int64_t)lease.work.size());
	item.Set("what", lease.what);
	if (!lease.compose.empty())
		item.Set("compose", lease.compose);
	item.Set("tier", TierName(TierOf(lease.reserve, !lease.compose.empty())));
	item.Set("grantedAt", lease.grantedAt);
	item.Set("endsAt", lease.endsAt);
	return item;
}

Reply LeaseBook::Gone(int64_t leaseId)
{
	std::string id = std::to_string(leaseId);
	auto it = ended.find(leaseId);
	Reply reply;
	if (it != ended.end())
		reply = MakeReply(ReplyStatus::Gone, "gone", "lease " + id + " ended " + clock.FormatClock(it->second.endedAt) + " (" + it->second.reason + "); acquire again.");
	else
		reply = MakeReply(ReplyStatus::Gone, "gone", "lease " + id + " has ended; acquire again.");
	reply.data.Set("lease", leaseId);
	return reply;
}

// Request IDs

std::optional<Reply> LeaseBook::FindRepeat(const std::string& name, const std::string& req)
{
	if (req.empty())
		return std::nullopt;
	auto it = repeats.find(name + "\n" + req);
	if (it == repeats.end())
		return std::nullopt;
	// A repeat of a grant whose lease has ended is a new request, not "granted" for a dead lease.
	if (!FindLive(it->second.reply.data["lease"].AsInt()))
	{
		repeats.erase(it);
		return std::nullopt;
	}
	Reply reply = it->second.reply;
	size_t lineEnd = reply.text.find('\n');
	reply.text.insert(lineEnd == std::string::npos ? reply.text.size() : lineEnd, " (repeat)");
	reply.data.Set("repeat", true);
	return reply;
}

void LeaseBook::StoreRepeat(const std::string& name, const std::string& req, const Reply& reply)
{
	// Only grants: a retry of a refusal or an "exists" is asked again (it may pass now, or queue with --wait); a
	// retry of a grant must get the grant back, not a false "exists" for its own lease.
	if (req.empty() || reply.status != ReplyStatus::Granted)
		return;
	repeats[name + "\n" + req] = { clock.Now(), reply };
}

void LeaseBook::Prune()
{
	int64_t now = clock.Now();
	for (auto it = repeats.begin(); it != repeats.end();)
		it = now - it->second.at > kRepeatKeepSeconds ? repeats.erase(it) : std::next(it);

	bool pruned = false;
	for (auto it = ended.begin(); it != ended.end();)
	{
		bool old = now - it->second.endedAt > kTombstoneKeepSeconds || ended.size() > kTombstoneKeepCount;
		pruned |= old;
		it = old ? ended.erase(it) : std::next(it);
	}
	if (pruned)
		Touch();
}

void LeaseBook::Note(const std::string& line)
{
	log.push_back(clock.FormatClock(clock.Now()) + " " + line);
	logTotal++;
	while (log.size() > kLogKeepCount)
		log.pop_front();
}

// Commands

static std::string CheckEstimates(const ResourceRequest& want, bool all)
{
	std::vector<std::string> missing;
	if (all)
	{
		if (!want.ram)	missing.push_back("RAM (--ram)");
		if (!want.cpu)	missing.push_back("CPU (--cpu)");
		if (!want.gpu)	missing.push_back("GPU (--gpu)");
		if (!want.vram)	missing.push_back("VRAM (--vram)");
		if (!missing.empty())
			return "say your " + JoinList(missing) + " estimate, 0 if none.";
	}
	auto bad = [](const std::optional<double>& value) { return value && (*value < 0 || !std::isfinite(*value) || *value > kEstimateMax); };
	if (bad(want.ram) || bad(want.cpu) || bad(want.vram) || bad(want.gpu) || (want.gpu && *want.gpu > 100))
		return "estimates must be from 0 to a real size (not negative, not absurdly large), and --gpu is a percent from 0 to 100.";
	return "";
}

Reply LeaseBook::Acquire(const AcquireRequest& request, uint32_t callerPid)
{
	Prune();
	auto name = NormalizeName(request.name);
	if (!name)
		return MakeReply(ReplyStatus::Error, "error", BadName(request.name));
	if (auto repeat = FindRepeat(*name, request.req))
		return *repeat;
	std::string problem = CheckEstimates(request.want, true);
	if (!problem.empty())
		return MakeReply(ReplyStatus::Refused, "refused", problem);
	if (!request.forSeconds || *request.forSeconds <= 0 || *request.forSeconds > kForMaxSeconds)
		return MakeReply(ReplyStatus::Refused, "refused", "say how long the work takes, e.g. --for 15m (at most a week).");

	auto caller = system.FindHolder(callerPid);
	Reply reply;

	if (Lease* existing = FindLiveByName(*name))
	{
		HolderStatus holder = HolderOf(*existing, caller);
		std::string id = std::to_string(existing->id);
		std::string what = existing->what.empty() ? "" : ", \"" + existing->what + "\"";
		reply = MakeReply(ReplyStatus::Exists, "exists", *name + " holds lease " + id + " (" + FormatBytes((int64_t)existing->estimate[kRam]) + what
			+ ", since " + clock.FormatClock(existing->grantedAt) + ", " + DescribeHolder(holder) + ", " + DescribeWork(*existing) + ").");
		if (holder == HolderStatus::Alive)
			reply.text += kIndent + std::string("It belongs to another live session: pick another name (e.g. ") + *name + "2).";
		else
		{
			reply.text += kIndent + std::string("If this is your work: AgentLease reclaim --name ") + *name + " --lease " + id;
			reply.text += kIndent + std::string("If not: AgentLease release --lease ") + id;
		}
		reply.data = LeaseJson(*existing, holder);
		StoreRepeat(*name, request.req, reply);
		AddAgentNotes(reply, caller);
		return reply;
	}

	// Already waiting under this name: the same session joins its ticket, another session picks another name.
	for (Waiter& waiter : queue)
	{
		if (waiter.name != *name || waiter.result)
			continue;
		bool sameSession = (!waiter.holder && !caller) || (waiter.holder && caller && *waiter.holder == *caller);
		// Another live session, or the owner's shell (its ticket has no holder to check): pick another name.
		if (!sameSession && (!waiter.holder || !caller || system.IsAlive(*waiter.holder)))
			return MakeReply(ReplyStatus::Refused, "refused", *name + " is already waiting in the queue for another session: pick another name (e.g. " + *name + "2).");
		if (!request.wait)
			return MakeReply(ReplyStatus::Refused, "refused", *name + " is already waiting in the queue (place " + std::to_string(waiter.place) + "): " + waiter.reason);
		if (!sameSession)
		{
			// Its session is gone (Claude Code restarted while an old --wait still waits): the new one takes the
			// ticket over, so the lease is granted to a live holder.
			waiter.holder = caller;
			waiter.rank = RankOf(*name, caller.has_value());
		}
		waiter.connections++;
		reply = MakeReply(ReplyStatus::Queued, "queued", waiter.reason + kIndent + "Place " + std::to_string(waiter.place) + "; this returns when it's your turn.");
		reply.data.Set("ticket", waiter.ticket);
		return reply;
	}

	ResourceValues estimate = { *request.want.ram, *request.want.cpu, *request.want.gpu, *request.want.vram };
	bool historyRaised = false;
	ResourceValues reserve = ReserveFor(*name, estimate, historyRaised);
	auto refusal = Admit(*name, reserve, !request.compose.empty(), nullptr);

	int rank = RankOf(*name, caller.has_value());
	if (!refusal)
		refusal = QueueAhead(*name, rank, AskMask(reserve));

	if (refusal)
	{
		if (request.wait && refusal->kind != Refusal::Never)
		{
			Waiter waiter;
			waiter.ticket			= nextTicket++;
			waiter.request			= request;
			waiter.name				= *name;
			waiter.reserve			= reserve;
			waiter.historyRaised	= historyRaised;
			waiter.holder			= caller;
			waiter.rank				= rank;
			waiter.since			= clock.Now();
			waiter.reason			= WaitingReason(*refusal);
			waiter.blocking			= refusal->kind == Refusal::Budget;
			waiter.shortOf			= refusal->shortOf;
			queue.push_back(waiter);
			Note("queued ticket " + std::to_string(waiter.ticket) + " " + *name + ": " + refusal->text.substr(0, refusal->text.find('\n')));
			ServeQueue();
			Waiter& stored = *std::find_if(queue.begin(), queue.end(), [&](const Waiter& w) { return w.ticket == waiter.ticket; });
			if (stored.result)
				return *TakeTicket(stored.ticket);
			reply = MakeReply(ReplyStatus::Queued, "queued", stored.reason + kIndent + "Place " + std::to_string(stored.place) + "; this returns when it's your turn.");
			reply.data.Set("ticket", stored.ticket);
			reply.data.Set("place", stored.place);
			return reply;
		}
		reply = MakeReply(ReplyStatus::Refused, "refused", refusal->text);
		if (refusal->kind != Refusal::Never && refusal->kind != Refusal::Measuring)
			reply.text += kIndent + std::string("To wait your turn, add --wait: it returns when granted (run it in the background).");
		Note("refused " + *name + ": " + refusal->text.substr(0, refusal->text.find('\n')));
		StoreRepeat(*name, request.req, reply);
		AddAgentNotes(reply, caller);
		return reply;
	}

	Lease& lease = CreateLease(*name, request, reserve, caller);
	reply = GrantedReply(lease, historyRaised, caller.has_value());
	familyServed[FamilyOf(*name)] = clock.Now();
	StoreRepeat(*name, request.req, reply);
	AddAgentNotes(reply, caller);
	return reply;
}

std::optional<Reply> LeaseBook::TakeTicket(int64_t ticket)
{
	for (auto it = queue.begin(); it != queue.end(); ++it)
	{
		if (it->ticket != ticket || !it->result)
			continue;
		Reply reply = *it->result;
		StoreRepeat(it->name, it->request.req, reply);
		if (--it->connections <= 0)
			queue.erase(it);
		return reply;
	}
	return std::nullopt;
}

void LeaseBook::CancelTicket(int64_t ticket)
{
	for (auto it = queue.begin(); it != queue.end(); ++it)
	{
		if (it->ticket != ticket)
			continue;
		if (--it->connections > 0)
			return;
		Note("ticket " + std::to_string(ticket) + " " + it->name + " left the queue");
		queue.erase(it);
		ServeQueue();
		return;
	}
}

void LeaseBook::DropTicket(int64_t ticket)
{
	for (auto it = queue.begin(); it != queue.end(); ++it)
	{
		if (it->ticket != ticket)
			continue;
		Note("ticket " + std::to_string(ticket) + " " + it->name + " dropped by the owner");
		queue.erase(it);
		ServeQueue();
		return;
	}
}

bool LeaseBook::HasTicket(int64_t ticket) const
{
	for (const Waiter& waiter : queue)
		if (waiter.ticket == ticket)
			return true;
	return false;
}

Reply LeaseBook::Reclaim(const ReclaimRequest& request, uint32_t callerPid)
{
	Prune();
	auto name = NormalizeName(request.name);
	if (!name)
		return MakeReply(ReplyStatus::Error, "error", BadName(request.name));
	if (auto repeat = FindRepeat(*name, request.req))
		return *repeat;

	Reply reply;
	Lease* lease = FindLive(request.leaseId);
	if (!lease)
	{
		if (request.leaseId > 0 && request.leaseId < nextLeaseId)
			reply = Gone(request.leaseId);
		else
			reply = MakeReply(ReplyStatus::Error, "error", "there is no lease " + std::to_string(request.leaseId) + ".");
		StoreRepeat(*name, request.req, reply);
		return reply;
	}
	if (lease->name != *name)
		return MakeReply(ReplyStatus::Refused, "refused", "lease " + std::to_string(lease->id) + " is " + lease->name + ", not " + *name + ".");

	auto caller = system.FindHolder(callerPid);
	HolderStatus holder = HolderOf(*lease, caller);
	if (holder == HolderStatus::Alive)
	{
		reply = MakeReply(ReplyStatus::Refused, "refused", "lease " + std::to_string(lease->id) + " belongs to another live session: pick another name (e.g. " + *name + "2).");
		StoreRepeat(*name, request.req, reply);
		return reply;
	}
	std::string problem = CheckEstimates(request.want, false);
	if (!problem.empty())
		return MakeReply(ReplyStatus::Refused, "refused", problem);
	if (request.forSeconds && *request.forSeconds > kForMaxSeconds)
		return MakeReply(ReplyStatus::Refused, "refused", "--for is at most a week.");

	// The claim may go down freely; going up is checked like a new request.
	ResourceValues estimate = lease->estimate;
	if (request.want.ram)	estimate[kRam]	= *request.want.ram;
	if (request.want.cpu)	estimate[kCpu]	= *request.want.cpu;
	if (request.want.gpu)	estimate[kGpu]	= *request.want.gpu;
	if (request.want.vram)	estimate[kVram]	= *request.want.vram;
	bool historyRaised = false;
	ResourceValues reserve = ReserveFor(*name, estimate, historyRaised);
	// Up only when the agent asks for more: history moves with what runs outside leases, and a plain re-claim (after a
	// compaction, or to extend --for) must not be refused for it. Without a raise the reserve never grows.
	bool up = false;
	for (int r = 0; r < kResourceCount; r++)
	{
		if (estimate[r] > lease->estimate[r])
			up = true;
		else
			reserve[r] = std::min(reserve[r], lease->reserve[r]);	// not asked for more: never grows
	}
	std::string notRaised;
	if (up)
	{
		// Going up is checked like a new request: the budget, and the queue for what it raises.
		ResourceValues raisedBy{};
		for (int r = 0; r < kResourceCount; r++)
			raisedBy[r] = std::max(0.0, reserve[r] - lease->reserve[r]);
		uint32_t raises = AskMask(raisedBy) & ~(raisedBy[kRam] > 0 ? 0u : 1u << kRam);
		auto refusal = Admit(*name, reserve, !lease->compose.empty(), lease);
		if (!refusal)
			refusal = QueueAhead(*name, RankOf(*name, caller.has_value()), raises);	// ranked as who holds it next
		if (refusal)
		{
			// Adopting still goes ahead with the old claim: refusing it would leave an orphaned lease to be freed. A shell
			// with no Claude Code above it re-claiming its own lease isn't adopting.
			bool adopting = lease->state == LeaseState::Orphaned || holder == HolderStatus::Gone || (caller && holder != HolderStatus::ThisSession);
			if (!adopting)
			{
				reply = MakeReply(ReplyStatus::Refused, "refused", refusal->text + kIndent + "Lease " + std::to_string(lease->id) + " keeps its old claim.");
				StoreRepeat(*name, request.req, reply);
				return reply;
			}
			notRaised = refusal->text;
			estimate = lease->estimate;
			reserve = lease->reserve;
		}
	}

	if (lease->state == LeaseState::Orphaned)
		Transition(*lease, LeaseState::Active, "adopted");
	bool adopted = holder != HolderStatus::ThisSession;
	lease->estimate = estimate;
	lease->reserve = reserve;
	lease->lastRenew = clock.Now();
	if (request.forSeconds && *request.forSeconds > 0)
	{
		lease->endsAt = clock.Now() + *request.forSeconds;
		lease->overrunNoticed = false;
	}
	if (!caller)
		lease->holder.reset();	// the owner's shell: renewals keep it, not a holder that is gone
	else if (!lease->holder || *lease->holder != *caller)
	{
		// A new holder's own older processes (its servers, shells) aren't this work: only what it starts from now on
		// joins the lease, and the work already attributed stays in lease->work.
		lease->holder = caller;
		lease->grantedTicks = clock.NowTicks();
	}
	Touch();
	Note("re-claimed lease " + std::to_string(lease->id) + " " + lease->name + (adopted ? " (adopted)" : ""));

	reply = MakeReply(ReplyStatus::Granted, "granted", "lease " + std::to_string(lease->id) + " re-claimed" + (adopted ? " (adopted)" : "") + ", "
		+ Describe(*lease) + " until " + clock.FormatClock(lease->endsAt));
	if (!notRaised.empty())
		reply.text += kIndent + std::string("It keeps its old claim; the raise wasn't granted: ") + notRaised;
	if (!caller)
		reply.text += kIndent + std::string("No Claude Code process found above this command: renew every 5 minutes (AgentLease renew --lease ")
			+ std::to_string(lease->id) + ").";
	reply.data = LeaseJson(*lease, caller ? HolderStatus::ThisSession : HolderStatus::Unknown);
	if (up)
		reply.data.Set("raised", notRaised.empty());
	StoreRepeat(*name, request.req, reply);
	ServeQueue();	// a lowered claim may let a waiter through now
	return reply;
}

Reply LeaseBook::Release(int64_t leaseId, uint32_t callerPid)
{
	Prune();
	Lease* lease = FindLive(leaseId);
	if (!lease)
	{
		if (leaseId > 0 && leaseId < nextLeaseId)
			return Gone(leaseId);
		return MakeReply(ReplyStatus::Error, "error", "there is no lease " + std::to_string(leaseId) + ".");
	}

	auto caller = system.FindHolder(callerPid);
	if (HolderOf(*lease, caller) == HolderStatus::Alive)
		return MakeReply(ReplyStatus::Refused, "refused", "lease " + std::to_string(leaseId) + " (" + lease->name + ") belongs to another live session.");

	std::string name = lease->name;
	Transition(*lease, LeaseState::Ended, "released");
	ServeQueue();
	Reply reply = MakeReply(ReplyStatus::Ok, "released", "lease " + std::to_string(leaseId) + " (" + name + ")");
	reply.data.Set("lease", leaseId);
	AddAgentNotes(reply, caller);
	return reply;
}

Reply LeaseBook::Renew(int64_t leaseId, uint32_t callerPid)
{
	Lease* lease = FindLive(leaseId);
	if (!lease)
		return leaseId > 0 && leaseId < nextLeaseId ? Gone(leaseId) : MakeReply(ReplyStatus::Error, "error", "there is no lease " + std::to_string(leaseId) + ".");
	auto caller = system.FindHolder(callerPid);
	if (HolderOf(*lease, caller) == HolderStatus::Alive)
		return MakeReply(ReplyStatus::Refused, "refused", "lease " + std::to_string(leaseId) + " (" + lease->name + ") belongs to another live session.");
	lease->lastRenew = clock.Now();
	Touch();
	Reply reply = MakeReply(ReplyStatus::Ok, "renewed", "lease " + std::to_string(leaseId) + " (" + lease->name + ")");
	reply.data.Set("lease", leaseId);
	AddAgentNotes(reply, caller);
	return reply;
}

Reply LeaseBook::Attach(int64_t leaseId, uint32_t pid, uint32_t callerPid)
{
	Lease* lease = FindLive(leaseId);
	if (!lease)
		return leaseId > 0 && leaseId < nextLeaseId ? Gone(leaseId) : MakeReply(ReplyStatus::Error, "error", "there is no lease " + std::to_string(leaseId) + ".");
	auto caller = system.FindHolder(callerPid);
	if (HolderOf(*lease, caller) == HolderStatus::Alive)
		return MakeReply(ReplyStatus::Refused, "refused", "lease " + std::to_string(leaseId) + " (" + lease->name + ") belongs to another live session.");
	std::string problem = system.AttachToJob(leaseId, pid);
	if (!problem.empty())
		return MakeReply(ReplyStatus::Error, "error", "can't track the command under lease " + std::to_string(leaseId) + ": " + problem);
	lease->usesJob = true;
	lease->lastRenew = clock.Now();
	Touch();
	Note("lease " + std::to_string(leaseId) + " " + lease->name + " runs pid " + std::to_string(pid));
	Reply reply = MakeReply(ReplyStatus::Ok, "attached", "lease " + std::to_string(leaseId));
	reply.data.Set("lease", leaseId);
	return reply;
}

Reply LeaseBook::Listing(const std::string& project, uint32_t callerPid)
{
	Prune();
	auto caller = system.FindHolder(callerPid);
	std::string where = project.empty() ? "" : " in " + project;
	Reply reply;
	reply.status = ReplyStatus::Ok;
	Json items = Json::Array();
	std::string lines;
	int count = 0;
	for (const auto& entry : leases)
	{
		const Lease& lease = entry.second;
		if (!project.empty() && ProjectOf(lease.name) != project)
			continue;
		HolderStatus holder = HolderOf(lease, caller);
		std::string id = std::to_string(lease.id);
		lines += kIndent + std::string("lease ") + id + "  " + lease.name + "  " + Describe(lease);
		if (!lease.what.empty())
			lines += "  \"" + lease.what + "\"";
		lines += "  since " + clock.FormatClock(lease.grantedAt) + ", until " + clock.FormatClock(lease.endsAt) + "  " + DescribeHolder(holder) + ", " + DescribeWork(lease);
		if (holder == HolderStatus::Gone || holder == HolderStatus::Unknown)
			lines += kIndent + std::string("  adopt: AgentLease reclaim --name ") + lease.name + " --lease " + id;
		items.Push(LeaseJson(lease, holder));
		count++;
	}
	if (count == 0)
		reply.text = Head("leases") + "none" + where;
	else
		reply.text = Head("leases") + std::to_string(count) + where + ":" + lines;

	if (project.empty())
	{
		if (game.Active())
			reply.text += "\n" + Head("game") + game.Who() + " (since " + clock.FormatClock(game.Since()) + ")";
		int waiting = 0;
		for (const Waiter& waiter : queue)
		{
			if (waiter.result)
				continue;
			reply.text += (waiting++ ? kIndent : "\n" + Head("queue")) + std::to_string(waiter.place) + ". " + waiter.name
				+ " (ticket " + std::to_string(waiter.ticket) + "): " + waiter.reason.substr(0, waiter.reason.find('\n'));
		}
	}
	reply.data.Set("leases", items);
	AddAgentNotes(reply, caller);
	return reply;
}

Reply LeaseBook::Mine(const std::string& project, uint32_t callerPid)
{
	std::string value = ToLower(project);
	if (value.empty() || value.find('/') != std::string::npos)
		return MakeReply(ReplyStatus::Error, "error", "say the project, e.g. --project myproj.");
	return Listing(value, callerPid);
}

Reply LeaseBook::Status(uint32_t callerPid)
{
	return Listing("", callerPid);
}

// Owner

Reply LeaseBook::OwnerRelease(int64_t leaseId)
{
	Lease* lease = FindLive(leaseId);
	if (!lease)
		return Gone(leaseId);
	std::string name = lease->name;
	Transition(*lease, LeaseState::Ended, "released by the owner");
	ServeQueue();
	return MakeReply(ReplyStatus::Ok, "released", "lease " + std::to_string(leaseId) + " (" + name + ")");
}

Reply LeaseBook::OwnerGrant(int64_t ticket)
{
	for (Waiter& waiter : queue)
	{
		if (waiter.ticket != ticket || waiter.result)
			continue;
		if (FindLiveByName(waiter.name))
			return MakeReply(ReplyStatus::Refused, "refused", waiter.name + " already holds a lease.");
		Lease& lease = CreateLease(waiter.name, waiter.request, waiter.reserve, waiter.holder);
		waiter.result = GrantedReply(lease, waiter.historyRaised, waiter.holder.has_value());
		waiter.result->text.insert(waiter.result->text.find('\n') == std::string::npos ? waiter.result->text.size() : waiter.result->text.find('\n'), " (let through by the owner)");
		Note("owner let ticket " + std::to_string(ticket) + " " + waiter.name + " through");
		ServeQueue();
		return MakeReply(ReplyStatus::Ok, "granted", "lease " + std::to_string(lease.id) + " (" + waiter.name + ")");
	}
	return MakeReply(ReplyStatus::Error, "error", "no such waiting request.");
}

Reply LeaseBook::OwnerSuspend(int64_t leaseId, bool suspend)
{
	Lease* lease = FindLive(leaseId);
	if (!lease)
		return Gone(leaseId);
	// Never vmmem: suspending it freezes all of WSL. A stack is paused through Docker instead.
	std::vector<ProcessKey> targets;
	for (const ProcessKey& key : lease->work)
	{
		bool isVmmem = false;
		for (const ProcessSample& process : last.processes)
			if (process.key == key && GlobMatch("vmmem*", process.exe))
				isVmmem = true;
		if (!isVmmem)
			targets.push_back(key);
	}
	bool ok = targets.empty() || system.SuspendProcesses(targets, suspend);
	if (!lease->compose.empty())
		ok = system.PauseCompose(lease->compose, suspend) && ok;
	lease->ownerSuspended = suspend && ok;
	Note(std::string(suspend ? "owner suspended" : "owner resumed") + " lease " + std::to_string(leaseId) + " " + lease->name + (ok ? "" : " (partly failed)"));
	Touch();
	return MakeReply(ok ? ReplyStatus::Ok : ReplyStatus::Error, ok ? (suspend ? "suspended" : "resumed") : "error", "lease " + std::to_string(leaseId) + " (" + lease->name + ")");
}

Reply LeaseBook::OwnerEndWork(int64_t leaseId)
{
	Lease* lease = FindLive(leaseId);
	if (!lease)
		return Gone(leaseId);
	bool ok = system.EndProcesses(leaseId, lease->work);
	Note("owner ended the work of lease " + std::to_string(leaseId) + " " + lease->name + (ok ? "" : " (partly failed)"));
	return MakeReply(ok ? ReplyStatus::Ok : ReplyStatus::Error, ok ? "ended" : "error", "the work of lease " + std::to_string(leaseId) + " (" + lease->name + ")");
}

void LeaseBook::OwnerSetGame(bool on)
{
	game.SetManual(on, clock.Now());
	Note(on ? "owner switched game mode on" : "owner switched game mode off");
	Touch();
	ServeQueue();
}

void LeaseBook::OwnerDismiss(int64_t noticeId)
{
	for (auto it = notices.begin(); it != notices.end(); ++it)
	{
		if (it->id == noticeId)
		{
			notices.erase(it);
			Touch();
			return;
		}
	}
}

void LeaseBook::SetConfig(const Config& value)
{
	config = value;
	configRevision++;
	Note("settings changed");
	ServeQueue();
}

bool LeaseBook::WantsGpuDetail() const
{
	for (const auto& entry : leases)
		if (entry.second.reserve[kGpu] > 0 || entry.second.reserve[kVram] > 0)
			return true;
	for (const Waiter& waiter : queue)
		if (waiter.reserve[kGpu] > 0 || waiter.reserve[kVram] > 0)
			return true;
	return gpuAskedAt != 0 && clock.Now() - gpuAskedAt < kGpuAskedKeepSeconds;
}

BookView LeaseBook::View() const
{
	BookView view;
	view.config = config;
	view.gameActive = game.Active();
	view.gameManual = game.Manual();
	view.availability = availability;
	if (game.State() == GameState::On)
		view.gameLine = "Game mode on: " + game.Who() + " (since " + clock.FormatClock(game.Since()) + ").";
	else if (game.State() == GameState::Lingering)
		view.gameLine = "Game mode ending at " + clock.FormatClock(game.LingerEnds()) + ": the game closed.";
	else
		view.gameLine = "Game mode off.";

	char line[256];
	snprintf(line, sizeof(line), "RAM %s free of %s   CPU %.1f of %.0f cores busy   VRAM %s free of %s%s",
		FormatBytes(last.ramAvailable).c_str(), FormatBytes(last.ramTotal).c_str(), cpuSmoothed, last.cpuCores,
		FormatBytes(last.vramTotal - last.vramUsed).c_str(), FormatBytes(last.vramTotal).c_str(),
		config.simulation.enabled ? "   (simulation)" : "");
	view.machineLine = line;
	view.resources = ResourceRows();

	std::map<uint32_t, std::string> owners;
	for (const auto& entry : leases)
	{
		const Lease& lease = entry.second;
		BookView::LeaseRow row;
		row.id			= lease.id;
		row.name		= lease.name;
		row.state		= LeaseStateName(lease.state);
		row.holder		= !lease.holder ? "unknown" : lease.holderSuspended ? "suspended" : HolderAliveInSample(lease) ? "alive" : "gone";
		row.work		= DescribeWork(lease);
		row.claim		= DescribeValues(lease.reserve);
		row.use			= DescribeValues(lease.actual);
		row.until		= clock.FormatClock(lease.endsAt) + (last.at > lease.endsAt ? " (past)" : "");
		row.what		= lease.what;
		row.suspended	= lease.ownerSuspended;
		row.hasWork		= !lease.work.empty();
		row.compose		= !lease.compose.empty();
		view.leases.push_back(row);
		for (const ProcessKey& key : lease.work)
			owners[key.pid] = lease.name + " (lease " + std::to_string(lease.id) + ")";
	}
	for (const Waiter& waiter : queue)
	{
		if (waiter.result)
			continue;
		BookView::WaiterRow row;
		row.ticket	= waiter.ticket;
		row.place	= waiter.place;
		row.name	= waiter.name;
		row.wants	= DescribeValues(waiter.reserve);
		row.reason	= waiter.reason.substr(0, waiter.reason.find('\n'));
		row.since	= clock.FormatClock(waiter.since);
		view.queue.push_back(row);
	}
	std::sort(view.queue.begin(), view.queue.end(), [](const auto& a, const auto& b) { return a.place < b.place; });
	for (auto it = notices.rbegin(); it != notices.rend(); ++it)
		view.notices.push_back({ it->id, clock.FormatClock(it->at), it->text });
	for (const ProcessSample& process : last.processes)
	{
		BookView::ProcessRow row;
		row.pid		= process.key.pid;
		row.exe		= process.exe;
		row.ram		= process.ram;
		row.cpu		= process.cpu;
		row.vram	= process.vram;
		auto owner = owners.find(process.key.pid);
		if (owner != owners.end())
			row.owner = owner->second;
		else
		{
			for (const WatchEntry& entry : config.watchList)
				if (GameMode::EntryMatches(entry, process.exe))
					row.owner = "watch list: " + entry.name;
			if (row.owner.empty())
				row.owner = MatchesAny(config.expected, process.exe) ? "expected" : "nobody";
		}
		view.processes.push_back(row);
	}
	std::sort(view.processes.begin(), view.processes.end(), [](const auto& a, const auto& b) { return a.ram > b.ram; });
	view.log.assign(log.begin(), log.end());
	return view;
}

// State file

static Json Values(const ResourceValues& values)
{
	Json array = Json::Array();
	for (double value : values)
		array.Push(value);
	return array;
}

static ResourceValues ReadValues(const Json& array)
{
	ResourceValues values{};
	for (size_t r = 0; r < values.size() && r < array.Size(); r++)
		values[r] = array[r].AsDouble();
	return values;
}

Json LeaseBook::Save() const
{
	Json state = Json::Object();
	state.Set("version", 2);
	state.Set("nextLeaseId", nextLeaseId);
	state.Set("gameManual", game.Manual());

	Json items = Json::Array();
	for (const auto& entry : leases)
	{
		const Lease& lease = entry.second;
		Json item = Json::Object();
		item.Set("id", lease.id);
		item.Set("name", lease.name);
		item.Set("state", LeaseStateName(lease.state));
		if (lease.holder)
		{
			item.Set("holderPid", (int64_t)lease.holder->pid);
			item.Set("holderStart", std::to_string(lease.holder->startTime));	// FILETIME ticks don't fit a double
		}
		item.Set("estimate", Values(lease.estimate));
		item.Set("reserve", Values(lease.reserve));
		item.Set("peak", Values(lease.peak));
		item.Set("what", lease.what);
		item.Set("compose", lease.compose);
		item.Set("grantedAt", lease.grantedAt);
		item.Set("grantedTicks", std::to_string(lease.grantedTicks));
		item.Set("endsAt", lease.endsAt);
		item.Set("orphanedAt", lease.orphanedAt);
		item.Set("lastRenew", lease.lastRenew);
		item.Set("lastWorkAt", lease.lastWorkAt);
		item.Set("vmmemBaseline", lease.vmmemBaseline);
		item.Set("usesJob", lease.usesJob);
		item.Set("workSeen", lease.workSeen);
		item.Set("overrunNoticed", lease.overrunNoticed);
		item.Set("overClaimNoticed", lease.overClaimNoticed);
		Json work = Json::Array();
		for (const ProcessKey& key : lease.work)
		{
			Json process = Json::Array();
			process.Push((int64_t)key.pid);
			process.Push(std::to_string(key.startTime));
			work.Push(process);
		}
		item.Set("work", work);
		items.Push(std::move(item));
	}
	state.Set("leases", items);

	Json tombstones = Json::Array();
	for (const auto& entry : ended)
	{
		Json item = Json::Object();
		item.Set("id", entry.first);
		item.Set("name", entry.second.name);
		item.Set("endedAt", entry.second.endedAt);
		item.Set("reason", entry.second.reason);
		tombstones.Push(std::move(item));
	}
	state.Set("ended", tombstones);

	Json past = Json::Object();
	for (const auto& entry : history)
	{
		Json item = Json::Object();
		item.Set("count", entry.second.count);
		item.Set("mean", Values(entry.second.mean));
		item.Set("spread", Values(entry.second.spread));
		item.Set("highest", Values(entry.second.highest));
		past.Set(entry.first, item);
	}
	state.Set("history", past);

	Json noticeItems = Json::Array();
	for (const Notice& notice : notices)
	{
		Json item = Json::Object();
		item.Set("at", notice.at);
		item.Set("text", notice.text);
		noticeItems.Push(item);
	}
	state.Set("notices", noticeItems);
	return state;
}

static uint64_t ReadTicks(const Json& value)
{
	const std::string& text = value.AsString();
	if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos)
		return 0;
	return std::stoull(text);
}

bool LeaseBook::Load(const Json& state)
{
	int64_t version = state["version"].AsInt();
	if (!state.IsObject() || (version != 1 && version != 2))
		return false;

	leases.clear();
	ended.clear();
	repeats.clear();
	history.clear();
	notices.clear();
	nextLeaseId = std::max<int64_t>(1, state["nextLeaseId"].AsInt(1));
	if (state["gameManual"].AsBool())
		game.SetManual(true, clock.Now());

	for (const Json& item : state["leases"].Items())
	{
		Lease lease;
		auto name = NormalizeName(item["name"].AsString());
		auto leaseState = LeaseStateFromName(item["state"].AsString());
		lease.id = item["id"].AsInt();
		if (lease.id > 0)
			nextLeaseId = std::max(nextLeaseId, lease.id + 1);	// even a dropped lease's ID stays used
		if (!name || !leaseState || *leaseState == LeaseState::Ended || lease.id <= 0)
			continue;
		// One live lease per name, even if the file says otherwise: the first one wins.
		if (FindLiveByName(*name) || leases.count(lease.id))
		{
			Note("dropped duplicate lease " + std::to_string(lease.id) + " " + *name + " from the state file");
			continue;
		}
		lease.name			= *name;
		lease.state			= *leaseState;
		if (item.Has("holderPid"))
			lease.holder = ProcessKey{ (uint32_t)item["holderPid"].AsInt(), ReadTicks(item["holderStart"]) };
		if (version == 1)
		{
			lease.estimate = { item["ram"].AsDouble(), item["cpu"].AsDouble(), item["gpu"].AsDouble(), item["vram"].AsDouble() };
			lease.reserve = lease.estimate;
		}
		else
		{
			lease.estimate	= ReadValues(item["estimate"]);
			lease.reserve	= ReadValues(item["reserve"]);
			lease.peak		= ReadValues(item["peak"]);
		}
		lease.what			= item["what"].AsString();
		lease.compose		= item["compose"].AsString();
		lease.grantedAt		= item["grantedAt"].AsInt();
		lease.grantedTicks	= item.Has("grantedTicks") ? ReadTicks(item["grantedTicks"]) : UnixToTicks(lease.grantedAt);
		lease.endsAt		= item["endsAt"].AsInt();
		lease.orphanedAt	= item["orphanedAt"].AsInt();
		lease.lastRenew		= item["lastRenew"].AsInt(clock.Now());
		lease.lastWorkAt	= item["lastWorkAt"].AsInt();
		lease.lastProgressAt = clock.Now();
		lease.vmmemBaseline	= item["vmmemBaseline"].AsInt();
		lease.usesJob		= item["usesJob"].AsBool();
		lease.workSeen		= item["workSeen"].AsBool();
		lease.overrunNoticed	= item["overrunNoticed"].AsBool();
		lease.overClaimNoticed	= item["overClaimNoticed"].AsBool();
		for (const Json& process : item["work"].Items())
			lease.work.push_back({ (uint32_t)process[0].AsInt(), ReadTicks(process[1]) });
		if (lease.workSeen)
			lease.lastWorkAt = clock.Now();	// the grace for ended work starts again after a restart
		leases[lease.id] = lease;
	}

	for (const Json& item : state["ended"].Items())
	{
		int64_t id = item["id"].AsInt();
		if (id <= 0 || leases.count(id))
			continue;
		ended[id] = { item["name"].AsString(), item["endedAt"].AsInt(), item["reason"].AsString() };
		nextLeaseId = std::max(nextLeaseId, id + 1);
	}

	for (const auto& member : state["history"].Members())
	{
		HistoryEntry entry;
		entry.count		= (int)member.second["count"].AsInt();
		entry.mean		= ReadValues(member.second["mean"]);
		entry.spread	= ReadValues(member.second["spread"]);
		entry.highest	= ReadValues(member.second["highest"]);
		if (entry.count > 0)
			history[member.first] = entry;
	}

	for (const Json& item : state["notices"].Items())
		notices.push_back({ nextNotice++, item["at"].AsInt(), item["text"].AsString() });

	WatchStacks();
	Note("loaded " + std::to_string(leases.size()) + " leases from the state file");
	return true;
}

std::vector<int64_t> LeaseBook::JobLeaseIds() const
{
	std::vector<int64_t> ids;
	for (const auto& entry : leases)
		if (entry.second.usesJob)
			ids.push_back(entry.first);
	return ids;
}
