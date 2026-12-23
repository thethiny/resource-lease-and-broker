#pragma once
#include <string>

class Broker;

// The owner's window: game mode, leases and the queue, notices, the watch list, the process list and the limits.
// Runs its own message loop on the calling thread. Closing it stops the broker (until the tray icon exists).
// screenshotFolder (test only): saves each page as a PNG there once, after the first refresh.
void RunDialog(Broker& broker, const std::wstring& screenshotFolder);
