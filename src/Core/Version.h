#pragma once
#include "Json.h"
#include <array>
#include <cstdint>
#include <optional>
#include <string>

// Release versions ("1.2.0", or a tag "v1.2.0") and the owner's update reminders. The Updater asks these; nothing
// else compares versions or decides when to remind.

using VersionNumber = std::array<int, 3>;	// major, minor, patch

// "v1.2.3" / "1.2.3" / "1.2" -> {1,2,3} / {1,2,3} / {1,2,0}. Anything else (letters, "1.2.3.4", "-rc1", empty) is
// refused: an update is offered only for a plain release version.
std::optional<VersionNumber>	ParseVersion(const std::string& text);
// This build's own version may also be a pre-release ("1.3.0-rc1": preRelease set), which comes before "1.3.0".
std::optional<VersionNumber>	ParseBuildVersion(const std::string& text, bool& preRelease);
// True only when latest is a plain release above current ("1.3.0" is above "1.3.0-rc1").
bool							IsNewerVersion(const std::string& latest, const std::string& current);
// A build without a release version ("0.0.0", a local build) never checks on its own.
bool							IsDevVersion(const std::string& version);
// The SHA-256 (lowercase hex) that a SHA256SUMS.txt gives for name, as sha256sum writes it: "<hash>  <name>" or
// "<hash> *<name>", one per line, CRLF or LF, any case. Empty when name isn't there.
//   Sha256SumFor("AB..(64 hex)  AgentLease.exe", "AgentLease.exe") -> "ab..(64 hex)"
std::string						Sha256SumFor(const std::string& sums, const std::string& name);

constexpr int64_t kRemindTomorrow	= 24 * 3600;
constexpr int64_t kRemindWeek		= 7 * 24 * 3600;
constexpr int64_t kUpdateCheckEvery	= 24 * 3600;	// automatic checks, while due

// The owner's answer to the last update offer, kept in update.json.
struct UpdatePrefs
{
	int64_t	remindAt = 0;		// unix seconds: no automatic offer before this ("remind me tomorrow / in 7 days")
	int64_t	checkedAt = 0;		// unix seconds: the last check, so an automatic one runs at most once a day
	bool	never = false;		// "Never": no automatic checks at all; "Check for updates" still works

	// Automatic check: due when not "never", the reminder time has passed, and the last check is a day old. Wall-clock
	// times, so a PC that sleeps through the day still checks when it wakes (the caller asks every hour).
	// Times further ahead than they can be (the clock was set forward, then back) count as not set, or the checks
	// would stop until the clock caught up.
	bool			Due(int64_t now) const
	{
		bool remindOver = now >= remindAt || remindAt > now + kRemindWeek;
		bool dayOver = now >= checkedAt + kUpdateCheckEvery || checkedAt > now;
		return !never && remindOver && dayOver;
	}
	void			Checked(int64_t now) { checkedAt = now; }
	void			RemindIn(int64_t now, int64_t seconds) { never = false; remindAt = now + seconds; }
	void			Never() { never = true; }

	Json				Save() const;
	static UpdatePrefs	Load(const Json& json);		// missing or bad fields keep their defaults
};
