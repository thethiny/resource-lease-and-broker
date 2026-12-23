#pragma once
#include "../Core/Machine.h"
#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>

// Docker Engine API over its named pipe, only while a lease names a stack (--compose). Docker's event stream says
// when a stack's containers start or stop, so the containers are listed again only then (told, not polling).
// Container memory is asked for only when more than one stack lease runs (WSL's growth can't be split then).
class Docker
{
public:
	explicit Docker(std::function<void()> onChange);
	~Docker();

	void								Watch(const std::set<std::string>& projects);
	std::map<std::string, ComposeSample>	Read();
	bool								Pause(const std::string& project, bool pause);

private:
	struct Stack
	{
		std::vector<std::string>	running;	// container IDs
		bool						dirty = true;
		bool						listed = false;	// Docker answered the last listing
		uint64_t					marks = 0;	// times an event marked it dirty, so Read can tell one came in meanwhile
	};

	bool		Call(const std::string& method, const std::string& path, std::string& body, int& status);
	void		Listen();
	void		StopListening();
	void		List(const std::string& project, Stack& stack);
	int64_t		MemoryOf(const std::string& id);

	std::function<void()>			onChange;
	std::mutex						lock;
	std::map<std::string, Stack>	stacks;
	std::thread						listener;
	HANDLE							stopEvent = nullptr;
	std::atomic<bool>				listening{ false };
	std::atomic<bool>				streaming{ false };	// Docker's event stream is connected: its lists are current
};
