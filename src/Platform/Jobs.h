#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>

// One named job object per lease used with AgentLease run. Every process started inside stays in it, detached ones
// included. The jobs are named so a restarted broker can open them again; they don't kill their processes on close.
// Windows posts to a completion port when a job's last process ends, and onEmpty is called from that thread.
class Jobs
{
public:
	Jobs(std::wstring prefix, std::function<void()> onEmpty);
	~Jobs();

	std::string				Attach(int64_t leaseId, uint32_t pid);	// empty on success
	bool					Reopen(int64_t leaseId);
	void					Close(int64_t leaseId);
	bool					Terminate(int64_t leaseId);
	std::map<int64_t, std::vector<uint32_t>>	Members();			// lease -> process IDs

private:
	HANDLE					Open(int64_t leaseId, bool create);
	std::wstring			NameOf(int64_t leaseId) const;
	void					Listen();

	std::wstring				prefix;
	std::function<void()>		onEmpty;
	std::mutex					lock;
	std::map<int64_t, HANDLE>	jobs;
	HANDLE						port = nullptr;
	std::thread					listener;
};
