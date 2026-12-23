#pragma once
#include <functional>
#include <string>
#include <windows.h>

std::wstring	PipeName();		// AGENT_BROKER_PIPE, or the default
bool			ReadMessage(HANDLE pipe, std::string& message);
bool			WriteMessage(HANDLE pipe, const std::string& message);

// Sends one request and hands each reply message to onReply until it returns false (a waiting request gets
// "queued" first, then its answer). False with error set when the broker can't be reached.
bool			CallBroker(const std::wstring& pipeName, const std::string& request, const std::function<bool(const std::string&)>& onReply, std::string& error);
