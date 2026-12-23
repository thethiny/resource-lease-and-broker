#pragma once
#include "Config.h"
#include "GameMode.h"
#include "Json.h"
#include "Machine.h"
#include "System.h"
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

// The single owner of leases, the queue, reserves and their history, game mode, owner notices, the decision log
// and the owner's settings. Not thread safe: the broker calls it from one place under one lock.

// Estimates as sent; a missing one is refused on acquire, kept as is on reclaim.
struct ResourceRequest
{
	std::optional<double>	ram;	// bytes
	std::optional<double>	cpu;	// cores
	std::optional<double>	gpu;	// percent
	std::optional<double>	vram;	// bytes

	bool Any() const { return ram || cpu || gpu || vram; }
};

struct AcquireRequest
{
	std::string				name;
	std::string				req;
	ResourceRequest			want;
	std::optional<int64_t>	forSeconds;
	std::string				what;
	std::string				compose;
	bool					wait = false;	// queue and block until granted
};

struct ReclaimRequest
{
	std::string				name;
	int64_t					leaseId = 0;
	std::string				req;
	ResourceRequest			want;
	std::optional<int64_t>	forSeconds;
};

enum class ReplyStatus { Granted, Refused, Exists, Gone, Ok, Queued, Error };
const char* ReplyStatusName(ReplyStatus status);

struct Reply
{
	ReplyStatus	status = ReplyStatus::Error;
	std::string	text;
	Json		data = Json::Object();
};

// Lease lifecycle. Every change goes through LeaseBook::Transition and its table.
//   Active   -> Orphaned	holder gone, work still running
//   Orphaned -> Active		adopted by a reclaim
//   Active   -> Ended		released, work ended, never started, stale
//   Orphaned -> Ended		adopt window passed, work ended, released
enum class LeaseState { Active, Orphaned, Ended };
const char* LeaseStateName(LeaseState state);

struct Lease
{
	int64_t						id = 0;
	std::string					name;
	LeaseState					state = LeaseState::Active;
	std::optional<ProcessKey>	holder;
	ResourceValues				estimate{};		// what the agent said
	ResourceValues				reserve{};		// held from the grant: max(estimate, what past runs used)
	ResourceValues				actual{};		// measured now
	ResourceValues				peak{};			// highest measured
	std::string					what;
	std::string					compose;
	int64_t						grantedAt = 0;
	uint64_t					grantedTicks = 0;	// processes started after this belong to the lease
	int64_t						endsAt = 0;		// grant + stated duration
	int64_t						orphanedAt = 0;
	int64_t						lastRenew = 0;
	int64_t						vmmemBaseline = 0;	// WSL's memory at the grant, for --compose
	bool						usesJob = false;	// AgentLease run used: only the job's processes count
	bool						workSeen = false;
	bool						stackUnknown = false;	// --compose: Docker hasn't answered for its stack yet
	int64_t						lastWorkAt = 0;
	int64_t						lastProgressAt = 0;
	uint64_t					lastIo = 0;
	std::vector<ProcessKey>		work;
	bool						holderSuspended = false;
	bool						workSuspended = false;
	bool						ownerSuspended = false;
	bool						overrunNoticed = false;
	bool						overClaimNoticed = false;
};

enum class HolderStatus { ThisSession, Alive, Gone, Unknown };

// What the tray shows, worst first: the PC itself is low (not free for agents nor the owner), not free for agents
// (a normal task would be refused, someone waits, or the owner is playing), an agent is using it (a lease runs and
// a normal task still fits), free for agents.
enum class Availability { Free, InUse, AgentsFull, PcLow };
const char* AvailabilityText(Availability availability);

// Read-only rows for the dialog.
struct BookView
{
	struct LeaseRow
	{
		int64_t		id = 0;
		std::string	name, state, holder, work, claim, use, until, what;
		bool		suspended = false;
		bool		hasWork = false;
		bool		compose = false;
	};
	struct WaiterRow
	{
		int64_t		ticket = 0;
		int			place = 0;
		std::string	name, wants, reason, since;
	};
	struct NoticeRow
	{
		int64_t		id = 0;
		std::string	at, text;
	};
	struct ProcessRow
	{
		uint32_t	pid = 0;
		std::string	exe, owner;
		int64_t		ram = 0;
		double		cpu = 0;
		int64_t		vram = 0;
	};

	// The window's resource panel: how busy the PC is, per resource, and how much of that agents use.
	struct ResourceRow
	{
		enum Shade { Idle, AgentUsing, NoRoom };	// blue, orange, red
		std::string	name;			// "RAM"
		std::string	amount;			// "18.0 GB of 31.2 GB used"
		std::string	agents;			// "agents 4.2 GB: myapp/main/tests", or "no agent"
		double		used = 0;		// share of the total in use, 0..1 (agents included)
		double		agentsUsed = 0;	// share of the total agents use, 0..1
		bool		known = true;	// false: not measured (GPU % while nothing watches it)
		Shade		shade = Idle;
	};

	std::string				gameLine;
	bool					gameActive = false;
	bool					gameManual = false;
	Availability			availability = Availability::Free;
	std::vector<ResourceRow>	resources;
	std::string				machineLine;
	std::vector<LeaseRow>	leases;
	std::vector<WaiterRow>	queue;
	std::vector<NoticeRow>	notices;
	std::vector<ProcessRow>	processes;
	std::vector<std::string> log;
	Config					config;
};

class LeaseBook
{
public:
	LeaseBook(ISystem& system, IClock& clock);

	// Agents
	Reply	Acquire(const AcquireRequest& request, uint32_t callerPid);
	Reply	Reclaim(const ReclaimRequest& request, uint32_t callerPid);
	Reply	Release(int64_t leaseId, uint32_t callerPid);
	Reply	Renew(int64_t leaseId, uint32_t callerPid);
	Reply	Attach(int64_t leaseId, uint32_t pid, uint32_t callerPid);
	Reply	Mine(const std::string& project, uint32_t callerPid);
	Reply	Status(uint32_t callerPid);

	// Waiting: one call per waiting connection. Take gives the result once a queued request is served (to every
	// connection waiting on it); Cancel when one connection went away (the ticket goes with the last); Drop is the
	// owner's, for the whole ticket.
	std::optional<Reply>	TakeTicket(int64_t ticket);
	void					CancelTicket(int64_t ticket);
	void					DropTicket(int64_t ticket);
	bool					HasTicket(int64_t ticket) const;

	// The machine, every few seconds
	void	Observe(const MachineSample& sample);

	// Owner
	Reply	OwnerRelease(int64_t leaseId);
	Reply	OwnerGrant(int64_t ticket);
	Reply	OwnerSuspend(int64_t leaseId, bool suspend);
	Reply	OwnerEndWork(int64_t leaseId);
	void	OwnerSetGame(bool on);
	void	OwnerDismiss(int64_t noticeId);
	void	SetConfig(const Config& config);
	const Config&	GetConfig() const { return config; }
	BookView		View() const;

	// Changes on every mutation, so the owner of the state file knows when to save.
	uint64_t	Revision() const { return revision; }
	uint64_t	ConfigRevision() const { return configRevision; }
	Json		Save() const;
	bool		Load(const Json& state);
	bool		WantsGpuDetail() const;
	std::vector<int64_t>	JobLeaseIds() const;	// leases with an AgentLease run job, to reopen after a restart

	const std::deque<std::string>&	Log() const { return log; }
	uint64_t						LogTotal() const { return logTotal; }	// lines ever written, for followers of Log()

	static std::optional<std::string>	NormalizeName(const std::string& name);
	static std::string					ProjectOf(const std::string& name);
	static std::string					FamilyOf(const std::string& name);	// "myproj/main/build" -> "myproj/main"
	static std::string					TaskOf(const std::string& name);	// "myproj/main/build" -> "myproj/build"

private:
	struct Refusal
	{
		// Never: more than this PC could give even when idle. Measuring: GPU % not known yet (no GPU detail sample).
		// Outside: short even if every lease ended (waits, but doesn't hold up others).
		enum Kind { Game, Family, Budget, Never, Measuring, Outside } kind;
		std::string	text;
		uint32_t	shortOf = 0;	// Budget / Outside: the resources (1 << Resource) it's short of
	};

	struct Waiter
	{
		int64_t						ticket = 0;
		AcquireRequest				request;
		std::string					name;
		ResourceValues				reserve{};
		bool						historyRaised = false;
		std::optional<ProcessKey>	holder;
		int							rank = 0;		// 0 owner, 1 session, 2 helper
		int64_t						since = 0;
		int							place = 0;
		std::string					reason;
		std::optional<Reply>		result;
		int							connections = 1;	// a shell retry of --wait joins the same ticket
		bool						blocking = false;	// short of what leases hold: later waiters and newcomers asking for it may not pass
		uint32_t					shortOf = 0;		// what it's short of (1 << Resource)
	};

	struct HistoryEntry
	{
		int				count = 0;
		ResourceValues	mean{};
		ResourceValues	spread{};
		ResourceValues	highest{};
	};

	struct Notice
	{
		int64_t		id = 0;
		int64_t		at = 0;
		std::string	text;
	};

	struct Tombstone
	{
		std::string	name;
		int64_t		endedAt = 0;
		std::string	reason;
	};

	struct Repeat
	{
		int64_t	at = 0;
		Reply	reply;
	};

	// Lifecycle and lookups
	bool		Transition(Lease& lease, LeaseState to, const std::string& reason);
	Lease*		FindLive(int64_t id);
	Lease*		FindLiveByName(const std::string& name);
	HolderStatus	HolderOf(const Lease& lease, const std::optional<ProcessKey>& caller);
	bool		HolderAliveInSample(const Lease& lease) const;
	Lease&		CreateLease(const std::string& name, const AcquireRequest& request, const ResourceValues& reserve, const std::optional<ProcessKey>& holder);
	Reply		GrantedReply(const Lease& lease, bool historyRaised, bool holderFound);
	void		WatchStacks();	// tell the system which Docker stacks live leases name

	// Reserves, tiers and the budget
	ResourceValues	ReserveFor(const std::string& name, const ResourceValues& estimate, bool& historyRaised) const;
	void			RecordHistory(const Lease& lease);
	int				TierOf(const ResourceValues& values, bool compose) const;
	std::string		TierWhy(const ResourceValues& values, bool compose) const;
	ResourceValues	Counts(const Lease& lease) const;
	// brief: no culprit list in the text (the tray's check every sample doesn't need it)
	std::optional<Refusal>	Admit(const std::string& name, const ResourceValues& reserve, bool compose, const Lease* replacing, bool brief = false);
	std::string		Culprits(int resource) const;
	std::string		FormatAmount(int resource, double value) const;
	std::string		DescribeValues(const ResourceValues& values) const;

	// Observation
	void		Attribute(const MachineSample& sample);
	void		CheckLiveness(const MachineSample& sample);
	void		ServeQueue();
	Availability	JudgeAvailability();
	std::vector<BookView::ResourceRow>	ResourceRows() const;
	static uint32_t	AskMask(const ResourceValues& values);
	std::optional<Refusal>	QueueAhead(const std::string& name, int rank, uint32_t asks) const;
	static std::string		WaitingReason(const Refusal& refusal);
	static uint32_t	GpuMask() { return (1u << kGpu) | (1u << kVram); }
	void		Notify(const std::string& text);
	void		AddAgentNotes(Reply& reply, const std::optional<ProcessKey>& caller);

	// Text
	std::string	Describe(const Lease& lease) const;
	std::string	DescribeHolder(HolderStatus status) const;
	std::string	DescribeWork(const Lease& lease) const;
	Json		LeaseJson(const Lease& lease, HolderStatus holder) const;
	Reply		Gone(int64_t leaseId);
	Reply		Listing(const std::string& project, uint32_t callerPid);

	std::optional<Reply>	FindRepeat(const std::string& name, const std::string& req);
	void					StoreRepeat(const std::string& name, const std::string& req, const Reply& reply);
	void					Prune();
	void					Note(const std::string& line);
	void					Touch() { revision++; }

	ISystem&						system;
	IClock&							clock;
	Config							config;
	int64_t							nextLeaseId = 1;
	int64_t							nextTicket = 1;
	int64_t							nextNotice = 1;
	std::map<int64_t, Lease>		leases;		// Active and Orphaned only
	std::map<int64_t, Tombstone>	ended;		// recent ends, for "gone" replies
	std::map<std::string, Repeat>	repeats;	// name + request ID
	std::vector<Waiter>				queue;
	std::map<std::string, int64_t>	familyServed;	// family -> last grant, for turns
	std::map<std::string, HistoryEntry>	history;	// task -> past peaks
	std::deque<Notice>				notices;
	GameMode						game;
	MachineSample					last;		// latest sample, simulation applied
	double							cpuSmoothed = 0;
	Availability					availability = Availability::Free;	// judged after every sample
	int64_t							gpuAskedAt = 0;	// a GPU request was refused for want of a GPU % reading
	std::deque<std::string>			log;
	uint64_t						logTotal = 0;
	uint64_t						revision = 0;
	uint64_t						configRevision = 0;
};
