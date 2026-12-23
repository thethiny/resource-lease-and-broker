#include "Pipe.h"
#include "../Core/Protocol.h"
#include <sddl.h>
#include <vector>

#include <aclapi.h>

std::wstring CurrentUserSid()
{
	static const std::wstring sid = []
	{
		std::wstring result;
		HANDLE token = nullptr;
		if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
		{
			DWORD size = 0;
			GetTokenInformation(token, TokenUser, nullptr, 0, &size);
			std::vector<BYTE> buffer(size ? size : 1);
			LPWSTR text = nullptr;
			if (size && GetTokenInformation(token, TokenUser, buffer.data(), size, &size) && ConvertSidToStringSidW(((TOKEN_USER*)buffer.data())->User.Sid, &text))
			{
				result = text;
				LocalFree(text);
			}
			CloseHandle(token);
		}
		return result;
	}();
	return sid;
}

std::wstring DefaultPipeName()
{
	std::wstring sid = CurrentUserSid();
	return sid.empty() ? std::wstring(kDefaultPipeName) : kDefaultPipeName + std::wstring(L"-") + sid;
}

PipeSecurity::PipeSecurity()
{
	// Owned by this user (only they, or an admin, can set that), open to this user and SYSTEM only.
	std::wstring sid = CurrentUserSid();
	if (!sid.empty())
	{
		std::wstring sddl = L"O:" + sid + L"D:P(A;;GA;;;" + sid + L")(A;;GA;;;SY)";
		ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr);
	}
	attributes.nLength = sizeof(attributes);
	attributes.lpSecurityDescriptor = descriptor;
	attributes.bInheritHandle = FALSE;
}

PipeSecurity::~PipeSecurity()
{
	if (descriptor)
		LocalFree(descriptor);
}

// The pipe's owner is this user: the broker sets it so; a program of another user can't.
static bool OwnedByThisUser(HANDLE pipe)
{
	PSID owner = nullptr;
	PSECURITY_DESCRIPTOR descriptor = nullptr;
	if (GetSecurityInfo(pipe, SE_KERNEL_OBJECT, OWNER_SECURITY_INFORMATION, &owner, nullptr, nullptr, nullptr, &descriptor) != ERROR_SUCCESS)
		return false;
	LPWSTR text = nullptr;
	bool mine = owner && ConvertSidToStringSidW(owner, &text) && _wcsicmp(text, CurrentUserSid().c_str()) == 0;
	if (text)
		LocalFree(text);
	LocalFree(descriptor);
	return mine;
}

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
	return DefaultPipeName();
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
	if (!OwnedByThisUser(pipe))
	{
		CloseHandle(pipe);
		error = "the broker's connection is held by a program of another Windows user, so it wasn't used. Ask the owner.";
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
