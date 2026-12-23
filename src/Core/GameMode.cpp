#include "GameMode.h"
#include "Pattern.h"

const char* GameStateName(GameState state)
{
	switch (state)
	{
	case GameState::On:			return "on";
	case GameState::Lingering:	return "lingering";
	default:					return "off";
	}
}

bool GameMode::EntryMatches(const WatchEntry& entry, const std::string& exe)
{
	return MatchesAny(entry.patterns, exe) && !MatchesAny(entry.exceptions, exe);
}

bool GameMode::Transition(GameState to, int64_t now)
{
	struct Allowed { GameState from, to; };
	static const Allowed kTable[] =
	{
		{ GameState::Off,		GameState::On },
		{ GameState::On,		GameState::Lingering },
		{ GameState::Lingering,	GameState::On },
		{ GameState::Lingering,	GameState::Off },
		{ GameState::On,		GameState::Off },
	};
	for (const Allowed& entry : kTable)
	{
		if (entry.from == state && entry.to == to)
		{
			if (to == GameState::On && state == GameState::Off)
				since = now;
			state = to;
			return true;
		}
	}
	return false;
}

void GameMode::Observe(const MachineSample& sample, const std::set<uint32_t>& ownedPids, const Config& config, int64_t now)
{
	matches.clear();
	for (const WatchEntry& entry : config.watchList)
	{
		GameMatch match;
		match.name = entry.name;
		match.needs = entry.needs;
		for (const ProcessSample& process : sample.processes)
		{
			if (ownedPids.count(process.key.pid) || !EntryMatches(entry, process.exe))
				continue;
			match.processes++;
			match.ram += process.ram;
			match.vram += process.vram;
		}
		if (match.processes)
			matches.push_back(match);
	}

	bool detected = !matches.empty();
	if (detected)
	{
		needs = {};
		lastNames.clear();
		for (const GameMatch& match : matches)
		{
			lastNames.push_back(match.name);
			for (int r = 0; r < kResourceCount; r++)
				needs[r] = needs[r] || match.needs[r];
		}
	}
	if (manual)
		needs = { true, true, true, true };

	bool wanted = detected || manual;
	switch (state)
	{
	case GameState::Off:
		if (wanted)
			Transition(GameState::On, now);
		break;
	case GameState::On:
		if (!wanted)
		{
			Transition(GameState::Lingering, now);
			lingerEnds = now + config.timings.gameLinger;
		}
		break;
	case GameState::Lingering:
		if (wanted)
			Transition(GameState::On, now);
		else if (now >= lingerEnds)
		{
			Transition(GameState::Off, now);
			needs = {};
			lastNames.clear();
		}
		break;
	}
}

void GameMode::SetManual(bool on, int64_t now)
{
	manual = on;
	if (on)
	{
		needs = { true, true, true, true };
		if (state != GameState::On)
			Transition(GameState::On, now);
	}
	else if (state == GameState::On && matches.empty())
	{
		// Switched off by hand: no linger.
		Transition(GameState::Off, now);
		needs = {};
		lastNames.clear();
	}
}

std::string GameMode::Who() const
{
	if (manual && matches.empty())
		return "the owner switched game mode on";
	std::string names;
	for (size_t i = 0; i < lastNames.size(); i++)
	{
		if (i)
			names += i + 1 == lastNames.size() ? (lastNames.size() > 2 ? ", and " : " and ") : ", ";
		names += lastNames[i];
	}
	if (names.empty())
		names = "a game";
	return "the owner is playing " + names;
}
