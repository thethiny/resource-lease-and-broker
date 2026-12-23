#pragma once
#include "Json.h"
#include <array>
#include <cstdint>
#include <string>
#include <vector>

// The owner's settings: tiers, timings, the watch list, expected programs, family limits.
// Owned by LeaseBook (it applies them); the dialog edits a copy and hands it back through LeaseBook::SetConfig.

enum Resource { kRam, kCpu, kGpu, kVram, kResourceCount };
enum Tier { kSmall, kMedium, kBig, kTierCount };

const char*	ResourceName(int resource);		// "RAM", "CPU", "GPU", "VRAM"
const char*	TierName(int tier);				// "small", "medium", "big"

using ResourceValues = std::array<double, kResourceCount>;	// bytes for RAM and VRAM, cores for CPU, percent for GPU

struct ResourceLimits
{
	double						mediumFrom = 0;		// a claim this size or more is at least medium
	double						bigFrom = 0;		// a claim this size or more is big
	std::array<double, kTierCount>	keepFree{};		// what must stay free after a grant, per tier
};

struct WatchEntry
{
	std::string					name;				// "MyGame"
	std::vector<std::string>	patterns;			// "MyGame*"
	std::vector<std::string>	exceptions;			// "mygame-helper*"
	std::array<bool, kResourceCount>	needs{};	// what the game needs; leases heavy on one of these wait
};

struct Timings
{
	int64_t	sample				= 3;		// seconds between machine samples
	int64_t	workEndedGrace		= 300;		// work ended, no release: lease freed after this (agent unresponsive)
	int64_t	adoptWindow			= 300;		// orphaned lease waits this long for an adopter
	int64_t	neverStartedGrace	= 600;		// a lease with no work under it is freed after this
	int64_t	overrunOwnerNotice	= 900;		// past its stated duration this long: owner notice
	int64_t	renewInterval		= 300;		// fallback when the holder can't be found: two missed renewals make it stale
	int64_t	gameLinger			= 120;		// game mode stays on this long after the game closes
	int64_t	hungAfter			= 1200;		// no CPU and no disk for this long: "no progress" in the dialog
	int64_t	waiterCheck			= 2;		// how often a waiting AgentLease is checked for having gone away
};

// Test only: the broker acts as if the machine had these totals and only the matching programs ran.
struct Simulation
{
	bool						enabled = false;
	int64_t						ramTotal = 0;
	double						cpuCores = 0;
	int64_t						vramTotal = 0;
	int64_t						vramUsed = 0;
	double						gpuUsed = 0;
	std::vector<std::string>	count;				// programs that count, e.g. "FakeLoad*"
};

struct Config
{
	std::array<ResourceLimits, kResourceCount>	limits;
	Timings						timings;
	std::vector<WatchEntry>		watchList;
	std::vector<std::string>	expected;			// shown as known in refusals: Docker, WSL, VS Code
	int64_t						listAbove = 0;		// refusals list programs using at least this much RAM
	double						overClaimMargin = 0.25;	// using this much over the reserve: owner notice
	int							familyMaxLeases = 2;
	int							familyMaxBig = 1;
	int64_t						gpuStartVramUsed = 0;	// a GPU task starts only while at most this much VRAM is in use
	bool						closeExits = false;		// the window's X: exits the broker (else: keeps it in the tray)
	Simulation					simulation;

	static Config	Defaults(double cpuCores);
	Json			Save() const;
	static Config	Load(const Json& json, double cpuCores);	// missing fields keep their defaults
};
