#pragma once
#include <functional>
#include <string>
#include <windows.h>

std::wstring	PipeName();			// AGENT_BROKER_PIPE, or the default
// The default: one per Windows user (kDefaultPipeName plus the user's SID), so two people signed in to the same PC
// (fast user switching) each have their own broker, and the same user over SSH still reaches theirs.
std::wstring	DefaultPipeName();
std::wstring	CurrentUserSid();		// "S-1-5-21-..."; empty if Windows won't say

// The broker's pipe: owned by this user and open to this user and SYSTEM only. CallBroker refuses a pipe that another
// user owns, so a program of someone else on the PC can't stand in for the broker.
struct PipeSecurity
{
	PipeSecurity();
	~PipeSecurity();
	PipeSecurity(const PipeSecurity&) = delete;
	PipeSecurity& operator=(const PipeSecurity&) = delete;

	SECURITY_ATTRIBUTES		attributes{};
	PSECURITY_DESCRIPTOR	descriptor = nullptr;
};
bool			ReadMessage(HANDLE pipe, std::string& message);
bool			WriteMessage(HANDLE pipe, const std::string& message);

// Sends one request and hands each reply message to onReply until it returns false (a waiting request gets
// "queued" first, then its answer). False with error set when the broker can't be reached.
bool			CallBroker(const std::wstring& pipeName, const std::string& request, const std::function<bool(const std::string&)>& onReply, std::string& error);
