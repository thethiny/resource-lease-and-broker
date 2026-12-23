#include "Sampler.h"
#include "WinSystem.h"
#include <windows.h>
#include <winternl.h>
#include <dxgi1_4.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <cwctype>
#include <string>
#include <vector>

#pragma comment(lib, "pdh.lib")
#pragma comment(lib, "dxgi.lib")

namespace
{
	// SystemProcessInformation layout (x64), fuller than the one in winternl.h
	struct ThreadInfo
	{
		LARGE_INTEGER	KernelTime;
		LARGE_INTEGER	UserTime;
		LARGE_INTEGER	CreateTime;
		ULONG			WaitTime;
		PVOID			StartAddress;
		CLIENT_ID		ClientId;
		LONG			Priority;
		LONG			BasePriority;
		ULONG			ContextSwitches;
		ULONG			ThreadState;	// 5 = waiting
		ULONG			WaitReason;		// 5 = suspended
	};

	struct ProcessInfo
	{
		ULONG			NextEntryOffset;
		ULONG			NumberOfThreads;
		LARGE_INTEGER	WorkingSetPrivateSize;
		ULONG			HardFaultCount;
		ULONG			NumberOfThreadsHighWatermark;
		ULONGLONG		CycleTime;
		LARGE_INTEGER	CreateTime;
		LARGE_INTEGER	UserTime;
		LARGE_INTEGER	KernelTime;
		UNICODE_STRING	ImageName;
		LONG			BasePriority;
		HANDLE			UniqueProcessId;
		HANDLE			InheritedFromUniqueProcessId;
		ULONG			HandleCount;
		ULONG			SessionId;
		ULONG_PTR		UniqueProcessKey;
		SIZE_T			PeakVirtualSize;
		SIZE_T			VirtualSize;
		ULONG			PageFaultCount;
		SIZE_T			PeakWorkingSetSize;
		SIZE_T			WorkingSetSize;
		SIZE_T			QuotaPeakPagedPoolUsage;
		SIZE_T			QuotaPagedPoolUsage;
		SIZE_T			QuotaPeakNonPagedPoolUsage;
		SIZE_T			QuotaNonPagedPoolUsage;
		SIZE_T			PagefileUsage;
		SIZE_T			PeakPagefileUsage;
		SIZE_T			PrivatePageCount;
		LARGE_INTEGER	ReadOperationCount;
		LARGE_INTEGER	WriteOperationCount;
		LARGE_INTEGER	OtherOperationCount;
		LARGE_INTEGER	ReadTransferCount;
		LARGE_INTEGER	WriteTransferCount;
		LARGE_INTEGER	OtherTransferCount;
		ThreadInfo		Threads[1];
	};

	constexpr ULONG kSystemProcessInformation = 5;
	constexpr ULONG kWaiting = 5;
	constexpr ULONG kSuspended = 5;

	uint64_t FileTimeTicks(const FILETIME& time)
	{
		return ((uint64_t)time.dwHighDateTime << 32) | time.dwLowDateTime;
	}

	uint64_t NowTicks()
	{
		FILETIME now;
		GetSystemTimeAsFileTime(&now);
		return FileTimeTicks(now);
	}

	// "pid_1234_luid_..." -> 1234
	uint32_t PidOfInstance(const wchar_t* name)
	{
		if (wcsncmp(name, L"pid_", 4) != 0)
			return 0;
		return (uint32_t)wcstoul(name + 4, nullptr, 10);
	}
}

// GPU performance counters. The adapter's memory is cheap and read every sample; per-process memory and engine
// use are read only when the caller asks for detail (a GPU lease, or the dialog's process list).
struct Sampler::Gpu
{
	PDH_HQUERY		baseQuery = nullptr;
	PDH_HCOUNTER	adapterMemory = nullptr;
	PDH_HQUERY		detailQuery = nullptr;
	PDH_HCOUNTER	processMemory = nullptr;
	PDH_HCOUNTER	engine = nullptr;
	std::wstring	luid;			// main adapter, "luid_0x00000000_0x0000d1b5"
	int64_t			vramTotal = 0;

	Gpu()
	{
		IDXGIFactory1* factory = nullptr;
		if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&factory)))
		{
			IDXGIAdapter1* adapter = nullptr;
			for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; i++)
			{
				DXGI_ADAPTER_DESC1 desc;
				if (SUCCEEDED(adapter->GetDesc1(&desc)) && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && (int64_t)desc.DedicatedVideoMemory > vramTotal)
				{
					vramTotal = (int64_t)desc.DedicatedVideoMemory;
					wchar_t name[64];
					swprintf(name, 64, L"luid_0x%08x_0x%08x", desc.AdapterLuid.HighPart, desc.AdapterLuid.LowPart);
					luid = name;
				}
				adapter->Release();
			}
			factory->Release();
		}
		if (PdhOpenQueryW(nullptr, 0, &baseQuery) == ERROR_SUCCESS)
			PdhAddEnglishCounterW(baseQuery, L"\\GPU Adapter Memory(*)\\Dedicated Usage", 0, &adapterMemory);
		if (PdhOpenQueryW(nullptr, 0, &detailQuery) == ERROR_SUCCESS)
		{
			PdhAddEnglishCounterW(detailQuery, L"\\GPU Process Memory(*)\\Dedicated Usage", 0, &processMemory);
			PdhAddEnglishCounterW(detailQuery, L"\\GPU Engine(*)\\Utilization Percentage", 0, &engine);
		}
	}

	~Gpu()
	{
		if (baseQuery)
			PdhCloseQuery(baseQuery);
		if (detailQuery)
			PdhCloseQuery(detailQuery);
	}

	bool OnMainAdapter(const wchar_t* instance) const
	{
		if (luid.empty())
			return true;
		std::wstring name = instance;
		for (wchar_t& c : name)
			c = (wchar_t)towlower(c);
		return name.find(luid) != std::wstring::npos;
	}

	template <typename Visit>
	void ReadArray(PDH_HCOUNTER counter, DWORD format, Visit visit)
	{
		if (!counter)
			return;
		DWORD bytes = 0, count = 0;
		if (PdhGetFormattedCounterArrayW(counter, format, &bytes, &count, nullptr) != PDH_MORE_DATA || bytes == 0)
			return;
		std::vector<unsigned char> data(bytes);
		auto* items = (PDH_FMT_COUNTERVALUE_ITEM_W*)data.data();
		if (PdhGetFormattedCounterArrayW(counter, format, &bytes, &count, items) != ERROR_SUCCESS)
			return;
		for (DWORD i = 0; i < count; i++)
			if (items[i].FmtValue.CStatus == PDH_CSTATUS_VALID_DATA || items[i].FmtValue.CStatus == PDH_CSTATUS_NEW_DATA)
				visit(items[i]);
	}
};

Sampler::Sampler() : gpu(std::make_unique<Gpu>())
{
}

Sampler::~Sampler() = default;

void Sampler::ReadGpu(MachineSample& sample, bool detail)
{
	sample.vramTotal = gpu->vramTotal;
	sample.gpuMeasurable = gpu->detailQuery && gpu->engine;
	if (gpu->baseQuery && PdhCollectQueryData(gpu->baseQuery) == ERROR_SUCCESS)
	{
		gpu->ReadArray(gpu->adapterMemory, PDH_FMT_LARGE, [&](const PDH_FMT_COUNTERVALUE_ITEM_W& item)
		{
			if (gpu->OnMainAdapter(item.szName))
				sample.vramUsed += item.FmtValue.largeValue;
		});
	}
	if (!detail || !gpu->detailQuery || PdhCollectQueryData(gpu->detailQuery) != ERROR_SUCCESS)
	{
		detailPrimed = false;
		return;
	}
	if (!detailPrimed)
	{
		detailPrimed = true;
		return;
	}
	sample.gpuDetail = true;

	std::map<uint32_t, int64_t> vram;
	gpu->ReadArray(gpu->processMemory, PDH_FMT_LARGE, [&](const PDH_FMT_COUNTERVALUE_ITEM_W& item)
	{
		if (gpu->OnMainAdapter(item.szName))
			vram[PidOfInstance(item.szName)] += item.FmtValue.largeValue;
	});

	// GPU % like Task Manager: per engine, the sum over processes; the busiest engine is the GPU's use.
	std::map<std::wstring, double> engines;
	std::map<uint32_t, double> perProcess;
	gpu->ReadArray(gpu->engine, PDH_FMT_DOUBLE, [&](const PDH_FMT_COUNTERVALUE_ITEM_W& item)
	{
		if (!gpu->OnMainAdapter(item.szName))
			return;
		std::wstring name = item.szName;
		size_t engineAt = name.find(L"_eng_");
		std::wstring engineName = engineAt == std::wstring::npos ? name : name.substr(engineAt);
		engines[engineName] += item.FmtValue.doubleValue;
		uint32_t pid = PidOfInstance(item.szName);
		perProcess[pid] = std::max(perProcess[pid], item.FmtValue.doubleValue);
	});
	for (const auto& entry : engines)
		sample.gpuUsed = std::max(sample.gpuUsed, std::min(100.0, entry.second));
	for (ProcessSample& process : sample.processes)
	{
		auto memory = vram.find(process.key.pid);
		if (memory != vram.end())
			process.vram = memory->second;
		auto use = perProcess.find(process.key.pid);
		if (use != perProcess.end())
			process.gpu = std::min(100.0, use->second);
	}
}

MachineSample Sampler::Take(bool gpuDetail)
{
	using QueryFn = NTSTATUS(NTAPI*)(ULONG, PVOID, ULONG, PULONG);
	static QueryFn query = (QueryFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation");

	MachineSample sample;
	sample.at = (int64_t)time(nullptr);

	MEMORYSTATUSEX memory{ sizeof(memory) };
	if (GlobalMemoryStatusEx(&memory))
	{
		sample.ramTotal = (int64_t)memory.ullTotalPhys;
		sample.ramAvailable = (int64_t)memory.ullAvailPhys;
	}

	sample.cpuCores = (double)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
	FILETIME idle, kernel, user;
	if (GetSystemTimes(&idle, &kernel, &user))
	{
		uint64_t idleTicks = FileTimeTicks(idle);
		uint64_t busyTicks = FileTimeTicks(kernel) + FileTimeTicks(user);	// kernel includes idle
		if (previousBusy && busyTicks > previousBusy)
		{
			double total = (double)(busyTicks - previousBusy);
			double idleDelta = (double)(idleTicks - previousIdle);
			sample.cpuUsed = std::max(0.0, (total - idleDelta) / total * sample.cpuCores);
		}
		previousIdle = idleTicks;
		previousBusy = busyTicks;
	}

	uint64_t wall = NowTicks();
	double wallDelta = previousWall ? (double)(wall - previousWall) : 0;
	previousWall = wall;

	if (query)
	{
		ULONG needed = 0;
		if (buffer.empty())
			buffer.resize(1 << 20);
		NTSTATUS status;
		while ((status = query(kSystemProcessInformation, buffer.data(), (ULONG)buffer.size(), &needed)) == (NTSTATUS)0xC0000004)	// STATUS_INFO_LENGTH_MISMATCH
			buffer.resize(std::max<size_t>(needed + (64 << 10), buffer.size() * 2));
		if (status >= 0)
		{
			std::map<uint64_t, uint64_t> cpuNow;
			size_t offset = 0;
			for (;;)
			{
				const ProcessInfo* info = (const ProcessInfo*)(buffer.data() + offset);
				uint32_t pid = (uint32_t)(uintptr_t)info->UniqueProcessId;
				if (pid != 0)
				{
					ProcessSample process;
					process.key			= { pid, (uint64_t)info->CreateTime.QuadPart };
					process.parentPid	= (uint32_t)(uintptr_t)info->InheritedFromUniqueProcessId;
					std::wstring name(info->ImageName.Buffer ? info->ImageName.Buffer : L"", info->ImageName.Length / sizeof(wchar_t));
					for (wchar_t& c : name)
						c = (wchar_t)towlower(c);
					process.exe			= Utf8(name);
					process.ram			= info->WorkingSetPrivateSize.QuadPart;	// what Task Manager calls memory
					process.io			= (uint64_t)(info->ReadTransferCount.QuadPart + info->WriteTransferCount.QuadPart);

					uint64_t cpuTicks = (uint64_t)(info->KernelTime.QuadPart + info->UserTime.QuadPart);
					uint64_t cpuKey = ((uint64_t)pid << 32) ^ process.key.startTime;
					cpuNow[cpuKey] = cpuTicks;
					auto before = previousCpu.find(cpuKey);
					if (before != previousCpu.end() && wallDelta > 0 && cpuTicks >= before->second)
						process.cpu = (double)(cpuTicks - before->second) / wallDelta;

					ULONG suspended = 0;
					for (ULONG t = 0; t < info->NumberOfThreads; t++)
						if (info->Threads[t].ThreadState == kWaiting && info->Threads[t].WaitReason == kSuspended)
							suspended++;
					process.suspended = info->NumberOfThreads > 0 && suspended == info->NumberOfThreads;
					sample.processes.push_back(std::move(process));
				}
				if (!info->NextEntryOffset)
					break;
				offset += info->NextEntryOffset;
			}
			previousCpu.swap(cpuNow);
		}
	}

	ReadGpu(sample, gpuDetail);
	return sample;
}
