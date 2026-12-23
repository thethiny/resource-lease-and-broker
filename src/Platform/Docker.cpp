#include "Docker.h"
#include "../Core/Json.h"
#include <cstdio>

static const wchar_t* const kDockerPipe = L"\\\\.\\pipe\\docker_engine";
static const char* const kProjectLabel = "com.docker.compose.project";

static std::string UrlEncode(const std::string& text)
{
	std::string out;
	for (unsigned char c : text)
	{
		if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
			out += (char)c;
		else
		{
			char buffer[4];
			snprintf(buffer, sizeof(buffer), "%%%02X", c);
			out += buffer;
		}
	}
	return out;
}

namespace
{
	// One HTTP/1.1 exchange over the engine pipe, read with overlapped I/O so a stop event can cut a stream short.
	class Connection
	{
	public:
		Connection()
		{
			pipe = CreateFileW(kDockerPipe, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
			event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
		}

		~Connection()
		{
			if (pipe != INVALID_HANDLE_VALUE)
				CloseHandle(pipe);
			if (event)
				CloseHandle(event);
		}

		bool Ok() const { return pipe != INVALID_HANDLE_VALUE && event; }

		bool Send(const std::string& data)
		{
			OVERLAPPED overlapped{};
			overlapped.hEvent = event;
			DWORD written = 0;
			if (!WriteFile(pipe, data.data(), (DWORD)data.size(), nullptr, &overlapped) && GetLastError() != ERROR_IO_PENDING)
				return false;
			return GetOverlappedResult(pipe, &overlapped, &written, TRUE) && written == data.size();
		}

		// Appends what arrives; false at the end of the stream, on error, or when stop is set.
		bool Receive(std::string& into, HANDLE stop)
		{
			char buffer[8192];
			OVERLAPPED overlapped{};
			overlapped.hEvent = event;
			ResetEvent(event);
			DWORD read = 0;
			if (!ReadFile(pipe, buffer, sizeof(buffer), nullptr, &overlapped) && GetLastError() != ERROR_IO_PENDING)
				return false;
			HANDLE waits[2] = { event, stop };
			DWORD which = WaitForMultipleObjects(stop ? 2 : 1, waits, FALSE, stop ? INFINITE : 10000);
			if (which != WAIT_OBJECT_0)
			{
				CancelIoEx(pipe, &overlapped);
				GetOverlappedResult(pipe, &overlapped, &read, TRUE);
				return false;
			}
			if (!GetOverlappedResult(pipe, &overlapped, &read, FALSE) || read == 0)
				return false;
			into.append(buffer, read);
			return true;
		}

	private:
		HANDLE pipe = INVALID_HANDLE_VALUE;
		HANDLE event = nullptr;
	};

	// Decodes "Transfer-Encoding: chunked" as data arrives.
	struct Chunked
	{
		std::string	raw;
		size_t		pending = 0;		// bytes left in the current chunk
		bool		needBreak = false;	// the CRLF after a chunk's data
		bool		done = false;

		void Feed(const std::string& data, std::string& out)
		{
			raw += data;
			for (;;)
			{
				if (pending)
				{
					size_t take = std::min(pending, raw.size());
					out.append(raw, 0, take);
					raw.erase(0, take);
					pending -= take;
					if (pending)
						return;
					needBreak = true;
				}
				if (needBreak)
				{
					if (raw.size() < 2)
						return;
					raw.erase(0, 2);
					needBreak = false;
				}
				size_t lineEnd = raw.find("\r\n");
				if (lineEnd == std::string::npos)
					return;
				size_t size = strtoul(raw.substr(0, lineEnd).c_str(), nullptr, 16);
				raw.erase(0, lineEnd + 2);
				if (size == 0)
				{
					done = true;
					return;
				}
				pending = size;
			}
		}
	};

	bool SplitHead(std::string& data, int& status, bool& chunked)
	{
		size_t end = data.find("\r\n\r\n");
		if (end == std::string::npos)
			return false;
		std::string head = data.substr(0, end);
		data.erase(0, end + 4);
		status = 0;
		sscanf_s(head.c_str(), "HTTP/%*d.%*d %d", &status);
		for (char& c : head)
			c = (char)tolower((unsigned char)c);
		chunked = head.find("transfer-encoding: chunked") != std::string::npos;
		return true;
	}
}

Docker::Docker(std::function<void()> onChange) : onChange(std::move(onChange))
{
	stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
}

Docker::~Docker()
{
	StopListening();
	if (stopEvent)
		CloseHandle(stopEvent);
}

bool Docker::Call(const std::string& method, const std::string& path, std::string& body, int& status)
{
	Connection connection;
	if (!connection.Ok())
		return false;
	if (!connection.Send(method + " " + path + " HTTP/1.1\r\nHost: docker\r\nConnection: close\r\nContent-Length: 0\r\n\r\n"))
		return false;
	std::string data;
	bool chunked = false, headDone = false;
	Chunked decoder;
	body.clear();
	while (connection.Receive(data, nullptr))
	{
		if (!headDone)
		{
			if (!SplitHead(data, status, chunked))
				continue;
			headDone = true;
		}
		if (chunked)
		{
			decoder.Feed(data, body);
			data.clear();
			if (decoder.done)
				break;
		}
	}
	if (!headDone)
		return false;
	if (!chunked)
		body += data;
	return true;
}

void Docker::List(const std::string& project, Stack& stack)
{
	std::string filters = std::string("{\"label\":[\"") + kProjectLabel + "=" + project + "\"]}";
	std::string body;
	int status = 0;
	// A failed call (Docker slow, restarting or gone) keeps the last list but marks it unanswered, and stays dirty to
	// ask again: an empty answer would end a running stack's lease at once; "unanswered" ends it only after a grace.
	if (!Call("GET", "/containers/json?filters=" + UrlEncode(filters), body, status) || status != 200)
	{
		stack.listed = false;
		return;
	}
	auto list = Json::Parse(body);
	if (!list)
	{
		stack.listed = false;
		return;
	}
	std::vector<std::string> running;
	// A paused container (the owner's Suspend button) is still the stack's work.
	for (const Json& container : list->Items())
		if (container["State"].AsString() == "running" || container["State"].AsString() == "paused")
			running.push_back(container["Id"].AsString());
	stack.running.swap(running);
	stack.dirty = false;
	stack.listed = true;
}

int64_t Docker::MemoryOf(const std::string& id)
{
	std::string body;
	int status = 0;
	if (!Call("GET", "/containers/" + id + "/stats?stream=false&one-shot=true", body, status) || status != 200)
		return 0;
	auto stats = Json::Parse(body);
	if (!stats)
		return 0;
	const Json& memory = (*stats)["memory_stats"];
	int64_t usage = memory["usage"].AsInt();
	int64_t inactive = memory["stats"]["inactive_file"].AsInt();	// page cache Docker's own stats leave out
	return std::max<int64_t>(0, usage - inactive);
}

void Docker::Watch(const std::set<std::string>& projects)
{
	{
		std::lock_guard<std::mutex> guard(lock);
		for (auto it = stacks.begin(); it != stacks.end();)
			it = projects.count(it->first) ? std::next(it) : stacks.erase(it);
		for (const std::string& project : projects)
			stacks.emplace(project, Stack{});
	}
	if (projects.empty())
		StopListening();
	else if (!listening)
	{
		StopListening();
		ResetEvent(stopEvent);
		listening = true;
		listener = std::thread(&Docker::Listen, this);
	}
}

void Docker::StopListening()
{
	if (listener.joinable())
	{
		SetEvent(stopEvent);
		listener.join();
	}
	listening = false;
}

void Docker::Listen()
{
	std::string filters = std::string("{\"type\":[\"container\"],\"label\":[\"") + kProjectLabel + "\"]}";
	while (WaitForSingleObject(stopEvent, 0) != WAIT_OBJECT_0)
	{
		Connection connection;
		if (!connection.Ok() || !connection.Send("GET /events?filters=" + UrlEncode(filters) + " HTTP/1.1\r\nHost: docker\r\n\r\n"))
		{
			// Docker isn't running: try again later, quietly.
			if (WaitForSingleObject(stopEvent, 30000) == WAIT_OBJECT_0)
				return;
			continue;
		}
		std::string data, lines;
		bool headDone = false, chunked = false;
		int status = 0;
		Chunked decoder;
		while (connection.Receive(data, stopEvent))
		{
			if (!headDone)
			{
				if (!SplitHead(data, status, chunked))
					continue;
				headDone = true;
				// (Re)connected: events missed while the stream was down aren't sent again, so read every stack afresh.
				{
					std::lock_guard<std::mutex> guard(lock);
					for (auto& entry : stacks)
					{
						entry.second.dirty = true;
						entry.second.marks++;
					}
				}
				streaming = true;	// after marking: a read in between must not trust a list from the outage
				if (onChange)
					onChange();
			}
			if (chunked)
				decoder.Feed(data, lines);
			else
				lines += data;
			data.clear();
			size_t end;
			while ((end = lines.find('\n')) != std::string::npos)
			{
				auto event = Json::Parse(lines.substr(0, end));
				lines.erase(0, end + 1);
				if (!event)
					continue;
				std::string project = (*event)["Actor"]["Attributes"][kProjectLabel].AsString();
				bool changed = false;
				{
					std::lock_guard<std::mutex> guard(lock);
					auto it = stacks.find(project);
					if (it != stacks.end())
					{
						it->second.dirty = true;
						it->second.marks++;
						changed = true;
					}
				}
				if (changed && onChange)
					onChange();
			}
		}
		// The stream dropped (Docker Desktop quit, often without sending the containers' ends): until it's back, nothing
		// Docker said can be trusted, and every stack is read again then.
		streaming = false;
		{
			std::lock_guard<std::mutex> guard(lock);
			for (auto& entry : stacks)
			{
				entry.second.dirty = true;
				entry.second.marks++;
			}
		}
		if (onChange)
			onChange();
		if (WaitForSingleObject(stopEvent, 5000) == WAIT_OBJECT_0)
			return;
	}
}

std::map<std::string, ComposeSample> Docker::Read()
{
	// Docker's HTTP calls run outside the lock: Watch and Pause take it while the broker holds its own lock, and a slow
	// Docker would otherwise hold up every request.
	std::map<std::string, Stack> copy;
	{
		std::lock_guard<std::mutex> guard(lock);
		copy = stacks;
	}
	std::map<std::string, ComposeSample> result;
	for (auto& entry : copy)
	{
		if (entry.second.dirty)
			List(entry.first, entry.second);
		ComposeSample& sample = result[entry.first];
		sample.running = (int)entry.second.running.size();
		sample.known = entry.second.listed && streaming;
		if (copy.size() > 1)
		{
			for (const std::string& id : entry.second.running)
				sample.ram += MemoryOf(id);
			sample.ramKnown = true;
		}
	}
	{
		std::lock_guard<std::mutex> guard(lock);
		for (auto& entry : copy)
		{
			auto it = stacks.find(entry.first);
			if (it == stacks.end())
				continue;	// no longer watched
			it->second.running = entry.second.running;
			it->second.listed = entry.second.listed;
			// An event that came in meanwhile keeps it dirty, so it is read once more.
			if (it->second.marks == entry.second.marks)
				it->second.dirty = entry.second.dirty;
		}
	}
	return result;
}

bool Docker::Pause(const std::string& project, bool pause)
{
	// Its own listing, outside the lock (called while the broker holds its lock).
	Stack stack;
	List(project, stack);
	if (!stack.listed)
		return false;	// Docker didn't answer: nothing was paused
	std::vector<std::string> ids = stack.running;
	bool ok = true;
	for (const std::string& id : ids)
	{
		std::string body;
		int status = 0;
		ok = Call("POST", "/containers/" + id + (pause ? "/pause" : "/unpause"), body, status) && status < 300 && ok;
	}
	return ok;
}
