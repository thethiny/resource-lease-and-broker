#pragma once
#include "../Core/Version.h"
#include <mutex>
#include <optional>
#include <string>

// Updates, and the one owner of them: the latest release found on GitHub, the owner's reminder choice (update.json in
// the settings folder), and applying an update. Applying downloads the new AgentResourceBroker.exe and AgentLease.exe
// into a temp folder, checks them against the release's SHA256SUMS.txt, and starts the NEW broker with --install: it
// isn't locked (it runs from the temp folder), and its installer already exits this broker, swaps the programs, puts
// the old ones back if that fails, and starts the installed copy. No separate updater program to keep in step.
//
// AGENT_BROKER_UPDATE_URL (tests only) replaces the GitHub address of the latest release; with it plain http works.

struct Release
{
	std::string		version;		// "1.2.0" (the tag without its v)
	std::string		page;			// the release's web page
	std::string		brokerUrl, leaseUrl, sumsUrl;
};

class Updater
{
public:
	static const char*	CurrentVersion();		// this build's version; "0.0.0" for a local build

	// The latest release, from the network (blocking: run it off the window's thread). Empty error when it worked.
	std::optional<Release>	Check(std::string& error);
	// What Check found last, when it's newer than this build.
	std::optional<Release>	Available();

	// Automatic checks: not for a local build, and only while the owner's reminder says so.
	bool		Due();
	void		RemindIn(int64_t seconds);
	void		Never();

	// Downloads, verifies and starts the new installer (this broker is then asked to exit). Empty on success.
	std::wstring	Apply(const Release& release, bool startWithWindows);
	// Temp folders of earlier updates (the installer that ran from one has exited by now).
	static void		CleanUp();

private:
	UpdatePrefs		LoadPrefs();					// callers hold lock
	void			SavePrefs(const UpdatePrefs& prefs);

	std::mutex				lock;					// found, and update.json
	std::optional<Release>	found;
};
