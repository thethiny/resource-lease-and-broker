#include "Updater.h"
#include "Setup.h"
#include "../Platform/WinSystem.h"
#include "../Core/Json.h"
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <cctype>
#include <ctime>
#include <fstream>
#include <sstream>
#include <vector>

#ifndef BROKER_VERSION
#define BROKER_VERSION "0.0.0"
#endif

namespace
{
	const wchar_t* const kLatestRelease = L"https://api.github.com/repos/thethiny/resource-lease-and-broker/releases/latest";
	const wchar_t* const kUpdateFolderPrefix = L"AgentResourceBroker-update-";
	constexpr size_t kMaxDownload = 64u << 20;	// far above both programs: a bigger reply isn't ours

	std::wstring Environment(const wchar_t* name)
	{
		DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
		if (size == 0)
			return L"";
		std::wstring value(size, L'\0');
		DWORD length = GetEnvironmentVariableW(name, value.data(), size);
		value.resize(length < size ? length : 0);
		return value;
	}

	// GET url into body. GitHub's download links redirect to its file host; WinHTTP follows https redirects itself.
	bool Get(const std::wstring& url, std::string& body, std::string& error)
	{
		body.clear();
		// Plain http only for the tests' own server on this PC.
		bool testUrl = IsSetupTest() && !Environment(L"AGENT_BROKER_UPDATE_URL").empty();
		URL_COMPONENTS parts{ sizeof(parts) };
		wchar_t host[256] = {}, path[2048] = {};
		parts.lpszHostName = host;
		parts.dwHostNameLength = ARRAYSIZE(host);
		parts.lpszUrlPath = path;
		parts.dwUrlPathLength = ARRAYSIZE(path);
		if (!WinHttpCrackUrl(url.c_str(), 0, 0, &parts)
			|| (parts.nScheme != INTERNET_SCHEME_HTTPS && !(testUrl && (_wcsicmp(host, L"127.0.0.1") == 0 || _wcsicmp(host, L"localhost") == 0))))
		{
			error = "bad address";
			return false;
		}
		std::wstring agent = L"AgentResourceBroker/" + Wide(BROKER_VERSION);
		HINTERNET session = WinHttpOpen(agent.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
		HINTERNET connection = session ? WinHttpConnect(session, host, parts.nPort, 0) : nullptr;
		HINTERNET request = connection ? WinHttpOpenRequest(connection, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
			parts.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0) : nullptr;
		bool ok = false;
		if (request)
		{
			WinHttpSetTimeouts(request, 10000, 10000, 30000, 30000);
			const wchar_t* headers = L"Accept: application/vnd.github+json\r\n";
			DWORD status = 0, size = sizeof(status);
			if (WinHttpSendRequest(request, headers, (DWORD)-1, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(request, nullptr)
				&& WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX))
			{
				if (status != 200)
					error = "the server answered " + std::to_string(status);
				else
				{
					ok = true;
					for (;;)
					{
						DWORD available = 0, read = 0;
						if (!WinHttpQueryDataAvailable(request, &available))
						{
							ok = false;
							break;
						}
						if (available == 0)
							break;
						if (body.size() + available > kMaxDownload)
						{
							ok = false;
							error = "the download is too big";
							break;
						}
						size_t at = body.size();
						body.resize(at + available);
						if (!WinHttpReadData(request, body.data() + at, available, &read))
						{
							ok = false;
							break;
						}
						body.resize(at + read);
					}
					if (!ok && error.empty())
						error = "the download broke off";
				}
			}
			else
				error = "no connection";
		}
		else
			error = "no connection";
		if (request)
			WinHttpCloseHandle(request);
		if (connection)
			WinHttpCloseHandle(connection);
		if (session)
			WinHttpCloseHandle(session);
		return ok;
	}

	std::string Sha256(const std::string& data)
	{
		BCRYPT_ALG_HANDLE algorithm = nullptr;
		unsigned char digest[32] = {};
		std::string hex;
		if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0)
		{
			if (BCryptHash(algorithm, nullptr, 0, (PUCHAR)data.data(), (ULONG)data.size(), digest, sizeof(digest)) == 0)
			{
				static const char kDigits[] = "0123456789abcdef";
				for (unsigned char byte : digest)
				{
					hex += kDigits[byte >> 4];
					hex += kDigits[byte & 15];
				}
			}
			BCryptCloseAlgorithmProvider(algorithm, 0);
		}
		return hex;
	}

	bool SaveFile(const std::wstring& path, const std::string& data)
	{
		HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE)
			return false;
		DWORD written = 0;
		bool ok = ::WriteFile(file, data.data(), (DWORD)data.size(), &written, nullptr) && written == data.size();
		return CloseHandle(file) && ok;
	}

	void RemoveFolder(const std::wstring& folder)
	{
		WIN32_FIND_DATAW found;
		HANDLE search = FindFirstFileW((folder + L"\\*").c_str(), &found);
		if (search != INVALID_HANDLE_VALUE)
		{
			do
				if (!(found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
					DeleteFileW((folder + L"\\" + found.cFileName).c_str());
			while (FindNextFileW(search, &found));
			FindClose(search);
		}
		RemoveDirectoryW(folder.c_str());
	}

	std::wstring PrefsPath()
	{
		std::wstring settings = SettingsFolder();
		return settings.empty() ? L"" : settings + L"\\update.json";
	}
}

const char* Updater::CurrentVersion()
{
	return BROKER_VERSION;
}

std::optional<Release> Updater::Check(std::string& error)
{
	error.clear();
	std::wstring url = IsSetupTest() ? Environment(L"AGENT_BROKER_UPDATE_URL") : L"";	// the tests' address, only in the tests
	std::string body;
	if (!Get(url.empty() ? kLatestRelease : url, body, error))
		return std::nullopt;
	auto json = Json::Parse(body);
	if (!json || !(*json)["tag_name"].IsString())
	{
		error = "an unexpected answer";
		return std::nullopt;
	}
	Release release;
	auto number = ParseVersion((*json)["tag_name"].AsString());
	if (!number)
	{
		error = "a release without a version";
		return std::nullopt;
	}
	release.version = std::to_string((*number)[0]) + "." + std::to_string((*number)[1]) + "." + std::to_string((*number)[2]);
	if ((*json)["html_url"].IsString())
		release.page = (*json)["html_url"].AsString();
	for (const Json& asset : (*json)["assets"].Items())
	{
		const std::string& name = asset["name"].AsString();
		const std::string& link = asset["browser_download_url"].AsString();
		if (name == "AgentResourceBroker.exe")
			release.brokerUrl = link;
		else if (name == "AgentLease.exe")
			release.leaseUrl = link;
		else if (name == "SHA256SUMS.txt")
			release.sumsUrl = link;
	}
	std::lock_guard<std::mutex> guard(lock);
	found = release;
	UpdatePrefs prefs = LoadPrefs();
	prefs.Checked((int64_t)time(nullptr));
	SavePrefs(prefs);
	return release;
}

std::optional<Release> Updater::Available()
{
	std::lock_guard<std::mutex> guard(lock);
	if (found && IsNewerVersion(found->version, CurrentVersion()))
		return found;
	return std::nullopt;
}

// update.json is read by the hourly timer and changed by the owner's answers and by checks: under lock, and written
// whole (a temp file moved over it), so a read never sees it half-written.

bool Updater::Due()
{
	std::lock_guard<std::mutex> guard(lock);
	return !IsDevVersion(CurrentVersion()) && LoadPrefs().Due((int64_t)time(nullptr));
}

void Updater::RemindIn(int64_t seconds)
{
	std::lock_guard<std::mutex> guard(lock);
	UpdatePrefs prefs = LoadPrefs();
	prefs.RemindIn((int64_t)time(nullptr), seconds);
	SavePrefs(prefs);
}

void Updater::Never()
{
	std::lock_guard<std::mutex> guard(lock);
	UpdatePrefs prefs = LoadPrefs();
	prefs.Never();
	SavePrefs(prefs);
}

UpdatePrefs Updater::LoadPrefs()
{
	std::ifstream in(PrefsPath(), std::ios::binary);
	std::stringstream text;
	text << in.rdbuf();
	auto json = Json::Parse(text.str());
	return json ? UpdatePrefs::Load(*json) : UpdatePrefs{};
}

void Updater::SavePrefs(const UpdatePrefs& prefs)
{
	std::wstring path = PrefsPath();
	if (!path.empty() && SaveFile(path + L".new", prefs.Save().Dump()))
		MoveFileExW((path + L".new").c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

std::wstring Updater::Apply(const Release& release, bool startWithWindows)
{
	if (release.brokerUrl.empty() || release.leaseUrl.empty() || release.sumsUrl.empty())
		return L"This release can't be installed from here. Download it from its page instead.";
	std::wstring temp = WorkFolder();
	if (temp.empty())
		return L"Windows didn't say where temporary files go, so the update couldn't be downloaded.";
	// release.version is digits and dots only (ParseVersion), so it's safe in a folder name.
	std::wstring folder = temp + L"\\" + kUpdateFolderPrefix + Wide(release.version) + L"-" + std::to_wstring(GetCurrentProcessId())
		+ L"-" + std::to_wstring(GetTickCount64());
	RemoveFolder(folder);
	if (!CreateDirectoryW(folder.c_str(), nullptr))
		return L"Couldn't create a folder for the download.";

	std::string error, sums;
	if (!Get(Wide(release.sumsUrl), sums, error))
	{
		RemoveFolder(folder);
		return L"The update couldn't be downloaded (" + Wide(error) + L"). Try again later.";
	}
	struct File { std::string name, url; } files[] = { { "AgentResourceBroker.exe", release.brokerUrl }, { "AgentLease.exe", release.leaseUrl } };
	for (const File& file : files)
	{
		std::string data, expected = Sha256SumFor(sums, file.name);
		if (!Get(Wide(file.url), data, error))
		{
			RemoveFolder(folder);
			return L"The update couldn't be downloaded (" + Wide(error) + L"). Try again later.";
		}
		if (expected.empty() || Sha256(data) != expected)
		{
			RemoveFolder(folder);
			return L"The downloaded update didn't match its release, so it wasn't installed. Try again later.";
		}
		if (!SaveFile(folder + L"\\" + Wide(file.name), data))
		{
			RemoveFolder(folder);
			return L"Couldn't save the downloaded update.";
		}
	}

	// The new broker installs itself; --update shows its result to the owner (there's no console to print to).
	std::wstring installer = folder + L"\\AgentResourceBroker.exe";
	std::wstring command = L"\"" + installer + L"\" --install --update" + (startWithWindows ? L" --startup" : L"");
	STARTUPINFOW startup{ sizeof(startup) };
	PROCESS_INFORMATION process{};
	if (!CreateProcessW(installer.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, folder.c_str(), &startup, &process))
	{
		RemoveFolder(folder);
		return L"The update was downloaded but couldn't be started.";
	}
	CloseHandle(process.hThread);
	CloseHandle(process.hProcess);
	return L"";
}

void Updater::CleanUp()
{
	std::wstring temp = WorkFolder();
	if (temp.empty())
		return;
	// Downloads of earlier updates, and uninstall helpers of earlier uninstalls (one still running stays). Only ones
	// over an hour old: an update another copy is downloading right now (--update-now) must not lose its folder.
	FILETIME now{};
	GetSystemTimeAsFileTime(&now);
	ULARGE_INTEGER hourAgo{ { now.dwLowDateTime, now.dwHighDateTime } };
	hourAgo.QuadPart -= 3600ull * 10000000ull;	// FILETIME counts 100 ns
	for (const wchar_t* prefix : { kUpdateFolderPrefix, kUninstallFolderPrefix })
	{
		if (prefix == kUninstallFolderPrefix && UninstallPending())
			continue;	// the next sign-in runs a helper from one of these
		WIN32_FIND_DATAW found;
		HANDLE search = FindFirstFileW((temp + L"\\" + prefix + L"*").c_str(), &found);
		if (search == INVALID_HANDLE_VALUE)
			continue;
		do
		{
			ULARGE_INTEGER made{ { found.ftCreationTime.dwLowDateTime, found.ftCreationTime.dwHighDateTime } };
			if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && made.QuadPart < hourAgo.QuadPart)
				RemoveFolder(temp + L"\\" + found.cFileName);
		}
		while (FindNextFileW(search, &found));
		FindClose(search);
	}
}
