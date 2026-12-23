#pragma once
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <vector>

// A process by ID plus start time: Windows reuses process IDs, the pair is unique.
struct ProcessKey
{
	uint32_t	pid = 0;
	uint64_t	startTime = 0;	// FILETIME ticks

	bool operator==(const ProcessKey& other) const { return pid == other.pid && startTime == other.startTime; }
	bool operator!=(const ProcessKey& other) const { return !(*this == other); }
	bool operator<(const ProcessKey& other) const { return pid != other.pid ? pid < other.pid : startTime < other.startTime; }
};

// What the core asks of the machine. WinSystem answers for real, tests use a fake.
class ISystem
{
public:
	virtual ~ISystem() = default;

	// The Claude Code process above the caller, if one is found.
	virtual std::optional<ProcessKey>	FindHolder(uint32_t callerPid) = 0;
	virtual bool						IsAlive(const ProcessKey& process) = 0;

	// AgentLease run: put a started (still suspended) process into the lease's job. Empty on success, else why not.
	virtual std::string	AttachToJob(int64_t leaseId, uint32_t pid) = 0;
	virtual void		CloseJob(int64_t leaseId) = 0;

	// Owner buttons. Suspend stops CPU and GPU only; memory stays held.
	virtual bool		SuspendProcesses(const std::vector<ProcessKey>& processes, bool suspend) = 0;
	virtual bool		EndProcesses(int64_t leaseId, const std::vector<ProcessKey>& processes) = 0;
	virtual bool		PauseCompose(const std::string& project, bool pause) = 0;

	// The Docker stacks named by live leases; the sampler reports on these only.
	virtual void		WatchCompose(const std::set<std::string>& projects) = 0;
};

class IClock
{
public:
	virtual ~IClock() = default;

	virtual int64_t		Now() = 0;							// unix seconds
	virtual uint64_t	NowTicks() = 0;						// FILETIME ticks, for comparing with process start times
	virtual std::string	FormatClock(int64_t unixTime) = 0;	// local "18:40"
};
