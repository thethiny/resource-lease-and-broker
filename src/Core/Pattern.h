#pragma once
#include <string>
#include <vector>

// Name patterns for the watch list and expected programs: * and ?, case ignored.
// "MyGame*" matches "MyGameClient-Win64-Shipping.exe"; "Game2.exe" matches only itself.
bool		GlobMatch(const std::string& pattern, const std::string& text);
bool		MatchesAny(const std::vector<std::string>& patterns, const std::string& text);

// A pattern proposed from an exe name: "MyGameClient-Win64-Shipping.exe" -> "MyGame*", "Game2.exe" -> "Game2*".
std::string	ProposePattern(const std::string& exeName);
