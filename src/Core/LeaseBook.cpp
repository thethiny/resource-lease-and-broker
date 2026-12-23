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
constexpr size_t  kTombstoneKeepCount	= 500;
constexpr size_t  kLogKeepCount			= 200;
constexpr size_t  kNoticeKeepCount		= 100;
constexpr size_t  kNameMaxLength		= 120;
constexpr size_t  kCulpritLines			= 8;
constexpr double  kHistoryWeight		= 0.3;		// each new run moves the average 30 % of the way
constexpr double  kOverClaimFloor		= 64.0 * kMB;	// ignore over-claims smaller than this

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
		leases.erase(lease.id);	// lease is dangling from here on
	}
	return true;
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
	{
		std::set<std::string> projects;
		for (const auto& entry : leases)
			if (!entry.second.compose.empty())
				projects.insert(entry.second.compose);
		system.WatchCompose(projects);
	}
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
	for (int r = 0; r < kResourceCount; r++)
	{
		// 1 or 2 runs: the highest peak; 3 or more: the average plus twice the spread.
		double expected = entry.count < 3 ? entry.highest[r] : entry.mean[r] + 2 * entry.spread[r];
		if (expected > reserve[r])
		{
			// Only RAM and VRAM changes are worth a line; CPU and GPU peaks are noisy.
			if ((r == kRam || r == kVram) && expected > reserve[r] * 1.05 + kMB)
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

std::optional<LeaseBook::Refusal> LeaseBook::Admit(const std::string& name, const ResourceValues& reserve, bool compose, const Lease* replacing)
{
	int tier = TierOf(reserve, compose);
	std::string task = std::string(TierName(tier)) + " task" + TierWhy(reserve, compose);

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

	// Family limits
	if (!replacing)
	{
		std::string family = FamilyOf(name);
		int count = 0, big = 0;
		for (const auto& entry : leases)
		{
			if (FamilyOf(entry.second.name) != family)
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
	if (last.at == 0)
		return std::nullopt;
	ResourceValues free =
	{
		(double)last.ramAvailable,
		last.cpuCores - cpuSmoothed,
		100 - last.gpuUsed,
		(double)(last.vramTotal - last.vramUsed),
	};
	ResourceValues total = { (double)last.ramTotal, last.cpuCores, 100, (double)last.vramTotal };
	for (const auto& entry : leases)
	{
		if (&entry.second == replacing)
			continue;
		for (int r = 0; r < kResourceCount; r++)
			free[r] -= std::max(0.0, entry.second.reserve[r] - entry.second.actual[r]);
	}
	for (int r = 0; r < kResourceCount; r++)
	{
		bool asks = r == kRam || reserve[r] > 0;
		if (!asks || total[r] <= 0)
			continue;
		double need = replacing ? std::max(0.0, reserve[r] - replacing->actual[r]) : reserve[r];
		double keep = config.limits[r].keepFree[tier];
		if (free[r] - need >= keep)
			continue;
		std::string text = task + ": needs " + FormatAmount(r, reserve[r]) + (r == kRam ? "" : std::string(" ") + ResourceName(r))
			+ " and " + FormatAmount(r, keep) + " must stay free; " + FormatAmount(r, free[r]) + " is free now";
		std::string culprits = Culprits(r);
		text += culprits.empty() ? "." : ":" + culprits;
		return Refusal{ Refusal::Budget, text };
	}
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
		if (!lease.compose.empty())
		{
			auto stack = sample.compose.find(lease.compose);
			if (stack != sample.compose.end())
			{
				stackRunning = stack->second.running > 0;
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
		bool workAlive = lease->lastWorkAt == now && lease->workSeen;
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
			if (lease->holder && !lease->workSeen && now - lease->grantedAt >= t.neverStartedGrace)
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
	bool blocked = false;	// an earlier waiter is short of resources: later ones may not pass it
	for (Waiter* waiter : order)
	{
		if (Lease* taken = FindLiveByName(waiter->name))
		{
			waiter->result = MakeReply(ReplyStatus::Exists, "exists", waiter->name + " holds lease " + std::to_string(taken->id)
				+ " now." + kIndent + "If this is your work: AgentLease reclaim --name " + waiter->name + " --lease " + std::to_string(taken->id));
			continue;
		}
		if (blocked)
		{
			waiter->place = place++;
			waiter->reason = "waiting for an earlier request";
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
		waiter->place = place++;
		waiter->reason = refusal->text;
		if (refusal->kind == Refusal::Budget)
			blocked = true;
	}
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
	Reply reply = it->second.reply;
	size_t lineEnd = reply.text.find('\n');
	reply.text.insert(lineEnd == std::string::npos ? reply.text.size() : lineEnd, " (repeat)");
	reply.data.Set("repeat", true);
	return reply;
}

void LeaseBook::StoreRepeat(const std::string& name, const std::string& req, const Reply& reply)
{
	if (req.empty())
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
	auto bad = [](const std::optional<double>& value) { return value && (*value < 0 || !std::isfinite(*value)); };
	if (bad(want.ram) || bad(want.cpu) || bad(want.vram) || bad(want.gpu) || (want.gpu && *want.gpu > 100))
		return "estimates can't be negative, and --gpu is a percent from 0 to 100.";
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
	if (!request.forSeconds || *request.forSeconds <= 0)
		return MakeReply(ReplyStatus::Refused, "refused", "say how long the work takes, e.g. --for 15m.");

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
		if (!sameSession && waiter.holder && system.IsAlive(*waiter.holder))
			return MakeReply(ReplyStatus::Refused, "refused", *name + " is already waiting in the queue for another session: pick another name (e.g. " + *name + "2).");
		if (!request.wait)
			return MakeReply(ReplyStatus::Refused, "refused", *name + " is already waiting in the queue (place " + std::to_string(waiter.place) + "): " + waiter.reason);
		reply = MakeReply(ReplyStatus::Queued, "queued", waiter.reason + kIndent + "Place " + std::to_string(waiter.place) + "; this returns when it's your turn.");
		reply.data.Set("ticket", waiter.ticket);
		return reply;
	}

	ResourceValues estimate = { *request.want.ram, *request.want.cpu, *request.want.gpu, *request.want.vram };
	bool historyRaised = false;
	ResourceValues reserve = ReserveFor(*name, estimate, historyRaised);
	auto refusal = Admit(*name, reserve, !request.compose.empty(), nullptr);

	// First come first served: a newcomer doesn't pass an earlier waiter of the same or higher rank that is short of resources.
	int rank = RankOf(*name, caller.has_value());
	if (!refusal)
	{
		for (const Waiter& waiter : queue)
		{
			if (!waiter.result && waiter.rank <= rank && waiter.reason != "" && waiter.reason.find("must stay free") != std::string::npos)
			{
				refusal = Refusal{ Refusal::Budget, "earlier requests are waiting for the same resources." };
				break;
			}
		}
	}

	if (refusal)
	{
		if (request.wait)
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
			waiter.reason			= refusal->text;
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
		Note("ticket " + std::to_string(ticket) + " " + it->name + " left the queue");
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

	// The claim may go down freely; going up is checked like a new request.
	ResourceValues estimate = lease->estimate;
	if (request.want.ram)	estimate[kRam]	= *request.want.ram;
	if (request.want.cpu)	estimate[kCpu]	= *request.want.cpu;
	if (request.want.gpu)	estimate[kGpu]	= *request.want.gpu;
	if (request.want.vram)	estimate[kVram]	= *request.want.vram;
	bool historyRaised = false;
	ResourceValues reserve = ReserveFor(*name, estimate, historyRaised);
	bool up = false;
	for (int r = 0; r < kResourceCount; r++)
		up |= reserve[r] > lease->reserve[r];
	if (up)
	{
		if (auto refusal = Admit(*name, reserve, !lease->compose.empty(), lease))
		{
			reply = MakeReply(ReplyStatus::Refused, "refused", refusal->text + kIndent + "Lease " + std::to_string(lease->id) + " keeps its old claim.");
			StoreRepeat(*name, request.req, reply);
			return reply;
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
	if (caller)
		lease->holder = caller;
	Touch();
	Note("re-claimed lease " + std::to_string(lease->id) + " " + lease->name + (adopted ? " (adopted)" : ""));

	reply = MakeReply(ReplyStatus::Granted, "granted", "lease " + std::to_string(lease->id) + " re-claimed" + (adopted ? " (adopted)" : "") + ", "
		+ Describe(*lease) + " until " + clock.FormatClock(lease->endsAt));
	reply.data = LeaseJson(*lease, caller ? HolderStatus::ThisSession : HolderStatus::Unknown);
	StoreRepeat(*name, request.req, reply);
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
	return false;
}

BookView LeaseBook::View() const
{
	BookView view;
	view.config = config;
	view.gameActive = game.Active();
	view.gameManual = game.Manual();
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

	std::set<std::string> projects;
	for (const auto& entry : leases)
		if (!entry.second.compose.empty())
			projects.insert(entry.second.compose);
	if (!projects.empty())
		system.WatchCompose(projects);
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
