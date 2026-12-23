#include "Jobs.h"

Jobs::Jobs(std::wstring prefix, std::function<void()> onEmpty) : prefix(std::move(prefix)), onEmpty(std::move(onEmpty))
{
	port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
	if (port)
		listener = std::thread(&Jobs::Listen, this);
}

Jobs::~Jobs()
{
	if (port)
	{
		PostQueuedCompletionStatus(port, 0, 0, nullptr);	// key 0: stop
		if (listener.joinable())
			listener.join();
		CloseHandle(port);
	}
	for (auto& entry : jobs)
		CloseHandle(entry.second);
}

void Jobs::Listen()
{
	for (;;)
	{
		DWORD message = 0;
		ULONG_PTR key = 0;
		LPOVERLAPPED data = nullptr;
		if (!GetQueuedCompletionStatus(port, &message, &key, &data, INFINITE))
			continue;
		if (key == 0)
			return;
		if (message == JOB_OBJECT_MSG_ACTIVE_PROCESS_ZERO && onEmpty)
			onEmpty();
	}
}

std::wstring Jobs::NameOf(int64_t leaseId) const
{
	return L"Local\\" + prefix + L".Lease." + std::to_wstring(leaseId);
}

HANDLE Jobs::Open(int64_t leaseId, bool create)
{
	auto it = jobs.find(leaseId);
	if (it != jobs.end())
		return it->second;
	std::wstring name = NameOf(leaseId);
	HANDLE job = OpenJobObjectW(JOB_OBJECT_ALL_ACCESS, FALSE, name.c_str());
	if (!job && create)
		job = CreateJobObjectW(nullptr, name.c_str());
	if (!job)
		return nullptr;
	if (port)
	{
		JOBOBJECT_ASSOCIATE_COMPLETION_PORT association{ (PVOID)(ULONG_PTR)leaseId, port };
		SetInformationJobObject(job, JobObjectAssociateCompletionPortInformation, &association, sizeof(association));
	}
	jobs[leaseId] = job;
	return job;
}

std::string Jobs::Attach(int64_t leaseId, uint32_t pid)
{
	std::lock_guard<std::mutex> guard(lock);
	HANDLE job = Open(leaseId, true);
	if (!job)
		return "can't create its job (error " + std::to_string(GetLastError()) + ")";
	HANDLE process = OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE | PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (!process)
		return "can't open process " + std::to_string(pid) + " (error " + std::to_string(GetLastError()) + ")";
	BOOL ok = AssignProcessToJobObject(job, process);
	DWORD code = GetLastError();
	// A job's name lasts only while someone holds a handle to it. The work holds one too, so a restarted broker can
	// open the job by name again while the work runs.
	HANDLE copy = nullptr;
	if (ok)
		DuplicateHandle(GetCurrentProcess(), job, process, &copy, 0, FALSE, DUPLICATE_SAME_ACCESS);
	CloseHandle(process);
	return ok ? "" : "can't put process " + std::to_string(pid) + " in its job (error " + std::to_string(code) + ")";
}

bool Jobs::Reopen(int64_t leaseId)
{
	std::lock_guard<std::mutex> guard(lock);
	return Open(leaseId, false) != nullptr;
}

void Jobs::Close(int64_t leaseId)
{
	std::lock_guard<std::mutex> guard(lock);
	auto it = jobs.find(leaseId);
	if (it == jobs.end())
		return;
	CloseHandle(it->second);
	jobs.erase(it);
}

bool Jobs::Terminate(int64_t leaseId)
{
	std::lock_guard<std::mutex> guard(lock);
	auto it = jobs.find(leaseId);
	return it != jobs.end() && TerminateJobObject(it->second, 1);
}

std::map<int64_t, std::vector<uint32_t>> Jobs::Members()
{
	std::lock_guard<std::mutex> guard(lock);
	std::map<int64_t, std::vector<uint32_t>> members;
	std::vector<unsigned char> buffer(sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) + 1024 * sizeof(ULONG_PTR));
	for (const auto& entry : jobs)
	{
		auto* list = (JOBOBJECT_BASIC_PROCESS_ID_LIST*)buffer.data();
		if (!QueryInformationJobObject(entry.second, JobObjectBasicProcessIdList, list, (DWORD)buffer.size(), nullptr))
			continue;
		std::vector<uint32_t>& pids = members[entry.first];
		for (DWORD i = 0; i < list->NumberOfProcessIdsInList; i++)
			pids.push_back((uint32_t)list->ProcessIdList[i]);
	}
	return members;
}
