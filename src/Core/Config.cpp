#include "Config.h"
#include "Format.h"
#include <algorithm>
#include <cmath>

const char* ResourceName(int resource)
{
	static const char* const kNames[] = { "RAM", "CPU", "GPU", "VRAM" };
	return resource >= 0 && resource < kResourceCount ? kNames[resource] : "?";
}

const char* TierName(int tier)
{
	static const char* const kNames[] = { "small", "medium", "big" };
	return tier >= 0 && tier < kTierCount ? kNames[tier] : "?";
}

Config Config::Defaults(double cpuCores)
{
	Config config;
	double cores = cpuCores > 0 ? cpuCores : 16;

	// Starting setting: 4 / 6 / 8 GB of RAM stay free.
	config.limits[kRam] = { 1.0 * kGB, 4.0 * kGB, { 4.0 * kGB, 6.0 * kGB, 8.0 * kGB } };
	// Up to half the cores is small, up to three quarters medium, more is big (8 / 12 of 16).
	config.limits[kCpu] = { std::floor(cores / 2) + 1, std::floor(cores * 3 / 4) + 1, { 2, 4, 4 } };
	// Any GPU or VRAM use is big. A GPU task starts only while at most 2 GB of VRAM is in use (the owner, 2026-12-23).
	config.limits[kGpu] = { 1, 1, { 0, 0, 0 } };
	config.limits[kVram] = { 1, 1, { 0, 0, 0 } };
	config.gpuStartVramUsed = 2 * kGB;

	config.watchList =
	{
		{ "Starfall",	{ "Starfall*" },	{},	{ true, true, true, true } },
		{ "Brawl",		{ "Brawl2*" },		{},	{ true, false, true, true } },
		{ "Meadow",		{ "Meadow*" },		{},	{ true, false, false, false } },
	};
	config.expected = { "vmmem*", "wsl*.exe", "docker*.exe", "com.docker.*", "Code.exe" };
	config.listAbove = kGB;
	return config;
}

static Json Strings(const std::vector<std::string>& values)
{
	Json array = Json::Array();
	for (const auto& value : values)
		array.Push(value);
	return array;
}

static std::vector<std::string> ReadStrings(const Json& array)
{
	std::vector<std::string> values;
	for (const Json& item : array.Items())
		if (item.IsString() && !item.AsString().empty())
			values.push_back(item.AsString());
	return values;
}

static const char* const kResourceKeys[] = { "ram", "cpu", "gpu", "vram" };
static const char* const kTierKeys[] = { "small", "medium", "big" };

Json Config::Save() const
{
	Json json = Json::Object();
	json.Set("version", 1);

	Json limitsJson = Json::Object();
	for (int r = 0; r < kResourceCount; r++)
	{
		Json item = Json::Object();
		item.Set("mediumFrom", limits[r].mediumFrom);
		item.Set("bigFrom", limits[r].bigFrom);
		Json keep = Json::Object();
		for (int t = 0; t < kTierCount; t++)
			keep.Set(kTierKeys[t], limits[r].keepFree[t]);
		item.Set("keepFree", keep);
		limitsJson.Set(kResourceKeys[r], item);
	}
	json.Set("limits", limitsJson);

	Json t = Json::Object();
	t.Set("sample", timings.sample);
	t.Set("workEndedGrace", timings.workEndedGrace);
	t.Set("adoptWindow", timings.adoptWindow);
	t.Set("neverStartedGrace", timings.neverStartedGrace);
	t.Set("overrunOwnerNotice", timings.overrunOwnerNotice);
	t.Set("renewInterval", timings.renewInterval);
	t.Set("gameLinger", timings.gameLinger);
	t.Set("hungAfter", timings.hungAfter);
	t.Set("waiterCheck", timings.waiterCheck);
	json.Set("timings", t);

	Json watch = Json::Array();
	for (const WatchEntry& entry : watchList)
	{
		Json item = Json::Object();
		item.Set("name", entry.name);
		item.Set("patterns", Strings(entry.patterns));
		item.Set("exceptions", Strings(entry.exceptions));
		Json needs = Json::Array();
		for (int r = 0; r < kResourceCount; r++)
			if (entry.needs[r])
				needs.Push(kResourceKeys[r]);
		item.Set("needs", needs);
		watch.Push(item);
	}
	json.Set("watchList", watch);
	json.Set("expected", Strings(expected));
	json.Set("listAbove", listAbove);
	json.Set("overClaimMargin", overClaimMargin);
	json.Set("familyMaxLeases", familyMaxLeases);
	json.Set("familyMaxBig", familyMaxBig);
	json.Set("gpuStartVramUsed", gpuStartVramUsed);

	if (simulation.enabled)
	{
		Json sim = Json::Object();
		sim.Set("enabled", true);
		sim.Set("ramTotal", simulation.ramTotal);
		sim.Set("cpuCores", simulation.cpuCores);
		sim.Set("vramTotal", simulation.vramTotal);
		sim.Set("vramUsed", simulation.vramUsed);
		sim.Set("gpuUsed", simulation.gpuUsed);
		sim.Set("count", Strings(simulation.count));
		json.Set("simulation", sim);
	}
	return json;
}

Config Config::Load(const Json& json, double cpuCores)
{
	Config config = Defaults(cpuCores);
	if (!json.IsObject())
		return config;

	for (int r = 0; r < kResourceCount; r++)
	{
		const Json& item = json["limits"][kResourceKeys[r]];
		if (!item.IsObject())
			continue;
		ResourceLimits& limits = config.limits[r];
		limits.mediumFrom	= item["mediumFrom"].AsDouble(limits.mediumFrom);
		limits.bigFrom		= item["bigFrom"].AsDouble(limits.bigFrom);
		for (int t = 0; t < kTierCount; t++)
			limits.keepFree[t] = item["keepFree"][kTierKeys[t]].AsDouble(limits.keepFree[t]);
	}

	const Json& t = json["timings"];
	Timings& timings = config.timings;
	timings.sample				= std::max<int64_t>(1, t["sample"].AsInt(timings.sample));
	timings.workEndedGrace		= t["workEndedGrace"].AsInt(timings.workEndedGrace);
	timings.adoptWindow			= t["adoptWindow"].AsInt(timings.adoptWindow);
	timings.neverStartedGrace	= t["neverStartedGrace"].AsInt(timings.neverStartedGrace);
	timings.overrunOwnerNotice	= t["overrunOwnerNotice"].AsInt(timings.overrunOwnerNotice);
	timings.renewInterval		= t["renewInterval"].AsInt(timings.renewInterval);
	timings.gameLinger			= t["gameLinger"].AsInt(timings.gameLinger);
	timings.hungAfter			= t["hungAfter"].AsInt(timings.hungAfter);
	timings.waiterCheck			= std::max<int64_t>(1, t["waiterCheck"].AsInt(timings.waiterCheck));

	if (json["watchList"].IsArray())
	{
		config.watchList.clear();
		for (const Json& item : json["watchList"].Items())
		{
			WatchEntry entry;
			entry.name			= item["name"].AsString();
			entry.patterns		= ReadStrings(item["patterns"]);
			entry.exceptions	= ReadStrings(item["exceptions"]);
			for (const std::string& need : ReadStrings(item["needs"]))
				for (int r = 0; r < kResourceCount; r++)
					if (ToLower(need) == kResourceKeys[r])
						entry.needs[r] = true;
			if (!entry.name.empty() && !entry.patterns.empty())
				config.watchList.push_back(entry);
		}
	}
	if (json["expected"].IsArray())
		config.expected = ReadStrings(json["expected"]);
	config.listAbove		= json["listAbove"].AsInt(config.listAbove);
	config.overClaimMargin	= json["overClaimMargin"].AsDouble(config.overClaimMargin);
	config.familyMaxLeases	= (int)json["familyMaxLeases"].AsInt(config.familyMaxLeases);
	config.familyMaxBig		= (int)json["familyMaxBig"].AsInt(config.familyMaxBig);
	config.gpuStartVramUsed	= json["gpuStartVramUsed"].AsInt(config.gpuStartVramUsed);

	const Json& sim = json["simulation"];
	if (sim["enabled"].AsBool())
	{
		config.simulation.enabled	= true;
		config.simulation.ramTotal	= sim["ramTotal"].AsInt();
		config.simulation.cpuCores	= sim["cpuCores"].AsDouble();
		config.simulation.vramTotal	= sim["vramTotal"].AsInt();
		config.simulation.vramUsed	= sim["vramUsed"].AsInt();
		config.simulation.gpuUsed	= sim["gpuUsed"].AsDouble();
		config.simulation.count		= ReadStrings(sim["count"]);
	}
	return config;
}
