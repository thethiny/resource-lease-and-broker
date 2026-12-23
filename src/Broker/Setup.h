#pragma once
#include <string>

// The broker's place on this user's PC, and the one owner of it: the install folder, the folder's entry in the user's
// PATH, the Start with Windows entry, and the settings folder. Nothing else is written: no admin rights, no system
// files, no system PATH.
//
// AGENT_BROKER_SETUP_TEST=<scratch folder> points all of it at scratch places (folders under it, test registry keys
// under HKCU\Software\AgentResourceBroker), for the tests. With it, AGENT_BROKER_PIPE also keeps the tests away from
// the owner's broker: the window that exit/show messages go to is found by the pipe it serves.

// Starting a copy that isn't the installed one: asks "Install, or run portable?" like a portable/installable app.
enum class StartChoice { Install, Portable, Cancel };
StartChoice		AskInstallOrPortable(bool& startWithWindows);
// The question's Start with Windows tick: on for a first install, else as it is now (an update keeps the choice).
bool			DefaultStartWithWindows();

bool			IsInstalledCopy();
std::wstring	InstallFolder();		// empty when Windows can't say where per-user programs go
// %LOCALAPPDATA%\AgentResourceBroker: config.json and state.json, for installed and portable copies alike. Empty when
// Windows can't say where local app data goes.
std::wstring	SettingsFolder();
// Where downloads and the uninstall helper go: %TEMP%, or the tests' scratch folder. Empty when there's none.
std::wstring	WorkFolder();

// Copies both programs into the install folder, adds the folder to the user's PATH, sets Start with Windows as asked,
// and starts the installed copy. An update stages the new programs first, then asks the running broker to exit and
// swaps them in (programs in use are renamed aside); whatever happens after that exit, a broker is started again.
// Run on the installed copy itself it only sets PATH and Start with Windows. Empty on success, else why not.
std::wstring	Install(bool startWithWindows);
// Takes the folder off the PATH, removes the Start with Windows entry that starts it, and removes the installed
// programs (and the settings files unless kept) once this process has exited. A running broker is asked to exit
// first, unless this is that broker (the tray's Uninstall, which exits right after). Empty on success, else why not;
// note, when given, gets what the owner should know even so (an AgentLease still in use is removed later).
std::wstring	Uninstall(bool keepSettings, bool fromThisBroker, std::wstring* note = nullptr);
// The second half of an uninstall, run by a copy of the broker in a folder of its own under %TEMP%
// (--finish-uninstall <handle>): waits for the process behind the handle it was given to end, deletes the settings
// files if asked, then the broker's own files and its folder if that empties it. Files still in use are retried for
// 10 minutes, then at the next sign-in (HKCU RunOnce; an install before then cancels it). Exit code for the process.
// installId: the install.id of the install being removed ("" for one from before install.id); a different one in
// the folder means it was installed again, and the helper stops.
int				FinishUninstall(unsigned long long waitHandle, const std::wstring& installId, bool removeSettings);
// An uninstall is left for the next sign-in: its helper must stay where it is until then.
bool			UninstallPending();

// Start with Windows: the current user's Run entry, starting this exe with --hidden. Ticked only when it points here.
bool			StartsWithWindows();
bool			SetStartWithWindows(bool on);
// The installed copy has Start with Windows, whichever copy asks (an update run from a download keeps it).
bool			InstalledStartsWithWindows();
// AGENT_BROKER_SETUP_TEST is set: the tests run.
bool			IsSetupTest();

// The broker window's class: one per pipe, so a test broker and the owner's broker never get each other's messages.
std::wstring	BrokerWindowClass();
// A second start of the broker: show the running one's window. False when none was found.
bool			ShowRunningBroker();
// Asks a running broker to exit (an update installs over it). True once its pipe is gone.
bool			ExitRunningBroker();

extern const wchar_t* const kShowMessageName;
extern const wchar_t* const kExitMessageName;
extern const wchar_t* const kUninstallFolderPrefix;	// %TEMP%\AgentResourceBroker-uninstall-<n>: an uninstall helper
