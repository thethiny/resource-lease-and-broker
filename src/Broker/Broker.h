#pragma once
#include "../Core/LeaseBook.h"
#include "../Platform/WinSystem.h"
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

// Runs the broker: owns the LeaseBook, the one lock around it, the sampler thread, the state and settings files.
// Every request, sample and owner action goes through here, one at a time under that lock.
class Broker
{
public:
	struct Options
	{
		std::wstring	pipeName;
		std::wstring	statePath;
		std::wstring	configPath;
		bool			test = false;		// owner commands over the pipe, for the integration tests
	};

	explicit Broker(Options options);
	~Broker();

	void	Start();				// load files, first sample, sampler thread
	void	Serve(HANDLE pipe);		// one connection, on its own thread
	void	Stop();

	// Owner (the dialog)
	BookView	View();
	Reply		OwnerRelease(int64_t leaseId);
	Reply		OwnerGrant(int64_t ticket);
	void		OwnerDropTicket(int64_t ticket);
	Reply		OwnerSuspend(int64_t leaseId, bool suspend);
	Reply		OwnerEndWork(int64_t leaseId);
	void		OwnerSetGame(bool on);
	void		OwnerDismiss(int64_t noticeId);
	void		OwnerSetConfig(const Config& config);
	void		SetDialogVisible(bool visible) { dialogVisible = visible; Wake(); }

	const Options&	GetOptions() const { return options; }

private:
	void		SampleLoop();
	void		Wake();
	void		AfterChange();		// under the lock: save what changed, print new log lines, wake waiters
	void		SaveState();
	void		SaveConfig();
	void		SaveLoop();
	std::string	SelfReport();

	Options						options;
	std::mutex					lock;
	std::condition_variable		changed;		// waiters and the sampler wait on this
	WinSystem					system;
	LeaseBook					book;
	std::thread					sampler;
	std::atomic<bool>			stopping{ false };
	std::atomic<bool>			wakeSampler{ false };
	std::atomic<bool>			dialogVisible{ false };
	// Files are written by their own thread: a write-through save can take seconds and must not hold the lock.
	std::thread					saver;
	std::mutex					saveLock;
	std::condition_variable		saveWake;
	std::string					pendingState, pendingConfig;	// newest text not yet written, empty when none
	uint64_t					savedRevision = 0;
	uint64_t					savedConfig = 0;
	size_t						printedLog = 0;
	std::string					lastPrinted;
};
