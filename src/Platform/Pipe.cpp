#include "Pipe.h"
#include "../Core/Protocol.h"
#include <vector>

std::wstring PipeName()
{
	wchar_t buffer[256];
	DWORD length = GetEnvironmentVariableW(kPipeEnvironment, buffer, 256);
	if (length > 0 && length < 256)
	{
		std::wstring name = buffer;
		if (name.rfind(L"\\\\.\\pipe\\", 0) != 0)
			name = L"\\\\.\\pipe\\" + name;
		return name;
	}
	return kDefaultPipeName;
}

bool ReadMessage(HANDLE pipe, std::string& message)
{
	message.clear();
	std::vector<char> buffer(4096);
	for (;;)
	{
		DWORD read = 0;
		BOOL ok = ReadFile(pipe, buffer.data(), (DWORD)buffer.size(), &read, nullptr);
		message.append(buffer.data(), read);
		if (message.size() > kMaxMessageBytes)
			return false;
		if (ok)
			return true;
		if (GetLastError() != ERROR_MORE_DATA)
			return false;
	}
}

bool WriteMessage(HANDLE pipe, const std::string& message)
{
	DWORD written = 0;
	return WriteFile(pipe, message.data(), (DWORD)message.size(), &written, nullptr) && written == message.size();
}

bool CallBroker(const std::wstring& pipeName, const std::string& request, const std::function<bool(const std::string&)>& onReply, std::string& error)
{
	HANDLE pipe = INVALID_HANDLE_VALUE;
	for (int attempt = 0; attempt < 5; attempt++)
	{
		pipe = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
		if (pipe != INVALID_HANDLE_VALUE)
			break;
		DWORD code = GetLastError();
		if (code == ERROR_FILE_NOT_FOUND)
		{
			error = "the broker isn't running (AgentResourceBroker.exe). Ask the owner to start it.";
			return false;
		}
		if (code != ERROR_PIPE_BUSY || !WaitNamedPipeW(pipeName.c_str(), 2000))
			break;
	}
	if (pipe == INVALID_HANDLE_VALUE)
	{
		error = "the broker didn't answer (error " + std::to_string(GetLastError()) + ").";
		return false;
	}

	DWORD mode = PIPE_READMODE_MESSAGE;
	bool ok = SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr) && WriteMessage(pipe, request);
	std::string reply;
	while (ok)
	{
		ok = ReadMessage(pipe, reply);
		if (ok && !onReply(reply))
			break;
	}
	if (!ok)
		error = "the connection to the broker broke (error " + std::to_string(GetLastError()) + ").";
	CloseHandle(pipe);
	return ok;
}
