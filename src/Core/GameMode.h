#pragma once
#include "Config.h"
#include "Machine.h"
#include <array>
#include <set>
#include <string>
#include <vector>

// Game mode lifecycle. Every change goes through Transition and its table.
//   Off       -> On			a watch-list program runs, or the owner switches it on
//   On        -> Lingering	the game closed (and no manual switch)
//   Lingering -> On			the game is back within the linger time
//   Lingering -> Off			the linger time passed
//   On        -> Off			the owner switches it off by hand while no game runs
enum class GameState { Off, On, Lingering };
const char* GameStateName(GameState state);

struct GameMatch
{
	std::string	name;			// watch-list entry
	int			processes = 0;
	int64_t		ram = 0;
	int64_t		vram = 0;
	std::array<bool, kResourceCount>	needs{};
};

class GameMode
{
public:
	// ownedPids: processes that belong to a lease (an agent's own test run of a game is not game mode)
	void	Observe(const MachineSample& sample, const std::set<uint32_t>& ownedPids, const Config& config, int64_t now);
	void	SetManual(bool on, int64_t now);

	bool		Active() const	{ return state != GameState::Off; }
	GameState	State() const	{ return state; }
	bool		Manual() const	{ return manual; }
	int64_t		Since() const	{ return since; }
	int64_t		LingerEnds() const { return lingerEnds; }
	const std::array<bool, kResourceCount>&	Needs() const { return needs; }
	const std::vector<GameMatch>&			Matches() const { return matches; }
	std::string	Who() const;		// "MyGame", "MyGame and OtherGame", "the owner (switched on by hand)"

	// Watch-list matching, also used by the dialog's live preview.
	static bool	EntryMatches(const WatchEntry& entry, const std::string& exe);

private:
	bool	Transition(GameState to, int64_t now);

	GameState				state = GameState::Off;
	bool					manual = false;
	int64_t					since = 0;
	int64_t					lingerEnds = 0;
	std::array<bool, kResourceCount>	needs{};
	std::vector<GameMatch>	matches;
	std::vector<std::string> lastNames;		// kept while lingering, for the reason text
};
