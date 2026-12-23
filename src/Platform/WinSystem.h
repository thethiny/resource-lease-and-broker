#pragma once
#include "../Core/Machine.h"
#include "../Core/System.h"
#include "Docker.h"
#include "Jobs.h"
#include "Sampler.h"
#include <functional>
#include <memory>

// The real machine: process lookups, the sampler, AgentLease run jobs, Docker stacks, and the owner's buttons.
class WinSystem : public ISystem, public IClock
{
public:
	// jobPrefix keeps a test broker's jobs apart from a real one; onChange wakes the sampler early
	// (a job emptied, a stack started or stopped).
	WinSystem(const std::wstring& jobPrefix, std::function<void()> onChange);

	std::optional<ProcessKey>	FindHolder(uint32_t callerPid) override;
	bool						IsAlive(const ProcessKey& process) override;
	std::string					AttachToJob(int64_t leaseId, uint32_t pid) override;
	void						CloseJob(int64_t leaseId) override;
	bool						SuspendProcesses(const std::vector<ProcessKey>& processes, bool suspend) override;
	bool						EndProcesses(int64_t leaseId, const std::vector<ProcessKey>& processes) override;
	bool						PauseCompose(const std::string& project, bool pause) override;
	void						WatchCompose(const std::set<std::string>& projects) override;

	int64_t		Now() override;
	uint64_t	NowTicks() override;
	std::string	FormatClock(int64_t unixTime) override;

	MachineSample	Sample(bool gpuDetail);
	bool			ReopenJob(int64_t leaseId) { return jobs.Reopen(leaseId); }

private:
	Sampler		sampler;
	Jobs		jobs;
	Docker		docker;
};

std::string		Utf8(const std::wstring& text);
std::wstring	Wide(const std::string& text);
