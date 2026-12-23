#include "Dialog.h"
#include "Broker.h"
#include "../Core/Format.h"
#include "../Core/GameMode.h"
#include "../Core/Pattern.h"
#include "../Platform/WinSystem.h"
#include "../Resources.h"
#include "Setup.h"
#include "Updater.h"
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <dwmapi.h>
#include <psapi.h>
#include <wincodec.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

// Common Controls 6 is declared in App.manifest.

namespace
{
	// Control IDs
	enum : int
	{
		kTabs = 100, kGameButton, kGameLine, kMachineLine,
		kLeases = 200, kRelease, kSuspend, kResume, kEnd, kQueueLabel, kQueue, kLetThrough, kDrop,
		kNotices = 300, kDismiss, kDismissAll,
		kWatch = 400, kWatchName, kWatchPatterns, kWatchExceptions, kNeedFirst, kWatchAdd = kNeedFirst + kResourceCount,
		kWatchSave, kWatchRemove, kWatchPreview, kWatchHint,
		kProcesses = 500, kAddToWatch, kMarkExpected,
		kLimitFirst = 600, kFamilyLeases = 700, kFamilyBig, kExpected, kLimitsSave, kLimitsHint,
		kLog = 800,
		kLimitColumnLabel = 900, kLimitRowLabel = 950,
		kCloseLabel = 2000, kCloseTray, kCloseExit, kStartupLabel, kStartup, kInstallHere, kAboutLabel, kAboutText,
		kRepoLink, kCheckUpdates,
	};

	enum Page { kPageLeases, kPageNotices, kPageWatch, kPageProcesses, kPageLimits, kPageLog, kPageSettings, kPageCount };
	const wchar_t* const kPageNames[kPageCount] = { L"Leases", L"Notices", L"Watch list", L"Processes", L"Limits", L"Log", L"Settings" };
	const wchar_t* const kRepoUrl = L"https://github.com/thethiny/resource-lease-and-broker";

	constexpr UINT_PTR kRefreshTimer = 1;
	constexpr UINT_PTR kScreenshotTimer = 2;

	// Tray
	constexpr UINT kTrayMessage = WM_APP + 1;
	constexpr UINT kUpdateChecked = WM_APP + 2;	// wParam: the owner asked; lParam: GitHub was reached
	constexpr UINT kUpdateApplied = WM_APP + 3;	// lParam: new std::wstring, why the update failed
	constexpr UINT kUpdateCheckDue = WM_APP + 4;	// the daily check is due
	constexpr UINT kTrayId = 1;
	enum : int { kTrayOpen = 1000, kTrayAutostart, kTrayUpdate, kTrayCheckUpdate, kTrayUninstall, kTrayExit };

	Updater updater;
	constexpr int kLimitColumns = 5;	// medium from, big from, free after small / medium / big

	struct Ui
	{
		Broker*			broker = nullptr;
		HWND			window = nullptr;
		HWND			tabs = nullptr, gameLine = nullptr, machineLine = nullptr, gameButton = nullptr;
		HWND			panel = nullptr;	// the resource panel on the right, drawn by PanelProc
		HWND			pages[kPageCount] = {};
		HFONT			font = nullptr;
		HFONT			panelName = nullptr, panelValue = nullptr, panelSmall = nullptr, panelTitle = nullptr;
		int				dpi = 96;
		int				page = 0;

		HWND			leases = nullptr, queue = nullptr, notices = nullptr, watch = nullptr, preview = nullptr;
		HWND			processes = nullptr, log = nullptr;
		HWND			watchName = nullptr, watchPatterns = nullptr, watchExceptions = nullptr, needs[kResourceCount] = {};
		HWND			limits[kResourceCount][kLimitColumns] = {};
		HWND			familyLeases = nullptr, familyBig = nullptr, expected = nullptr;

		BookView		view;
		std::string		shownConfig;		// the settings the watch list and limits pages show
		bool			limitsEdited = false;
		bool			fillingWatch = false;
		std::wstring	screenshots;

		UINT			taskbarCreated = 0;	// Explorer restarted (or the DPI changed): the tray icon must be added again
		UINT			showMessage = 0;	// a second start of the broker asks this one to show its window
		UINT			exitMessage = 0;	// an install over this copy asks it to exit
		int				modal = 0;			// boxes open now (Ask, the update offer)
		bool			exiting = false;	// an install asked this broker to exit: the window is gone or going
		bool			trayShown = false;	// what the tray icon shows now
		Availability	trayAvailability = Availability::Free;
		size_t			trayCount = 0;
		std::wstring	trayTip;
		ULONGLONG		trayRetryAt = 0;	// a failed add waits this long before the next try
		Availability	titleAvailability = Availability::Free;	// the title bar's colour now
		bool			titleColoured = false;
		std::wstring	selfLine;		// the broker's own RAM and CPU, for the panel's foot
		ULONGLONG		selfCpuTicks = 0, selfWallTicks = 0;
	};

	Ui ui;

	int Ask(const std::wstring& text, UINT flags, const wchar_t* title = L"Agent Resource Broker");	// every box goes through it

	int S(int value)
	{
		return MulDiv(value, ui.dpi, 96);
	}

	std::wstring W(const std::string& text)
	{
		return Wide(text);
	}

	std::wstring Text(HWND control)
	{
		int length = GetWindowTextLengthW(control);
		std::wstring text(length, L'\0');
		GetWindowTextW(control, text.data(), length + 1);
		return text;
	}

	HWND Make(const wchar_t* type, const wchar_t* text, DWORD style, HWND parent, int id)
	{
		HWND control = CreateWindowExW(0, type, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 10, 10, parent, (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
		SendMessageW(control, WM_SETFONT, (WPARAM)ui.font, FALSE);
		return control;
	}

	HWND Button(const wchar_t* text, HWND parent, int id, DWORD style = BS_PUSHBUTTON)
	{
		return Make(WC_BUTTONW, text, WS_TABSTOP | style, parent, id);
	}

	HWND Label(const wchar_t* text, HWND parent, int id = 0)
	{
		return Make(WC_STATICW, text, SS_LEFT | SS_NOPREFIX, parent, id);
	}

	HWND Edit(HWND parent, int id)
	{
		HWND edit = CreateWindowExW(WS_EX_CLIENTEDGE, WC_EDITW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL, 0, 0, 10, 10, parent, (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
		SendMessageW(edit, WM_SETFONT, (WPARAM)ui.font, FALSE);
		return edit;
	}

	// List views

	HWND List(HWND parent, int id, std::initializer_list<std::pair<const wchar_t*, int>> columns)
	{
		HWND list = CreateWindowExW(WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_SHOWSELALWAYS | LVS_SINGLESEL,
			0, 0, 10, 10, parent, (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
		SendMessageW(list, WM_SETFONT, (WPARAM)ui.font, FALSE);
		ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
		int index = 0;
		for (const auto& column : columns)
		{
			LVCOLUMNW item{ LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM };
			item.pszText = (LPWSTR)column.first;
			item.cx = S(column.second);
			item.iSubItem = index;
			ListView_InsertColumn(list, index++, &item);
		}
		return list;
	}

	int64_t SelectedKey(HWND list)
	{
		int selected = ListView_GetNextItem(list, -1, LVNI_SELECTED);
		if (selected < 0)
			return -1;
		LVITEMW item{ LVIF_PARAM };
		item.iItem = selected;
		ListView_GetItem(list, &item);
		return (int64_t)item.lParam;
	}

	// Replaces the rows, keeping the selected row (by key) and the scroll position.
	void SetRows(HWND list, const std::vector<std::vector<std::wstring>>& rows, const std::vector<int64_t>& keys)
	{
		int64_t selected = SelectedKey(list);
		int top = ListView_GetTopIndex(list);
		SendMessageW(list, WM_SETREDRAW, FALSE, 0);
		ListView_DeleteAllItems(list);
		for (size_t r = 0; r < rows.size(); r++)
		{
			LVITEMW item{ LVIF_TEXT | LVIF_PARAM };
			item.iItem = (int)r;
			item.pszText = (LPWSTR)rows[r][0].c_str();
			item.lParam = (LPARAM)keys[r];
			int index = ListView_InsertItem(list, &item);
			for (size_t c = 1; c < rows[r].size(); c++)
				ListView_SetItemText(list, index, (int)c, (LPWSTR)rows[r][c].c_str());
			if (keys[r] == selected && selected >= 0)
				ListView_SetItemState(list, index, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
		}
		if (top > 0 && top < (int)rows.size())
			ListView_EnsureVisible(list, (int)rows.size() - 1, FALSE), ListView_EnsureVisible(list, top, FALSE);
		SendMessageW(list, WM_SETREDRAW, TRUE, 0);
		InvalidateRect(list, nullptr, TRUE);
	}

	// Numbers in the limits page: GB for RAM and VRAM, cores for CPU, percent for GPU

	double UnitOf(int resource)
	{
		return resource == kRam || resource == kVram ? (double)kGB : 1.0;
	}

	std::wstring Number(double value)
	{
		wchar_t buffer[32];
		swprintf(buffer, 32, L"%.3f", value);
		std::wstring text = buffer;
		while (!text.empty() && text.back() == L'0')
			text.pop_back();
		if (!text.empty() && text.back() == L'.')
			text.pop_back();
		return text;
	}

	bool ParseNumber(const std::wstring& text, double& value)
	{
		wchar_t* end = nullptr;
		value = wcstod(text.c_str(), &end);
		return !text.empty() && end && *end == 0 && value >= 0 && std::isfinite(value);
	}

	std::wstring Join(const std::vector<std::string>& items)
	{
		std::wstring text;
		for (size_t i = 0; i < items.size(); i++)
			text += (i ? L", " : L"") + W(items[i]);
		return text;
	}

	std::vector<std::string> Split(const std::wstring& text)
	{
		std::vector<std::string> items;
		std::string all = Utf8(text);
		size_t start = 0;
		while (start <= all.size())
		{
			size_t comma = all.find(',', start);
			std::string item = all.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
			size_t first = item.find_first_not_of(" \t"), last = item.find_last_not_of(" \t");
			if (first != std::string::npos)
				items.push_back(item.substr(first, last - first + 1));
			if (comma == std::string::npos)
				break;
			start = comma + 1;
		}
		return items;
	}

	std::wstring NeedsText(const std::array<bool, kResourceCount>& needs)
	{
		std::vector<std::string> names;
		for (int r = 0; r < kResourceCount; r++)
			if (needs[r])
				names.push_back(ResourceName(r));
		return names.empty() ? L"nothing" : Join(names);
	}

	// Watch list editing

	WatchEntry EntryFromFields()
	{
		WatchEntry entry;
		entry.name = Utf8(Text(ui.watchName));
		entry.patterns = Split(Text(ui.watchPatterns));
		entry.exceptions = Split(Text(ui.watchExceptions));
		for (int r = 0; r < kResourceCount; r++)
			entry.needs[r] = SendMessageW(ui.needs[r], BM_GETCHECK, 0, 0) == BST_CHECKED;
		return entry;
	}

	void FillWatchFields(const WatchEntry& entry)
	{
		ui.fillingWatch = true;
		SetWindowTextW(ui.watchName, W(entry.name).c_str());
		SetWindowTextW(ui.watchPatterns, Join(entry.patterns).c_str());
		SetWindowTextW(ui.watchExceptions, Join(entry.exceptions).c_str());
		for (int r = 0; r < kResourceCount; r++)
			SendMessageW(ui.needs[r], BM_SETCHECK, entry.needs[r] ? BST_CHECKED : BST_UNCHECKED, 0);
		ui.fillingWatch = false;
	}

	void UpdatePreview()
	{
		WatchEntry entry = EntryFromFields();
		std::vector<std::vector<std::wstring>> rows;
		std::vector<int64_t> keys;
		if (!entry.patterns.empty())
		{
			for (const auto& process : ui.view.processes)
			{
				if (!GameMode::EntryMatches(entry, process.exe))
					continue;
				rows.push_back({ W(process.exe), std::to_wstring(process.pid), W(FormatBytes(process.ram)) });
				keys.push_back(process.pid);
			}
		}
		SetRows(ui.preview, rows, keys);
	}

	void ApplyConfig(const Config& config)
	{
		ui.broker->OwnerSetConfig(config);
		ui.view.config = config;
	}

	// Pages

	void FillLimits(const Config& config)
	{
		for (int r = 0; r < kResourceCount; r++)
		{
			const ResourceLimits& limits = config.limits[r];
			double values[kLimitColumns] = { limits.mediumFrom, limits.bigFrom, limits.keepFree[kSmall], limits.keepFree[kMedium], limits.keepFree[kBig] };
			for (int c = 0; c < kLimitColumns; c++)
				SetWindowTextW(ui.limits[r][c], Number(values[c] / UnitOf(r)).c_str());
		}
		SetWindowTextW(ui.familyLeases, std::to_wstring(config.familyMaxLeases).c_str());
		SetWindowTextW(ui.familyBig, std::to_wstring(config.familyMaxBig).c_str());
		SetWindowTextW(ui.expected, Join(config.expected).c_str());
		ui.limitsEdited = false;
	}

	void SaveLimits()
	{
		Config config = ui.view.config;
		for (int r = 0; r < kResourceCount; r++)
		{
			double values[kLimitColumns];
			for (int c = 0; c < kLimitColumns; c++)
			{
				if (!ParseNumber(Text(ui.limits[r][c]), values[c]))
				{
					Ask((L"The " + W(ResourceName(r)) + L" row has a value that isn't a number.").c_str(), MB_ICONWARNING, L"Limits");
					return;
				}
				values[c] *= UnitOf(r);
			}
			if (values[1] < values[0])
			{
				Ask((L"For " + W(ResourceName(r)) + L", \"big from\" can't be below \"medium from\".").c_str(), MB_ICONWARNING, L"Limits");
				return;
			}
			config.limits[r] = { values[0], values[1], { values[2], values[3], values[4] } };
		}
		double leases = 0, big = 0;
		if (!ParseNumber(Text(ui.familyLeases), leases) || !ParseNumber(Text(ui.familyBig), big) || leases < 1)
		{
			Ask(L"The family limits must be whole numbers, at least 1 lease.", MB_ICONWARNING, L"Limits");
			return;
		}
		config.familyMaxLeases = (int)leases;
		config.familyMaxBig = (int)big;
		config.expected = Split(Text(ui.expected));
		ApplyConfig(config);
		ui.limitsEdited = false;
	}

	void Refresh();
	void ColourTitleBar(Availability availability);

	// The broker's own cost, shown at the panel's foot: its private memory, and its CPU since the last refresh (as
	// Task Manager counts it: a share of the whole PC).
	void MeasureSelf()
	{
		PROCESS_MEMORY_COUNTERS_EX memory{};
		memory.cb = sizeof(memory);
		GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&memory, sizeof(memory));
		FILETIME created, exited, kernel, user, now;
		GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
		GetSystemTimeAsFileTime(&now);
		auto ticks = [](const FILETIME& time) { return ((ULONGLONG)time.dwHighDateTime << 32) | time.dwLowDateTime; };
		ULONGLONG cpu = ticks(kernel) + ticks(user), wall = ticks(now);
		double percent = 0;
		if (ui.selfWallTicks && wall > ui.selfWallTicks)
			percent = (double)(cpu - ui.selfCpuTicks) / (double)(wall - ui.selfWallTicks) / GetActiveProcessorCount(ALL_PROCESSOR_GROUPS) * 100;
		ui.selfCpuTicks = cpu;
		ui.selfWallTicks = wall;
		wchar_t text[96];
		swprintf_s(text, L"This app: %.1f MB RAM · %.2f %% CPU", memory.PrivateUsage / 1048576.0, percent);
		ui.selfLine = text;
	}

	// The tooltip: the state, how busy each resource is (marked where an agent uses it), and the broker's own cost.
	std::wstring TrayTip(const BookView& view, size_t waiting)
	{
		std::wstring tip = W(AvailabilityText(view.availability))
			+ (waiting ? L" (" + std::to_wstring(waiting) + L" waiting for you)" : std::wstring());
		std::wstring line;
		for (const auto& row : view.resources)
		{
			if (!line.empty())
				line += L" · ";
			line += W(row.name) + L" " + (row.known ? std::to_wstring((int)(row.used * 100 + 0.5)) + L"%" : std::wstring(L"–"));
			if (row.shade == BookView::ResourceRow::AgentUsing)
				line += L"*";
		}
		if (!line.empty())
			tip += L'\n' + line + (line.find(L'*') != std::wstring::npos ? L"  (* agents)" : L"");
		// The shell shows at most 127 characters: the broker's own cost only when it fits.
		std::wstring self = L'\n' + ui.selfLine;
		return tip.size() + self.size() <= 127 ? tip + self : tip;
	}

	// The tray icon: the cube with the badge for how free the PC is (LeaseBook judges it), and the tooltip above.
	void UpdateTray(Availability availability, size_t count, bool add, const std::wstring& tip = L"")
	{
		if (!add && ui.trayShown && availability == ui.trayAvailability && count == ui.trayCount && tip == ui.trayTip)
			return;
		if (!add && !ui.trayShown && GetTickCount64() < ui.trayRetryAt)
			return;
		static const int kIcons[] = { kIconFree, kIconInUse, kIconFull, kIconLow };
		NOTIFYICONDATAW data{ sizeof(data) };
		data.hWnd = ui.window;
		data.uID = kTrayId;
		// The icon only when the state changed (the tooltip changes every refresh; reloading the icon each time is waste).
		bool newIcon = add || !ui.trayShown || availability != ui.trayAvailability;
		data.uFlags = (newIcon ? NIF_ICON : 0) | NIF_TIP | NIF_MESSAGE | NIF_SHOWTIP;
		data.uCallbackMessage = kTrayMessage;
		if (newIcon)
			data.hIcon = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(kIcons[(int)availability]), IMAGE_ICON,
				GetSystemMetricsForDpi(SM_CXSMICON, GetDpiForSystem()), GetSystemMetricsForDpi(SM_CYSMICON, GetDpiForSystem()), 0);
		std::wstring text = tip.empty() ? L"Agent Resource Broker: " + W(AvailabilityText(availability)) : tip;
		wcsncpy_s(data.szTip, text.c_str(), _TRUNCATE);
		// At logon the shell can time out an add without a TaskbarCreated to follow, and a DPI change sends
		// TaskbarCreated for an icon that still exists: a failed modify adds, a failed add is tried at the next refresh.
		bool shown = !add && Shell_NotifyIconW(NIM_MODIFY, &data);
		if (!shown)
		{
			Shell_NotifyIconW(NIM_DELETE, &data);
			shown = Shell_NotifyIconW(NIM_ADD, &data) != FALSE;
			data.uVersion = NOTIFYICON_VERSION_4;
			if (shown)
				Shell_NotifyIconW(NIM_SETVERSION, &data);
		}
		if (data.hIcon)
			DestroyIcon(data.hIcon);	// the shell keeps its own copy
		ui.trayShown = shown;
		if (!shown)
			ui.trayRetryAt = GetTickCount64() + 30000;
		ui.trayAvailability = availability;
		ui.trayCount = count;
		ui.trayTip = tip;
	}

	void ShowWindowFromTray()
	{
		ShowWindow(ui.window, IsIconic(ui.window) ? SW_RESTORE : SW_SHOW);
		SetForegroundWindow(ui.window);
		ui.broker->SetDialogVisible(true);
		Refresh();
	}

	// A box or dialog the owner answers. An install asking this broker to exit meanwhile isn't kept waiting: the
	// window goes at once (taking an owned box with it), ui.exiting is set, and every caller of a box checks it
	// before acting on the answer, so a half-made choice (e.g. "keep settings?") is never acted on.
	int Ask(const std::wstring& text, UINT flags, const wchar_t* title)
	{
		ui.modal++;
		int answer = MessageBoxW(ui.window, text.c_str(), title, flags);
		ui.modal--;
		return answer;
	}

	// While a box is open, the tray and update events bring that box forward instead of opening another one on top.
	bool BusyWithABox()
	{
		if (ui.modal == 0)
			return false;
		HWND box = GetLastActivePopup(ui.window);
		if (box && box != ui.window)
			SetForegroundWindow(box);
		return true;
	}

	void StopBroker()
	{
		int answer = Ask(L"Exit? Agents can't get leases until the broker runs again. Leases are kept and picked up when it starts.", MB_YESNO | MB_ICONQUESTION);
		if (ui.exiting)
			return;
		if (answer == IDYES)
			DestroyWindow(ui.window);
	}

	void UninstallFromTray()
	{
		int answer = Ask(L"Uninstall the broker? It's taken off your PATH and Start with Windows, its programs are removed, and it exits.", MB_YESNO | MB_ICONQUESTION);
		if (ui.exiting || answer != IDYES)
			return;
		answer = Ask(L"Keep your settings (watch list, limits) for a later install?", MB_YESNO | MB_ICONQUESTION);
		if (ui.exiting)
			return;
		std::wstring note;
		std::wstring problem = Uninstall(answer == IDYES, true, &note);
		if (!problem.empty() || !note.empty())
			Ask(problem.empty() ? note : problem, MB_OK | (problem.empty() ? MB_ICONINFORMATION : MB_ICONWARNING));
		if (ui.exiting || !problem.empty())
			return;
		DestroyWindow(ui.window);	// the removal runs once this has exited
	}

	// Updates (the Updater owns them; this only shows them). One check or one update at a time (updateBusy).

	std::atomic<bool> updateBusy{ false };

	void ShowUpdateBalloon(const Release& release)
	{
		NOTIFYICONDATAW data{ sizeof(data) };
		data.hWnd = ui.window;
		data.uID = kTrayId;
		data.uFlags = NIF_INFO;
		data.dwInfoFlags = NIIF_INFO;
		wcsncpy_s(data.szInfoTitle, L"Update available", _TRUNCATE);
		wcsncpy_s(data.szInfo, (L"Version " + W(release.version) + L" of the broker is out. Click here to see it.").c_str(), _TRUNCATE);
		Shell_NotifyIconW(NIM_MODIFY, &data);
	}

	// The download runs off the window's thread (it can take a while); kUpdateApplied brings back what went wrong.
	void StartUpdate(const Release& release)
	{
		bool expected = false;
		if (!updateBusy.compare_exchange_strong(expected, true))
		{
			Ask(L"The broker is checking for updates right now. Try again in a moment.", MB_OK | MB_ICONINFORMATION);
			return;
		}
		HWND window = ui.window;
		bool startWithWindows = InstalledStartsWithWindows();
		std::thread([window, release, startWithWindows]
		{
			std::wstring problem = updater.Apply(release, startWithWindows);
			updateBusy = false;
			// Success: the new installer asks this broker to exit, and starts the new one.
			if (!problem.empty())
				PostMessageW(window, kUpdateApplied, 0, (LPARAM)new std::wstring(problem));
		}).detach();
	}

	void OfferUpdate()
	{
		auto release = updater.Available();
		if (!release || BusyWithABox() || updateBusy)
			return;
		bool installed = IsInstalledCopy();
		std::wstring version = W(release->version);
		std::wstring update = installed ? L"Update now\nDownloads version " + version + L"; the broker restarts and keeps its leases."
			: L"Open the download page\nThis copy runs portable: download the new version and run it.";
		TASKDIALOG_BUTTON buttons[] =
		{
			{ 100, update.c_str() },
			{ 101, L"Remind me tomorrow" },
			{ 102, L"Remind me in 7 days" },
			{ 103, L"Never\nNo more update reminders. \"Check for updates\" in the tray menu still works." },
		};
		std::wstring heading = L"Version " + version + L" is available";
		std::wstring current = L"You have version " + W(Updater::CurrentVersion()) + L".";
		TASKDIALOGCONFIG config{ sizeof(config) };
		config.dwFlags = TDF_USE_COMMAND_LINKS | TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
		config.hwndParent = ui.window;
		config.hInstance = GetModuleHandleW(nullptr);
		config.pszWindowTitle = L"Agent Resource Broker";
		config.pszMainIcon = MAKEINTRESOURCEW(kAppIcon);
		config.pszMainInstruction = heading.c_str();
		config.pszContent = current.c_str();
		config.pButtons = buttons;
		config.cButtons = ARRAYSIZE(buttons);
		config.dwCommonButtons = TDCBF_CANCEL_BUTTON;
		int chosen = 0;
		ui.modal++;
		HRESULT shown = TaskDialogIndirect(&config, &chosen, nullptr, nullptr);
		ui.modal--;
		if (ui.exiting || FAILED(shown))
			return;
		if (chosen == 101)
			updater.RemindIn(kRemindTomorrow);
		else if (chosen == 102)
			updater.RemindIn(kRemindWeek);
		else if (chosen == 103)
			updater.Never();
		else if (chosen == 100 && !installed)
			ShellExecuteW(nullptr, L"open", W(release->page).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
		else if (chosen == 100)
			StartUpdate(*release);
	}

	// A check off the window's thread (the network can take a while), answered by kUpdateChecked. The owner's own
	// check (the tray) and the daily one share updateBusy, so two never run at once.
	void CheckForUpdates(bool byOwner)
	{
		bool expected = false;
		if (!updateBusy.compare_exchange_strong(expected, true))
			return;
		HWND window = ui.window;
		std::thread([window, byOwner]
		{
			std::string error;
			bool reached = updater.Check(error).has_value();
			updateBusy = false;
			PostMessageW(window, kUpdateChecked, byOwner, reached);
		}).detach();
	}

	void UpdateChecked(bool byOwner, bool reached)
	{
		auto release = updater.Available();
		if (release && byOwner)
			OfferUpdate();
		else if (release)
		{
			// The daily check: a notice, and the next one tomorrow if it's ignored (picking a reminder or Never in the
			// offer replaces that).
			if (!BusyWithABox())
				ShowUpdateBalloon(*release);
			updater.RemindIn(kRemindTomorrow);
		}
		else if (byOwner && !BusyWithABox())
			Ask(reached ? L"You have the latest version (" + W(Updater::CurrentVersion()) + L")."
				: L"Couldn't check for updates. Check your connection and try again later.", MB_OK | MB_ICONINFORMATION);
	}

	void UpdateApplied(std::wstring* problem)
	{
		if (!ui.exiting && !BusyWithABox())
			Ask(*problem, MB_OK | MB_ICONWARNING);
		delete problem;
	}

	// Settings page and action buttons

	// Every action button is greyed out unless it can act now: on a selected row, and on that row's state (Suspend
	// only for a running lease, Resume only for a suspended one).
	void UpdateActionButtons()
	{
		auto enable = [](HWND page, int id, bool on) { EnableWindow(GetDlgItem(page, id), on ? TRUE : FALSE); };
		int64_t lease = SelectedKey(ui.leases);
		const BookView::LeaseRow* row = nullptr;
		for (const auto& candidate : ui.view.leases)
			if (candidate.id == lease)
				row = &candidate;
		HWND leases = ui.pages[kPageLeases];
		enable(leases, kRelease, row != nullptr);
		enable(leases, kEnd, row != nullptr);
		enable(leases, kSuspend, row != nullptr && !row->suspended);
		enable(leases, kResume, row != nullptr && row->suspended);
		bool ticket = SelectedKey(ui.queue) >= 0;
		enable(leases, kLetThrough, ticket);
		enable(leases, kDrop, ticket);
		enable(ui.pages[kPageNotices], kDismiss, SelectedKey(ui.notices) >= 0);
		enable(ui.pages[kPageNotices], kDismissAll, !ui.view.notices.empty());
		bool process = ListView_GetNextItem(ui.processes, -1, LVNI_SELECTED) >= 0;
		enable(ui.pages[kPageProcesses], kAddToWatch, process);
		enable(ui.pages[kPageProcesses], kMarkExpected, process);
		bool entry = SelectedKey(ui.watch) >= 0;
		enable(ui.pages[kPageWatch], kWatchSave, entry);
		enable(ui.pages[kPageWatch], kWatchRemove, entry);
	}

	// The Settings page as things are now. A portable copy can't start with Windows (it would start from wherever the
	// file happens to be): greyed out, with Install beside it.
	void FillSettings()
	{
		HWND page = ui.pages[kPageSettings];
		bool installed = IsInstalledCopy();
		CheckRadioButton(page, kCloseTray, kCloseExit, ui.view.config.closeExits ? kCloseExit : kCloseTray);
		HWND startup = GetDlgItem(page, kStartup);
		SetWindowTextW(startup, installed ? L"Start with Windows" : L"Start with Windows (install the broker first)");
		EnableWindow(startup, installed);
		SendMessageW(startup, BM_SETCHECK, installed && StartsWithWindows() ? BST_CHECKED : BST_UNCHECKED, 0);
		EnableWindow(GetDlgItem(page, kInstallHere), !installed);
		SetWindowTextW(GetDlgItem(page, kInstallHere), installed ? L"Installed" : L"Install...");
	}

	// "Install..." on a portable copy: the same question as a first start; the install itself runs as a copy of this
	// program, which asks this broker to exit (it couldn't wait for its own exit) and starts the installed one.
	void InstallFromSettings()
	{
		bool startWithWindows = DefaultStartWithWindows();
		ui.modal++;
		StartChoice choice = AskInstallOrPortable(startWithWindows);
		ui.modal--;
		if (ui.exiting || choice != StartChoice::Install)
			return;
		wchar_t exe[MAX_PATH * 2] = {};
		GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
		std::wstring command = L"\"" + std::wstring(exe) + L"\" --install --update " + (startWithWindows ? L"--startup" : L"--no-startup");
		STARTUPINFOW startup{ sizeof(startup) };
		PROCESS_INFORMATION process{};
		AllowSetForegroundWindow(ASFW_ANY);	// the installed broker it starts may come to the front
		if (!CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process))
		{
			Ask(L"The installer couldn't be started.", MB_OK | MB_ICONWARNING);
			return;
		}
		CloseHandle(process.hThread);
		CloseHandle(process.hProcess);
	}

	// The window's X: hidden to the tray, saying so (or the broker exits, when the owner chose that in Settings).
	void CloseWindow()
	{
		if (ui.view.config.closeExits)
		{
			StopBroker();
			return;
		}
		ShowWindow(ui.window, SW_HIDE);
		ui.broker->SetDialogVisible(false);
		NOTIFYICONDATAW data{ sizeof(data) };
		data.hWnd = ui.window;
		data.uID = kTrayId;
		data.uFlags = NIF_INFO;
		data.dwInfoFlags = NIIF_INFO | NIIF_RESPECT_QUIET_TIME;
		wcsncpy_s(data.szInfoTitle, L"Still running in the tray", _TRUNCATE);
		wcsncpy_s(data.szInfo, L"The broker keeps working here. To make the X exit instead, open Settings.", _TRUNCATE);
		Shell_NotifyIconW(NIM_MODIFY, &data);
	}

	void TrayMenu(POINT at)
	{
		if (BusyWithABox())
			return;
		HMENU menu = CreatePopupMenu();
		AppendMenuW(menu, MF_STRING, kTrayOpen, L"Open");
		if (IsInstalledCopy())
			AppendMenuW(menu, MF_STRING | (StartsWithWindows() ? MF_CHECKED : 0), kTrayAutostart, L"Start with Windows");
		else	// (a portable copy: greyed out, with why)
			AppendMenuW(menu, MF_STRING | MF_GRAYED, kTrayAutostart, L"Start with Windows (install first)");
		AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
		auto release = updater.Available();
		if (release)
			AppendMenuW(menu, MF_STRING, kTrayUpdate, (L"Update to " + W(release->version) + L"...").c_str());
		AppendMenuW(menu, MF_STRING, kTrayCheckUpdate, L"Check for updates");
		if (IsInstalledCopy())	// greyed out, with the reason, while an update downloads (it would install over the removal)
			AppendMenuW(menu, MF_STRING | (updateBusy ? MF_GRAYED : 0), kTrayUninstall, updateBusy ? L"Uninstall... (an update is downloading)" : L"Uninstall...");
		AppendMenuW(menu, MF_STRING, kTrayExit, L"Exit");
		SetMenuDefaultItem(menu, kTrayOpen, FALSE);
		SetForegroundWindow(ui.window);	// so the menu closes when the owner clicks elsewhere
		int chosen = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, at.x, at.y, 0, ui.window, nullptr);
		PostMessageW(ui.window, WM_NULL, 0, 0);	// the documented fix for a tray menu that won't close the second time
		DestroyMenu(menu);
		if (chosen == kTrayOpen)
			ShowWindowFromTray();
		else if (chosen == kTrayAutostart && !SetStartWithWindows(!StartsWithWindows()))
			Ask(L"Couldn't change \"Start with Windows\".", MB_OK | MB_ICONWARNING, L"Agent Resource Broker");
		else if (chosen == kTrayUpdate)
			OfferUpdate();
		else if (chosen == kTrayCheckUpdate)
			CheckForUpdates(true);
		else if (chosen == kTrayUninstall)
			UninstallFromTray();
		else if (chosen == kTrayExit)
			StopBroker();
	}

	void Refresh()
	{
		ui.view = ui.broker->View();
		const BookView& view = ui.view;

		size_t waiting = view.notices.size() + view.queue.size();
		MeasureSelf();
		if (ui.screenshots.empty())
			UpdateTray(view.availability, waiting, false, TrayTip(view, waiting));
		// Hidden in the tray: only the icon needs to be current.
		if ((!IsWindowVisible(ui.window) || IsIconic(ui.window)) && ui.screenshots.empty())
			return;

		std::wstring title = L"Agent Resource Broker";
		if (waiting)
			title += L" (" + std::to_wstring(waiting) + L")";
		SetWindowTextW(ui.window, title.c_str());
		SetWindowTextW(ui.gameLine, W(view.gameLine).c_str());
		SetWindowTextW(ui.machineLine, W(view.machineLine).c_str());
		InvalidateRect(ui.panel, nullptr, FALSE);
		if (view.availability != ui.titleAvailability || !ui.titleColoured)
		{
			ColourTitleBar(view.availability);
			ui.titleAvailability = view.availability;
			ui.titleColoured = true;
		}
		SetWindowTextW(ui.gameButton, view.gameManual ? L"Switch game mode off" : L"Switch game mode on");

		std::vector<std::vector<std::wstring>> rows;
		std::vector<int64_t> keys;
		for (const auto& lease : view.leases)
		{
			rows.push_back({ std::to_wstring(lease.id), W(lease.name), W(lease.state) + (lease.suspended ? L", suspended" : L""), W(lease.holder),
				W(lease.work), W(lease.claim), W(lease.use), W(lease.until), W(lease.what) });
			keys.push_back(lease.id);
		}
		SetRows(ui.leases, rows, keys);

		rows.clear();
		keys.clear();
		for (const auto& waiter : view.queue)
		{
			rows.push_back({ std::to_wstring(waiter.place), W(waiter.name), W(waiter.wants), W(waiter.since), W(waiter.reason) });
			keys.push_back(waiter.ticket);
		}
		SetRows(ui.queue, rows, keys);

		rows.clear();
		keys.clear();
		for (const auto& notice : view.notices)
		{
			rows.push_back({ W(notice.at), W(notice.text) });
			keys.push_back(notice.id);
		}
		SetRows(ui.notices, rows, keys);

		rows.clear();
		keys.clear();
		for (const auto& process : view.processes)
		{
			char cpu[16];
			snprintf(cpu, sizeof(cpu), "%.1f", process.cpu);
			rows.push_back({ W(process.exe), std::to_wstring(process.pid), W(FormatBytes(process.ram)), W(cpu),
				process.vram ? W(FormatBytes(process.vram)) : L"", W(process.owner) });
			keys.push_back(process.pid);
		}
		SetRows(ui.processes, rows, keys);

		// Settings pages: only when the settings changed, so typing isn't overwritten
		std::string config = view.config.Save().Dump();
		if (config != ui.shownConfig)
		{
			ui.shownConfig = config;
			if (!ui.limitsEdited)
				FillLimits(view.config);
		}
		rows.clear();
		keys.clear();
		for (size_t i = 0; i < view.config.watchList.size(); i++)
		{
			const WatchEntry& entry = view.config.watchList[i];
			int running = 0;
			for (const auto& process : view.processes)
				if (GameMode::EntryMatches(entry, process.exe))
					running++;
			rows.push_back({ W(entry.name), Join(entry.patterns), Join(entry.exceptions), NeedsText(entry.needs),
				running ? std::to_wstring(running) + L" running" : L"" });
			keys.push_back((int64_t)i);
		}
		SetRows(ui.watch, rows, keys);
		UpdatePreview();

		SendMessageW(ui.log, WM_SETREDRAW, FALSE, 0);
		SendMessageW(ui.log, LB_RESETCONTENT, 0, 0);
		for (auto it = view.log.rbegin(); it != view.log.rend(); ++it)
			SendMessageW(ui.log, LB_ADDSTRING, 0, (LPARAM)W(*it).c_str());
		SendMessageW(ui.log, WM_SETREDRAW, TRUE, 0);
		UpdateActionButtons();	// (a lease released or suspended since: its buttons follow)
		if (ui.page == kPageSettings)
			FillSettings();
	}

	// Layout

	void Place(HWND control, int x, int y, int width, int height)
	{
		SetWindowPos(control, nullptr, x, y, std::max(0, width), std::max(0, height), SWP_NOZORDER | SWP_NOACTIVATE);
	}

	void LayoutPage(int page, int width, int height)
	{
		HWND parent = ui.pages[page];
		int pad = S(8), button = S(26), buttonWidth = S(120), line = S(22);
		auto row = [&](std::initializer_list<int> ids, int y)
		{
			int x = pad;
			for (int id : ids)
			{
				Place(GetDlgItem(parent, id), x, y, buttonWidth, button);
				x += buttonWidth + pad;
			}
		};
		switch (page)
		{
		case kPageLeases:
		{
			int leasesHeight = (height - 4 * pad - 2 * button - line) * 6 / 10;
			Place(ui.leases, pad, pad, width - 2 * pad, leasesHeight);
			int y = pad + leasesHeight + pad;
			row({ kRelease, kSuspend, kResume, kEnd }, y);
			y += button + pad;
			Place(GetDlgItem(parent, kQueueLabel), pad, y + S(4), width - 2 * pad, line);
			y += line;
			Place(ui.queue, pad, y, width - 2 * pad, height - y - button - 2 * pad);
			row({ kLetThrough, kDrop }, height - button - pad);
			break;
		}
		case kPageNotices:
			Place(ui.notices, pad, pad, width - 2 * pad, height - button - 3 * pad);
			row({ kDismiss, kDismissAll }, height - button - pad);
			break;
		case kPageWatch:
		{
			int listHeight = (height - 3 * pad) * 4 / 10;
			Place(ui.watch, pad, pad, width - 2 * pad, listHeight);
			int y = 2 * pad + listHeight;
			int labelWidth = S(90), fieldWidth = std::min(S(420), width - labelWidth - 3 * pad);
			const int labels[] = { kWatchName, kWatchPatterns, kWatchExceptions };
			HWND fields[] = { ui.watchName, ui.watchPatterns, ui.watchExceptions };
			for (int i = 0; i < 3; i++)
			{
				Place(GetDlgItem(parent, labels[i] + 1000), pad, y + S(4), labelWidth, line);
				Place(fields[i], pad + labelWidth, y, fieldWidth, S(24));
				y += S(30);
			}
			Place(GetDlgItem(parent, kNeedFirst + 1000), pad, y + S(4), labelWidth, line);
			for (int r = 0; r < kResourceCount; r++)
				Place(ui.needs[r], pad + labelWidth + r * S(80), y, S(76), S(24));
			y += S(32);
			row({ kWatchAdd, kWatchSave, kWatchRemove }, y);
			int previewX = pad + labelWidth + fieldWidth + 2 * pad;
			int top = 2 * pad + listHeight;
			Place(GetDlgItem(parent, kWatchHint), previewX, top, width - previewX - pad, line);
			Place(ui.preview, previewX, top + line, width - previewX - pad, height - top - line - pad);
			break;
		}
		case kPageProcesses:
			Place(ui.processes, pad, pad, width - 2 * pad, height - button - 3 * pad);
			row({ kAddToWatch, kMarkExpected }, height - button - pad);
			break;
		case kPageLimits:
		{
			int labelWidth = S(70), cell = S(110);
			int y = pad;
			Place(GetDlgItem(parent, kLimitsHint), pad, y, width - 2 * pad, S(36));
			y += S(42);
			for (int c = 0; c < kLimitColumns; c++)
				Place(GetDlgItem(parent, kLimitColumnLabel + c), pad + labelWidth + c * (cell + pad), y, cell, line);
			y += line + S(2);
			for (int r = 0; r < kResourceCount; r++)
			{
				Place(GetDlgItem(parent, kLimitRowLabel + r), pad, y + S(4), labelWidth, line);
				for (int c = 0; c < kLimitColumns; c++)
					Place(ui.limits[r][c], pad + labelWidth + c * (cell + pad), y, cell, S(24));
				y += S(30);
			}
			y += S(10);
			int wide = S(260);
			Place(GetDlgItem(parent, kFamilyLeases + 1000), pad, y + S(4), wide, line);
			Place(ui.familyLeases, pad + wide, y, S(60), S(24));
			y += S(30);
			Place(GetDlgItem(parent, kFamilyBig + 1000), pad, y + S(4), wide, line);
			Place(ui.familyBig, pad + wide, y, S(60), S(24));
			y += S(30);
			Place(GetDlgItem(parent, kExpected + 1000), pad, y + S(4), wide, line);
			Place(ui.expected, pad + wide, y, std::min(S(480), width - wide - 2 * pad), S(24));
			y += S(38);
			row({ kLimitsSave }, y);
			break;
		}
		case kPageLog:
			Place(ui.log, pad, pad, width - 2 * pad, height - 2 * pad);
			break;
		case kPageSettings:
		{
			int y = pad, wide = std::min(S(560), width - 2 * pad);
			Place(GetDlgItem(parent, kCloseLabel), pad, y, wide, line);
			y += line + S(2);
			Place(GetDlgItem(parent, kCloseTray), pad + S(12), y, wide, line);
			y += line;
			Place(GetDlgItem(parent, kCloseExit), pad + S(12), y, wide, line);
			y += line + S(14);
			Place(GetDlgItem(parent, kStartupLabel), pad, y, wide, line);
			y += line + S(2);
			Place(GetDlgItem(parent, kStartup), pad + S(12), y, wide, line);
			y += line + S(4);
			Place(GetDlgItem(parent, kInstallHere), pad + S(12), y, S(200), button);
			y += button + S(14);
			Place(GetDlgItem(parent, kAboutLabel), pad, y, wide, line);
			y += line + S(2);
			Place(GetDlgItem(parent, kAboutText), pad + S(12), y, wide, S(40));
			y += S(44);
			Place(GetDlgItem(parent, kRepoLink), pad + S(12), y, wide, line);
			y += line + S(4);
			Place(GetDlgItem(parent, kCheckUpdates), pad + S(12), y, S(200), button);
			break;
		}
		}
	}

	void Layout()
	{
		RECT client;
		GetClientRect(ui.window, &client);
		int width = client.right, height = client.bottom, pad = S(8), button = S(28);
		int buttonWidth = S(170);
		int panelWidth = S(300);
		int main = width - panelWidth;	// the tabs and the header on the left, the resource panel on the right
		Place(ui.panel, main, 0, panelWidth, height);
		Place(ui.gameLine, pad, pad + S(6), main - buttonWidth - 3 * pad, S(20));
		Place(ui.gameButton, main - buttonWidth - pad, pad, buttonWidth, button);
		int top = pad + S(40);
		Place(ui.tabs, pad, top, main - 2 * pad, height - top - pad);
		RECT area = { 0, 0, main - 2 * pad, height - top - pad };
		TabCtrl_AdjustRect(ui.tabs, FALSE, &area);
		for (int p = 0; p < kPageCount; p++)
		{
			Place(ui.pages[p], pad + area.left, top + area.top, area.right - area.left, area.bottom - area.top);
			LayoutPage(p, area.right - area.left, area.bottom - area.top);
		}
	}

	void ShowPage(int page)
	{
		ui.page = page;
		TabCtrl_SetCurSel(ui.tabs, page);
		for (int p = 0; p < kPageCount; p++)
			ShowWindow(ui.pages[p], p == page ? SW_SHOW : SW_HIDE);
		if (page == kPageSettings)
			FillSettings();
	}

	// Screenshots (test only)

	bool SavePng(HBITMAP bitmap, const std::wstring& path)
	{
		IWICImagingFactory* factory = nullptr;
		if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))))
			return false;
		bool ok = false;
		IWICBitmap* source = nullptr;
		IWICStream* stream = nullptr;
		IWICBitmapEncoder* encoder = nullptr;
		IWICBitmapFrameEncode* frame = nullptr;
		UINT width = 0, height = 0;
		WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
		if (SUCCEEDED(factory->CreateBitmapFromHBITMAP(bitmap, nullptr, WICBitmapIgnoreAlpha, &source))
			&& SUCCEEDED(factory->CreateStream(&stream))
			&& SUCCEEDED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE))
			&& SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder))
			&& SUCCEEDED(encoder->Initialize(stream, WICBitmapEncoderNoCache))
			&& SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr))
			&& SUCCEEDED(frame->Initialize(nullptr))
			&& SUCCEEDED(source->GetSize(&width, &height))
			&& SUCCEEDED(frame->SetSize(width, height))
			&& SUCCEEDED(frame->SetPixelFormat(&format))
			&& SUCCEEDED(frame->WriteSource(source, nullptr))
			&& SUCCEEDED(frame->Commit())
			&& SUCCEEDED(encoder->Commit()))
			ok = true;
		if (frame)		frame->Release();
		if (encoder)	encoder->Release();
		if (stream)		stream->Release();
		if (source)		source->Release();
		factory->Release();
		return ok;
	}

	void OnCommand(int id, int code);

	// Test only: the owner's edits, done the way clicks would do them, so the saved settings can be checked.
	void ClickThrough()
	{
		int count = ListView_GetItemCount(ui.processes);
		for (int i = 0; i < count; i++)
		{
			wchar_t name[MAX_PATH] = {};
			ListView_GetItemText(ui.processes, i, 0, name, MAX_PATH);
			if (wcsncmp(name, L"fakeload", 8) != 0)
				continue;
			ListView_SetItemState(ui.processes, i, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
			OnCommand(kAddToWatch, BN_CLICKED);
			OnCommand(kWatchAdd, BN_CLICKED);
			break;
		}
		SetWindowTextW(ui.limits[kCpu][0], L"2.5");
		OnCommand(kLimitsSave, BN_CLICKED);
	}

	void TakeScreenshots()
	{
		Refresh();
		ClickThrough();
		Refresh();
		for (int p = 0; p < kPageCount; p++)
		{
			ShowPage(p);
			RedrawWindow(ui.window, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW | RDW_ALLCHILDREN | RDW_ERASE);
			RECT rect;
			GetWindowRect(ui.window, &rect);
			HDC screen = GetDC(nullptr);
			HDC memory = CreateCompatibleDC(screen);
			HBITMAP bitmap = CreateCompatibleBitmap(screen, rect.right - rect.left, rect.bottom - rect.top);
			HGDIOBJ old = SelectObject(memory, bitmap);
			PrintWindow(ui.window, memory, PW_RENDERFULLCONTENT);
			SelectObject(memory, old);
			std::wstring name = kPageNames[p];
			for (wchar_t& c : name)
				if (c == L' ')
					c = L'-';
			SavePng(bitmap, ui.screenshots + L"\\" + std::to_wstring(p + 1) + L"-" + name + L".png");
			DeleteObject(bitmap);
			DeleteDC(memory);
			ReleaseDC(nullptr, screen);
		}
		ShowPage(kPageLeases);
		DestroyWindow(ui.window);
	}

	// Commands

	void OnCommand(int id, int code)
	{
		const BookView& view = ui.view;
		switch (id)
		{
		case kGameButton:
			ui.broker->OwnerSetGame(!view.gameManual);
			break;
		case kCloseTray:
		case kCloseExit:
		{
			if (code != BN_CLICKED)
				return;
			Config config = view.config;
			config.closeExits = id == kCloseExit;
			if (config.closeExits != view.config.closeExits)
				ApplyConfig(config);
			return;
		}
		case kStartup:
			if (code != BN_CLICKED)
				return;
			if (!SetStartWithWindows(SendMessageW(GetDlgItem(ui.pages[kPageSettings], kStartup), BM_GETCHECK, 0, 0) == BST_CHECKED))
				Ask(L"Couldn't change \"Start with Windows\".", MB_OK | MB_ICONWARNING);
			FillSettings();
			return;
		case kInstallHere:
			if (code == BN_CLICKED)
				InstallFromSettings();
			return;
		case kCheckUpdates:
			if (code == BN_CLICKED)
				CheckForUpdates(true);
			return;
		case kRelease:
		case kSuspend:
		case kResume:
		case kEnd:
		{
			int64_t lease = SelectedKey(ui.leases);
			if (lease < 0)
				return;
			if (id == kRelease)
				ui.broker->OwnerRelease(lease);
			else if (id == kEnd)
			{
				std::wstring question = L"End the work of lease " + std::to_wstring(lease) + L"? Its programs are stopped; the lease stays until it's released.";
				if (Ask(question.c_str(), MB_YESNO | MB_ICONWARNING, L"End work") == IDYES)
					ui.broker->OwnerEndWork(lease);
			}
			else
				ui.broker->OwnerSuspend(lease, id == kSuspend);
			break;
		}
		case kLetThrough:
		case kDrop:
		{
			int64_t ticket = SelectedKey(ui.queue);
			if (ticket < 0)
				return;
			if (id == kLetThrough)
				ui.broker->OwnerGrant(ticket);
			else
				ui.broker->OwnerDropTicket(ticket);
			break;
		}
		case kDismiss:
		{
			int64_t notice = SelectedKey(ui.notices);
			if (notice >= 0)
				ui.broker->OwnerDismiss(notice);
			break;
		}
		case kDismissAll:
			for (const auto& notice : view.notices)
				ui.broker->OwnerDismiss(notice.id);
			break;
		case kWatchName:
		case kWatchPatterns:
		case kWatchExceptions:
			if (code == EN_CHANGE && !ui.fillingWatch)
				UpdatePreview();
			return;
		case kWatchAdd:
		case kWatchSave:
		{
			WatchEntry entry = EntryFromFields();
			if (entry.name.empty() || entry.patterns.empty())
			{
				Ask(L"Give the entry a name and at least one pattern, e.g. MyGame and MyGame*.", MB_ICONWARNING, L"Watch list");
				return;
			}
			Config config = view.config;
			int64_t selected = SelectedKey(ui.watch);
			if (id == kWatchSave && selected >= 0 && selected < (int64_t)config.watchList.size())
				config.watchList[(size_t)selected] = entry;
			else
				config.watchList.push_back(entry);
			ApplyConfig(config);
			break;
		}
		case kWatchRemove:
		{
			int64_t selected = SelectedKey(ui.watch);
			Config config = view.config;
			if (selected < 0 || selected >= (int64_t)config.watchList.size())
				return;
			std::wstring question = L"Remove " + W(config.watchList[(size_t)selected].name) + L" from the watch list?";
			if (Ask(question.c_str(), MB_YESNO | MB_ICONQUESTION, L"Watch list") != IDYES)
				return;
			config.watchList.erase(config.watchList.begin() + (size_t)selected);
			ApplyConfig(config);
			break;
		}
		case kAddToWatch:
		{
			int64_t pid = SelectedKey(ui.processes);
			for (const auto& process : view.processes)
			{
				if ((int64_t)process.pid != pid)
					continue;
				WatchEntry entry;
				entry.patterns = { ProposePattern(process.exe) };
				entry.name = entry.patterns[0].substr(0, entry.patterns[0].size() - 1);
				entry.needs = { true, true, true, true };
				ListView_SetItemState(ui.watch, -1, 0, LVIS_SELECTED);
				FillWatchFields(entry);
				ShowPage(kPageWatch);
				UpdatePreview();
				SetFocus(ui.watchPatterns);
				break;
			}
			return;
		}
		case kMarkExpected:
		{
			int64_t pid = SelectedKey(ui.processes);
			for (const auto& process : view.processes)
			{
				if ((int64_t)process.pid != pid)
					continue;
				Config config = view.config;
				if (!MatchesAny(config.expected, process.exe))
				{
					config.expected.push_back(process.exe);
					ApplyConfig(config);
				}
				break;
			}
			break;
		}
		case kLimitsSave:
			SaveLimits();
			break;
		default:
			if (id >= kLimitFirst && id < kLimitFirst + kResourceCount * kLimitColumns && code == EN_CHANGE)
				ui.limitsEdited = true;
			if ((id == kFamilyLeases || id == kFamilyBig || id == kExpected) && code == EN_CHANGE)
				ui.limitsEdited = true;
			return;
		}
		Refresh();
	}

	LRESULT CALLBACK PageProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
	{
		// Pages pass their controls' messages up to the main window.
		if (message == WM_COMMAND || message == WM_NOTIFY)
			return SendMessageW(GetParent(window), message, wParam, lParam);
		if (message == WM_CTLCOLORSTATIC)
		{
			// Labels draw on whatever is behind them (the tab control's themed body): a solid brush left white strips
			// around them on a page with few controls, like Settings
			SetBkMode((HDC)wParam, TRANSPARENT);
			return (LRESULT)GetStockObject(HOLLOW_BRUSH);
		}
		// The page's background is the tab control's body behind it, drawn by the tab control itself: themed
		// check boxes and radio buttons ask their parent for it (left to the default, they got the main window's
		// darker grey and stood on strips)
		if ((message == WM_ERASEBKGND || message == WM_PRINTCLIENT) && ui.tabs)
		{
			HDC dc = (HDC)wParam;
			POINT origin{ 0, 0 };
			MapWindowPoints(window, ui.tabs, &origin, 1);
			POINT old;
			OffsetViewportOrgEx(dc, -origin.x, -origin.y, &old);
			SendMessageW(ui.tabs, WM_PRINTCLIENT, (WPARAM)dc, PRF_CLIENT);
			SetViewportOrgEx(dc, old.x, old.y, nullptr);
			return 1;
		}
		return DefWindowProcW(window, message, wParam, lParam);
	}

	// The resource panel: per resource a bar of the PC's total use, the agents' share in a lighter tint, coloured blue
	// (no agent uses it), orange (an agent does) or red (agents can't get more now). Drawn only when the window shows.
	COLORREF Mix(COLORREF a, COLORREF b, double t)
	{
		return RGB((int)(GetRValue(a) + (GetRValue(b) - GetRValue(a)) * t), (int)(GetGValue(a) + (GetGValue(b) - GetGValue(a)) * t),
			(int)(GetBValue(a) + (GetBValue(b) - GetBValue(a)) * t));
	}

	// A soft vertical gradient like the icon badges: full colour at the edges, 5 % darker through the middle.
	void FillSoft(HDC dc, RECT box, COLORREF colour)
	{
		if (box.right <= box.left || box.bottom <= box.top)
			return;
		COLORREF middle = Mix(colour, RGB(0, 0, 0), 0.05);
		int mid = (box.top + box.bottom) / 2;
		TRIVERTEX v[4] =
		{
			{ box.left, box.top, (COLOR16)(GetRValue(colour) << 8), (COLOR16)(GetGValue(colour) << 8), (COLOR16)(GetBValue(colour) << 8), 0 },
			{ box.right, mid, (COLOR16)(GetRValue(middle) << 8), (COLOR16)(GetGValue(middle) << 8), (COLOR16)(GetBValue(middle) << 8), 0 },
			{ box.left, mid, (COLOR16)(GetRValue(middle) << 8), (COLOR16)(GetGValue(middle) << 8), (COLOR16)(GetBValue(middle) << 8), 0 },
			{ box.right, box.bottom, (COLOR16)(GetRValue(colour) << 8), (COLOR16)(GetGValue(colour) << 8), (COLOR16)(GetBValue(colour) << 8), 0 },
		};
		GRADIENT_RECT parts[2] = { { 0, 1 }, { 2, 3 } };
		GradientFill(dc, v, 4, parts, 2, GRADIENT_FILL_RECT_V);
	}

	void PaintPanel(HDC dc, RECT area)
	{
		static const COLORREF kShade[] = { RGB(0x25, 0x63, 0xEB), RGB(0xF5, 0x9E, 0x0B), RGB(0xDC, 0x26, 0x26) };
		static const int kIcons[] = { kIconFree, kIconInUse, kIconFull, kIconLow };
		const COLORREF ink = RGB(0x11, 0x18, 0x27), muted = RGB(0x6B, 0x72, 0x80), track = RGB(0xEC, 0xEE, 0xF2);

		HBRUSH background = CreateSolidBrush(RGB(0xFA, 0xFB, 0xFC));
		FillRect(dc, &area, background);
		DeleteObject(background);
		SetBkMode(dc, TRANSPARENT);
		HGDIOBJ oldFont = SelectObject(dc, ui.panelTitle);

		int pad = S(20), x = area.left + pad, width = area.right - area.left - 2 * pad, y = area.top + S(18);
		const BookView& view = ui.view;

		// How free the PC is: the tray's badge and its words.
		int icon = S(36);
		HICON badge = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(kIcons[(int)view.availability]), IMAGE_ICON, icon, icon, 0);
		if (badge)
		{
			DrawIconEx(dc, x, y, badge, icon, icon, 0, nullptr, DI_NORMAL);
			DestroyIcon(badge);
		}
		std::wstring state = W(AvailabilityText(view.availability));
		if (!state.empty())
			state[0] = (wchar_t)towupper(state[0]);
		SetTextColor(dc, ink);
		RECT stateBox = { x + icon + S(12), y, x + width, y + icon };
		DrawTextW(dc, state.c_str(), -1, &stateBox, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
		y += icon + S(26);

		int barHeight = S(10), radius = barHeight;
		for (const auto& row : view.resources)
		{
			COLORREF colour = kShade[(int)row.shade];
			SelectObject(dc, ui.panelName);
			SetTextColor(dc, ink);
			RECT line = { x, y, x + width, y + S(22) };
			DrawTextW(dc, W(row.name).c_str(), -1, &line, DT_SINGLELINE | DT_LEFT | DT_VCENTER | DT_NOPREFIX);
			SelectObject(dc, ui.panelValue);
			SetTextColor(dc, muted);
			DrawTextW(dc, W(row.amount).c_str(), -1, &line, DT_SINGLELINE | DT_RIGHT | DT_VCENTER | DT_NOPREFIX);
			y += S(26);

			// A rounded track; the PC's use in the shade's colour, the agents' share in a lighter tint of it.
			RECT bar = { x, y, x + width, y + barHeight };
			HRGN round = CreateRoundRectRgn(bar.left, bar.top, bar.right + 1, bar.bottom + 1, radius, radius);
			SelectClipRgn(dc, round);
			HBRUSH trackBrush = CreateSolidBrush(track);
			FillRect(dc, &bar, trackBrush);
			DeleteObject(trackBrush);
			if (row.known)
			{
				int usedRight = bar.left + (int)(row.used * width + 0.5);
				int agentsLeft = usedRight - (int)(row.agentsUsed * width + 0.5);
				FillSoft(dc, { bar.left, bar.top, agentsLeft, bar.bottom }, colour);
				FillSoft(dc, { agentsLeft, bar.top, usedRight, bar.bottom }, Mix(colour, RGB(255, 255, 255), 0.5));
			}
			SelectClipRgn(dc, nullptr);
			DeleteObject(round);
			y += barHeight + S(8);

			SelectObject(dc, ui.panelSmall);
			SetTextColor(dc, muted);
			RECT agentsBox = { x, y, x + width, y + S(20) };
			DrawTextW(dc, W(row.agents).c_str(), -1, &agentsBox, DT_SINGLELINE | DT_LEFT | DT_END_ELLIPSIS | DT_NOPREFIX);
			y += S(20) + S(18);
		}

		// The broker's own cost, at the foot.
		SelectObject(dc, ui.panelSmall);
		SetTextColor(dc, muted);
		RECT self = { x, area.bottom - S(18) - S(16), x + width, area.bottom - S(16) };
		DrawTextW(dc, ui.selfLine.c_str(), -1, &self, DT_SINGLELINE | DT_LEFT | DT_VCENTER | DT_NOPREFIX);
		SelectObject(dc, oldFont);
	}

	LRESULT CALLBACK PanelProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
	{
		if (message == WM_PAINT)
		{
			PAINTSTRUCT paint;
			HDC dc = BeginPaint(window, &paint);
			RECT area;
			GetClientRect(window, &area);
			// Drawn off screen and copied in one go: no flicker on the 2 s refresh.
			HDC memory = CreateCompatibleDC(dc);
			HBITMAP bitmap = CreateCompatibleBitmap(dc, area.right, area.bottom);
			HGDIOBJ old = SelectObject(memory, bitmap);
			PaintPanel(memory, area);
			BitBlt(dc, 0, 0, area.right, area.bottom, memory, 0, 0, SRCCOPY);
			SelectObject(memory, old);
			DeleteObject(bitmap);
			DeleteDC(memory);
			EndPaint(window, &paint);
			return 0;
		}
		if (message == WM_ERASEBKGND)
			return 1;
		return DefWindowProcW(window, message, wParam, lParam);
	}

	HWND MakePage()
	{
		return CreateWindowExW(WS_EX_CONTROLPARENT, L"AgentBrokerPage", L"", WS_CHILD | WS_CLIPCHILDREN, 0, 0, 10, 10, ui.window, nullptr, GetModuleHandleW(nullptr), nullptr);
	}

	void CreateControls()
	{
		ui.gameLine = Label(L"", ui.window, kGameLine);
		ui.machineLine = Label(L"", ui.window, kMachineLine);
		ui.gameButton = Button(L"Switch game mode on", ui.window, kGameButton);
		ui.panel = CreateWindowExW(0, L"AgentBrokerPanel", L"", WS_CHILD | WS_VISIBLE, 0, 0, 10, 10, ui.window, nullptr, GetModuleHandleW(nullptr), nullptr);
		ShowWindow(ui.machineLine, SW_HIDE);	// the panel shows it now
		ui.tabs = Make(WC_TABCONTROLW, L"", WS_CLIPSIBLINGS, ui.window, kTabs);
		for (int p = 0; p < kPageCount; p++)
		{
			TCITEMW item{ TCIF_TEXT };
			item.pszText = (LPWSTR)kPageNames[p];
			TabCtrl_InsertItem(ui.tabs, p, &item);
			ui.pages[p] = MakePage();
		}

		HWND page = ui.pages[kPageLeases];
		ui.leases = List(page, kLeases, { { L"ID", 40 }, { L"Name", 170 }, { L"State", 80 }, { L"Holder", 70 }, { L"Work", 230 },
			{ L"Holds", 150 }, { L"Uses", 150 }, { L"Until", 80 }, { L"What", 140 } });
		Button(L"Release", page, kRelease);
		Button(L"Suspend", page, kSuspend);
		Button(L"Resume", page, kResume);
		Button(L"End work...", page, kEnd);
		Label(L"Waiting (served owner first, then sessions, then helpers; families take turns):", page, kQueueLabel);
		ui.queue = List(page, kQueue, { { L"Place", 50 }, { L"Name", 170 }, { L"Wants", 150 }, { L"Since", 60 }, { L"Why it waits", 560 } });
		Button(L"Let through", page, kLetThrough);
		Button(L"Remove", page, kDrop);

		page = ui.pages[kPageNotices];
		ui.notices = List(page, kNotices, { { L"Time", 60 }, { L"Notice", 900 } });
		Button(L"Dismiss", page, kDismiss);
		Button(L"Dismiss all", page, kDismissAll);

		page = ui.pages[kPageWatch];
		ui.watch = List(page, kWatch, { { L"Name", 120 }, { L"Patterns", 200 }, { L"Exceptions", 180 }, { L"Needs", 200 }, { L"Now", 90 } });
		Label(L"Name", page, kWatchName + 1000);
		Label(L"Patterns", page, kWatchPatterns + 1000);
		Label(L"Exceptions", page, kWatchExceptions + 1000);
		Label(L"Needs", page, kNeedFirst + 1000);
		ui.watchName = Edit(page, kWatchName);
		ui.watchPatterns = Edit(page, kWatchPatterns);
		ui.watchExceptions = Edit(page, kWatchExceptions);
		for (int r = 0; r < kResourceCount; r++)
			ui.needs[r] = Button(W(ResourceName(r)).c_str(), page, kNeedFirst + r, BS_AUTOCHECKBOX);
		Button(L"Add as new", page, kWatchAdd);
		Button(L"Save changes", page, kWatchSave);
		Button(L"Remove", page, kWatchRemove);
		Label(L"Running programs these patterns catch (comma-separated, * and ?):", page, kWatchHint);
		ui.preview = List(page, kWatchPreview, { { L"Program", 220 }, { L"PID", 60 }, { L"RAM", 80 } });

		page = ui.pages[kPageProcesses];
		ui.processes = List(page, kProcesses, { { L"Program", 240 }, { L"PID", 60 }, { L"RAM", 80 }, { L"CPU (cores)", 80 }, { L"VRAM", 80 }, { L"Owner", 300 } });
		Button(L"Add to watch list...", page, kAddToWatch);
		Button(L"Mark as expected", page, kMarkExpected);

		page = ui.pages[kPageLimits];
		Label(L"A task is medium or big when any claim reaches these lines (RAM and VRAM in GB, CPU in cores, GPU in percent). "
			L"After a grant, at least the \"free after\" amount must stay free for you and Windows.", page, kLimitsHint);
		const wchar_t* const columns[kLimitColumns] = { L"Medium from", L"Big from", L"Free after small", L"Free after medium", L"Free after big" };
		for (int c = 0; c < kLimitColumns; c++)
			Label(columns[c], page, kLimitColumnLabel + c);
		for (int r = 0; r < kResourceCount; r++)
		{
			Label(W(ResourceName(r)).c_str(), page, kLimitRowLabel + r);
			for (int c = 0; c < kLimitColumns; c++)
				ui.limits[r][c] = Edit(page, kLimitFirst + r * kLimitColumns + c);
		}
		Label(L"Leases one session and its helpers may hold", page, kFamilyLeases + 1000);
		ui.familyLeases = Edit(page, kFamilyLeases);
		Label(L"...of them big", page, kFamilyBig + 1000);
		ui.familyBig = Edit(page, kFamilyBig);
		Label(L"Expected programs (shown as known)", page, kExpected + 1000);
		ui.expected = Edit(page, kExpected);
		Button(L"Save limits", page, kLimitsSave);

		page = ui.pages[kPageSettings];
		Label(L"When I close the window:", page, kCloseLabel);
		Button(L"Keep the broker running in the tray", page, kCloseTray, BS_AUTORADIOBUTTON | WS_GROUP);
		Button(L"Exit the broker", page, kCloseExit, BS_AUTORADIOBUTTON);
		Label(L"Starting:", page, kStartupLabel);
		Button(L"Start with Windows", page, kStartup, BS_AUTOCHECKBOX);
		Button(L"Install...", page, kInstallHere);
		Label(L"About:", page, kAboutLabel);
		std::wstring about = L"Agent Resource Broker " + W(Updater::CurrentVersion()) + L". It leases RAM, CPU, GPU and VRAM to AI "
			L"agents, so their work never takes the PC from you or crashes it. Mozilla Public License 2.0.";
		Label(about.c_str(), page, kAboutText);
		std::wstring link = std::wstring(L"<a href=\"") + kRepoUrl + L"\">github.com/thethiny/resource-lease-and-broker</a>";
		Make(WC_LINK, link.c_str(), WS_TABSTOP, page, kRepoLink);
		Button(L"Check for updates", page, kCheckUpdates);

		page = ui.pages[kPageLog];
		ui.log = Make(WC_LISTBOXW, L"", WS_VSCROLL | WS_BORDER | LBS_NOINTEGRALHEIGHT | LBS_NOSEL, page, kLog);
	}

	// Windows 11's own UI face (Segoe UI Variable) where it exists, else the system's message font (Segoe UI).
	HFONT UiFont(int points, int weight, bool display = false)
	{
		NONCLIENTMETRICSW metrics{ sizeof(metrics) };
		SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0, ui.dpi);
		LOGFONTW spec = metrics.lfMessageFont;
		spec.lfHeight = -MulDiv(points, ui.dpi, 72);
		spec.lfWeight = weight;
		spec.lfQuality = CLEARTYPE_QUALITY;
		const wchar_t* face = display ? L"Segoe UI Variable Display" : L"Segoe UI Variable Text";
		HDC screen = GetDC(nullptr);
		bool found = false;
		LOGFONTW probe{};
		wcscpy_s(probe.lfFaceName, face);
		probe.lfCharSet = DEFAULT_CHARSET;
		EnumFontFamiliesExW(screen, &probe, [](const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM found) -> int { *(bool*)found = true; return 0; }, (LPARAM)&found, 0);
		ReleaseDC(nullptr, screen);
		if (found)
			wcscpy_s(spec.lfFaceName, face);
		return CreateFontIndirectW(&spec);
	}

	void MakeFont()
	{
		for (HFONT* font : { &ui.font, &ui.panelName, &ui.panelValue, &ui.panelSmall, &ui.panelTitle })
			if (*font)
				DeleteObject(*font);
		ui.font = UiFont(9, FW_NORMAL);
		ui.panelName = UiFont(10, FW_SEMIBOLD);
		ui.panelValue = UiFont(10, FW_NORMAL);
		ui.panelSmall = UiFont(9, FW_NORMAL);
		ui.panelTitle = UiFont(15, FW_SEMIBOLD, true);
	}

	// The title bar in the state's colour (Windows 11; older Windows keeps its own).
	void ColourTitleBar(Availability availability)
	{
		static const COLORREF kBar[] = { RGB(0x25, 0x63, 0xEB), RGB(0xF5, 0x9E, 0x0B), RGB(0xDC, 0x26, 0x26), RGB(0x99, 0x1B, 0x1B) };
		COLORREF caption = kBar[(int)availability], text = RGB(0xFF, 0xFF, 0xFF);
		DwmSetWindowAttribute(ui.window, 35 /* DWMWA_CAPTION_COLOR */, &caption, sizeof(caption));
		DwmSetWindowAttribute(ui.window, 36 /* DWMWA_TEXT_COLOR */, &text, sizeof(text));
	}

	LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
	{
		switch (message)
		{
		case WM_CREATE:
			ui.window = window;
			ui.dpi = GetDpiForWindow(window);
			MakeFont();
			CreateControls();
			ShowPage(kPageLeases);
			return 0;
		case WM_SIZE:
			Layout();
			ui.broker->SetDialogVisible(wParam != SIZE_MINIMIZED);
			return 0;
		case WM_GETMINMAXINFO:
		{
			auto* info = (MINMAXINFO*)lParam;
			info->ptMinTrackSize = { S(1000), S(520) };	// room for the resource panel
			return 0;
		}
		case WM_DPICHANGED:
		{
			ui.dpi = HIWORD(wParam);
			MakeFont();
			EnumChildWindows(window, [](HWND child, LPARAM) -> BOOL { SendMessageW(child, WM_SETFONT, (WPARAM)ui.font, TRUE); return TRUE; }, 0);
			const RECT* suggested = (const RECT*)lParam;
			SetWindowPos(window, nullptr, suggested->left, suggested->top, suggested->right - suggested->left, suggested->bottom - suggested->top, SWP_NOZORDER | SWP_NOACTIVATE);
			return 0;
		}
		case WM_CTLCOLORSTATIC:
			SetBkMode((HDC)wParam, TRANSPARENT);
			return (LRESULT)GetSysColorBrush(COLOR_BTNFACE);
		case WM_TIMER:
			if (wParam == kRefreshTimer)
				Refresh();
			else if (wParam == kScreenshotTimer)
			{
				KillTimer(window, kScreenshotTimer);
				TakeScreenshots();
			}
			return 0;
		case WM_COMMAND:
			OnCommand(LOWORD(wParam), HIWORD(wParam));
			return 0;
		case WM_SHOWWINDOW:
			ui.broker->SetDialogVisible(wParam != FALSE);
			break;
		case WM_NOTIFY:
		{
			auto* header = (NMHDR*)lParam;
			if (header->code == LVN_ITEMCHANGED)
				UpdateActionButtons();
			if (header->idFrom == kRepoLink && (header->code == NM_CLICK || header->code == NM_RETURN))
				ShellExecuteW(nullptr, L"open", kRepoUrl, nullptr, nullptr, SW_SHOWNORMAL);
			if (header->idFrom == kTabs && header->code == TCN_SELCHANGE)
				ShowPage(TabCtrl_GetCurSel(ui.tabs));
			else if (header->idFrom == kWatch && header->code == LVN_ITEMCHANGED)
			{
				auto* change = (NMLISTVIEW*)lParam;
				if ((change->uNewState & LVIS_SELECTED) && !(change->uOldState & LVIS_SELECTED))
				{
					size_t index = (size_t)change->lParam;
					if (index < ui.view.config.watchList.size())
					{
						FillWatchFields(ui.view.config.watchList[index]);
						UpdatePreview();
					}
				}
			}
			return 0;
		}
		case WM_CLOSE:
			if (!ui.screenshots.empty())
				DestroyWindow(window);
			else
				CloseWindow();
			return 0;
		case kTrayMessage:
			switch (LOWORD(lParam))
			{
			case NIN_SELECT:
			case NIN_KEYSELECT:
			case WM_LBUTTONDBLCLK:
				ShowWindowFromTray();
				break;
			case WM_CONTEXTMENU:
				TrayMenu({ (short)LOWORD(wParam), (short)HIWORD(wParam) });	// version 4: the anchor point
				break;
			case NIN_BALLOONUSERCLICK:
				OfferUpdate();	// (it brings an open box forward instead)
				break;
			}
			return 0;
		case kUpdateChecked:
			UpdateChecked(wParam != 0, lParam != 0);
			return 0;
		case kUpdateApplied:
			UpdateApplied((std::wstring*)lParam);
			return 0;
		case kUpdateCheckDue:
			if (ui.modal == 0)	// not under an open box (the owner may be about to click Update now): next hour
				CheckForUpdates(false);
			return 0;
		case WM_DESTROY:
		{
			NOTIFYICONDATAW data{ sizeof(data) };
			data.hWnd = window;
			data.uID = kTrayId;
			Shell_NotifyIconW(NIM_DELETE, &data);
			ui.broker->SetDialogVisible(false);
			PostQuitMessage(0);
			return 0;
		}
		}
		if (message == WM_QUERYENDSESSION)
			return TRUE;
		if (message == WM_ENDSESSION && wParam)
		{
			ui.broker->Stop();	// writes the state now
			ExitProcess(0);	// a Restart Manager close may not end the process itself
		}
		if (message == ui.showMessage && message != 0)
		{
			ShowWindowFromTray();
			return 0;
		}
		if (message == ui.exitMessage && message != 0)
		{
			// An update installs over this copy: it saves and exits without asking, at once (see Ask).
			ui.exiting = true;
			DestroyWindow(window);
			return 0;
		}
		if (message == ui.taskbarCreated && message != 0 && ui.screenshots.empty())
		{
			UpdateTray(ui.trayAvailability, ui.trayCount, true);
			return 0;
		}
		return DefWindowProcW(window, message, wParam, lParam);
	}
}

void RunDialog(Broker& broker, const std::wstring& screenshotFolder, bool hidden)
{
	SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	INITCOMMONCONTROLSEX controls{ sizeof(controls), ICC_LISTVIEW_CLASSES | ICC_TAB_CLASSES | ICC_STANDARD_CLASSES | ICC_LINK_CLASS };
	InitCommonControlsEx(&controls);
	ui.broker = &broker;
	ui.screenshots = screenshotFolder;

	WNDCLASSW pageClass{};
	pageClass.lpfnWndProc = PageProc;
	pageClass.hInstance = GetModuleHandleW(nullptr);
	pageClass.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
	pageClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	pageClass.lpszClassName = L"AgentBrokerPage";
	RegisterClassW(&pageClass);

	WNDCLASSW panelClass{};
	panelClass.lpfnWndProc = PanelProc;
	panelClass.hInstance = GetModuleHandleW(nullptr);
	panelClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	panelClass.lpszClassName = L"AgentBrokerPanel";
	RegisterClassW(&panelClass);

	WNDCLASSW windowClass{};
	windowClass.lpfnWndProc = WindowProc;
	windowClass.hInstance = GetModuleHandleW(nullptr);
	windowClass.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
	windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	windowClass.hIcon = LoadIconW(windowClass.hInstance, MAKEINTRESOURCEW(kAppIcon));
	std::wstring className = BrokerWindowClass();
	windowClass.lpszClassName = className.c_str();
	RegisterClassW(&windowClass);

	HWND window = CreateWindowExW(WS_EX_CONTROLPARENT, className.c_str(), L"Agent Resource Broker", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
		CW_USEDEFAULT, CW_USEDEFAULT, 1100, 680, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
	RECT rect;
	GetWindowRect(window, &rect);
	// The default size, kept inside the screen's work area (a 1366x768 screen at 125 % is smaller than it).
	MONITORINFO monitor{ sizeof(monitor) };
	GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor);
	RECT area = monitor.rcWork;
	int width = (std::min)(S(1320), (int)(area.right - area.left)), height = (std::min)(S(720), (int)(area.bottom - area.top));
	int left = (std::max)((int)area.left, (std::min)((int)rect.left, (int)area.right - width));
	int top = (std::max)((int)area.top, (std::min)((int)rect.top, (int)area.bottom - height));
	SetWindowPos(window, nullptr, left, top, width, height, SWP_NOZORDER);
	ui.taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
	ui.showMessage = RegisterWindowMessageW(kShowMessageName);
	ui.exitMessage = RegisterWindowMessageW(kExitMessageName);
	if (ui.screenshots.empty())
		UpdateTray(Availability::Free, 0, true);
	if (!ui.screenshots.empty())
		ShowWindow(window, SW_SHOWNOACTIVATE);
	else if (!hidden)
	{
		ShowWindow(window, SW_SHOW);
		SetForegroundWindow(window);	// (started by an installer: it allowed this, so the window comes to the front)
	}
	ui.broker->SetDialogVisible(IsWindowVisible(window) != FALSE);
	Refresh();
	SetTimer(window, kRefreshTimer, 2000, nullptr);
	// Automatic update checks: a minute after starting (not at logon's busiest moment), then daily, while the owner's
	// reminder says so. Not in the tests.
	if (ui.screenshots.empty() && !broker.GetOptions().test)
	{
		Updater::CleanUp();
		std::thread([window]
		{
			Sleep(60 * 1000);
			for (;;)
			{
				// Asked every hour, answered by the wall clock (the owner's reminder, a day since the last check), so a
				// PC that slept through the day still checks when it wakes. The window starts it (one at a time).
				if (updater.Due())
					PostMessageW(window, kUpdateCheckDue, 0, 0);
				Sleep(3600 * 1000);
			}
		}).detach();
	}
	if (!ui.screenshots.empty())
		SetTimer(window, kScreenshotTimer, 8000, nullptr);

	MSG message;
	while (GetMessageW(&message, nullptr, 0, 0) > 0)
	{
		if (IsDialogMessageW(window, &message))
			continue;
		TranslateMessage(&message);
		DispatchMessageW(&message);
	}
	CoUninitialize();
	broker.Stop();
	ExitProcess(0);
}
