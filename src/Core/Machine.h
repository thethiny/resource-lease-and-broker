#pragma once
#include "System.h"
#include <cstdint>
#include <map>
#include <string>
#include <vector>

// One look at the machine, taken by the platform sampler every few seconds and handed to LeaseBook::Observe.

struct ProcessSample
{
	ProcessKey	key;
	uint32_t	parentPid = 0;
	std::string	exe;				// lower case, e.g. "mygameclient-win64-shipping.exe"
	int64_t		ram = 0;			// working set, bytes
	double		cpu = 0;			// cores used since the last sample
	uint64_t	io = 0;				// bytes read + written, running total
	int64_t		vram = 0;			// dedicated GPU memory, bytes (only when gpuDetail)
	double		gpu = 0;			// percent of the GPU (only when gpuDetail)
	bool		suspended = false;	// every thread suspended
};

struct ComposeSample
{
	int			running = 0;		// running containers of the stack
	int64_t		ram = 0;			// summed container memory, when ramKnown
	bool		ramKnown = false;
	bool		known = true;		// false while Docker doesn't answer or its event stream is down: running says nothing
};

struct MachineSample
{
	int64_t		at = 0;				// unix seconds
	int64_t		ramTotal = 0;
	int64_t		ramAvailable = 0;
	double		cpuCores = 0;		// logical processors
	double		cpuUsed = 0;		// cores busy since the last sample
	int64_t		vramTotal = 0;
	int64_t		vramUsed = 0;
	double		gpuUsed = 0;		// percent, highest engine
	bool		gpuDetail = false;	// per-process vram/gpu and gpuUsed filled in
	bool		gpuMeasurable = false;	// this PC has the GPU counters (else GPU % can't be known at all)

	std::vector<ProcessSample>					processes;
	std::map<int64_t, std::vector<ProcessKey>>	jobs;		// lease ID -> processes in its AgentLease run job
	std::map<std::string, ComposeSample>		compose;	// watched Docker stacks
};

// FILETIME ticks (100 ns since 1601) <-> unix seconds
constexpr uint64_t kUnixEpochTicks = 116444736000000000ull;
inline int64_t TicksToUnix(uint64_t ticks) { return ticks > kUnixEpochTicks ? (int64_t)((ticks - kUnixEpochTicks) / 10000000ull) : 0; }
inline uint64_t UnixToTicks(int64_t unixTime) { return (uint64_t)unixTime * 10000000ull + kUnixEpochTicks; }
