#pragma once
#include "../Core/Machine.h"
#include <map>
#include <memory>

// Takes MachineSamples: one NtQuerySystemInformation call for every process (memory, CPU time, I/O, thread states),
// GlobalMemoryStatusEx and GetSystemTimes for the totals, and GPU performance counters only when asked for detail.
class Sampler
{
public:
	Sampler();
	~Sampler();

	MachineSample	Take(bool gpuDetail);

private:
	struct Gpu;
	void			ReadGpu(MachineSample& sample, bool detail);

	std::map<uint64_t, uint64_t>	previousCpu;	// pid << 32 ^ start -> kernel + user ticks
	uint64_t						previousWall = 0;
	uint64_t						previousIdle = 0, previousBusy = 0;
	std::unique_ptr<Gpu>			gpu;
	bool							detailPrimed = false;	// the GPU engine counter is a rate: its first read after a gap is no use
	std::vector<unsigned char>		buffer;
};
