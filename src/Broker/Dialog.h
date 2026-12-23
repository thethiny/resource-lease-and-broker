#pragma once
#include <string>

class Broker;

// The owner's window: game mode, leases and the queue, notices, the watch list, the process list and the limits.
// Runs its own message loop on the calling thread. It lives in the tray: closing the window hides it, the tray
// icon's menu opens it again or stops the broker. hidden: start in the tray only (when started with Windows).
// screenshotFolder (test only): saves each page as a PNG there once, after the first refresh, then stops.
void RunDialog(Broker& broker, const std::wstring& screenshotFolder, bool hidden);
