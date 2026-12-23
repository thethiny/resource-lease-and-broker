#include "Dialog.h"
#include "Broker.h"
#include "../Core/Format.h"
#include "../Core/GameMode.h"
#include "../Core/Pattern.h"
#include "../Platform/WinSystem.h"
#include "../Resources.h"
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <wincodec.h>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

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
	};

	enum Page { kPageLeases, kPageNotices, kPageWatch, kPageProcesses, kPageLimits, kPageLog, kPageCount };
	const wchar_t* const kPageNames[kPageCount] = { L"Leases", L"Notices", L"Watch list", L"Processes", L"Limits", L"Log" };

	constexpr UINT_PTR kRefreshTimer = 1;
	constexpr UINT_PTR kScreenshotTimer = 2;

	// Tray
	constexpr UINT kTrayMessage = WM_APP + 1;
	constexpr UINT kTrayId = 1;
	enum : int { kTrayOpen = 1000, kTrayAutostart, kTrayStop };
	const wchar_t* const kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
	const wchar_t* const kRunValue = L"AgentResourceBroker";
	const wchar_t* const kShowMessageName = L"AgentResourceBroker.Show";
	constexpr int kLimitColumns = 5;	// medium from, big from, free after small / medium / big

	struct Ui
	{
		Broker*			broker = nullptr;
		HWND			window = nullptr;
		HWND			tabs = nullptr, gameLine = nullptr, machineLine = nullptr, gameButton = nullptr;
		HWND			pages[kPageCount] = {};
		HFONT			font = nullptr;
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
		bool			trayShown = false;	// what the tray icon shows now
		Availability	trayAvailability = Availability::Free;
		size_t			trayCount = 0;
		ULONGLONG		trayRetryAt = 0;	// a failed add waits this long before the next try
	};

	Ui ui;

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
					MessageBoxW(ui.window, (L"The " + W(ResourceName(r)) + L" row has a value that isn't a number.").c_str(), L"Limits", MB_ICONWARNING);
					return;
				}
				values[c] *= UnitOf(r);
			}
			if (values[1] < values[0])
			{
				MessageBoxW(ui.window, (L"For " + W(ResourceName(r)) + L", \"big from\" can't be below \"medium from\".").c_str(), L"Limits", MB_ICONWARNING);
				return;
			}
			config.limits[r] = { values[0], values[1], { values[2], values[3], values[4] } };
		}
		double leases = 0, big = 0;
		if (!ParseNumber(Text(ui.familyLeases), leases) || !ParseNumber(Text(ui.familyBig), big) || leases < 1)
		{
			MessageBoxW(ui.window, L"The family limits must be whole numbers, at least 1 lease.", L"Limits", MB_ICONWARNING);
			return;
		}
		config.familyMaxLeases = (int)leases;
		config.familyMaxBig = (int)big;
		config.expected = Split(Text(ui.expected));
		ApplyConfig(config);
		ui.limitsEdited = false;
	}

	void Refresh();

	// The tray icon: the cube with the badge for how free the PC is (LeaseBook judges it), and in its tooltip that
	// state and how many things wait for the owner.
	void UpdateTray(Availability availability, size_t count, bool add)
	{
		if (!add && ui.trayShown && availability == ui.trayAvailability && count == ui.trayCount)
			return;
		if (!add && !ui.trayShown && GetTickCount64() < ui.trayRetryAt)
			return;
		static const int kIcons[] = { kAppIcon, kIconInUse, kIconFull, kIconLow };
		NOTIFYICONDATAW data{ sizeof(data) };
		data.hWnd = ui.window;
		data.uID = kTrayId;
		data.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE | NIF_SHOWTIP;
		data.uCallbackMessage = kTrayMessage;
		data.hIcon = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(kIcons[(int)availability]), IMAGE_ICON,
			GetSystemMetricsForDpi(SM_CXSMICON, GetDpiForSystem()), GetSystemMetricsForDpi(SM_CYSMICON, GetDpiForSystem()), 0);
		std::wstring tip = L"Agent Resource Broker: " + W(AvailabilityText(availability))
			+ (count ? L" (" + std::to_wstring(count) + L" waiting for you)" : std::wstring());
		wcsncpy_s(data.szTip, tip.c_str(), _TRUNCATE);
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
	}

	void ShowWindowFromTray()
	{
		ShowWindow(ui.window, IsIconic(ui.window) ? SW_RESTORE : SW_SHOW);
		SetForegroundWindow(ui.window);
		ui.broker->SetDialogVisible(true);
		Refresh();
	}

	void StopBroker()
	{
		if (MessageBoxW(ui.window, L"Stop the broker? Agents can't get leases until it runs again. Leases are kept and picked up when it starts.",
			L"Agent Resource Broker", MB_YESNO | MB_ICONQUESTION) == IDYES)
			DestroyWindow(ui.window);
	}

	void TrayMenu(POINT at)
	{
		HMENU menu = CreatePopupMenu();
		AppendMenuW(menu, MF_STRING, kTrayOpen, L"Open");
		AppendMenuW(menu, MF_STRING | (StartsWithWindows() ? MF_CHECKED : 0), kTrayAutostart, L"Start with Windows");
		AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
		AppendMenuW(menu, MF_STRING, kTrayStop, L"Stop the broker");
		SetMenuDefaultItem(menu, kTrayOpen, FALSE);
		SetForegroundWindow(ui.window);	// so the menu closes when the owner clicks elsewhere
		int chosen = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, at.x, at.y, 0, ui.window, nullptr);
		PostMessageW(ui.window, WM_NULL, 0, 0);	// the documented fix for a tray menu that won't close the second time
		DestroyMenu(menu);
		if (chosen == kTrayOpen)
			ShowWindowFromTray();
		else if (chosen == kTrayAutostart && !SetStartWithWindows(!StartsWithWindows()))
			MessageBoxW(ui.window, L"Couldn't change \"Start with Windows\".", L"Agent Resource Broker", MB_OK | MB_ICONWARNING);
		else if (chosen == kTrayStop)
			StopBroker();
	}

	void Refresh()
	{
		ui.view = ui.broker->View();
		const BookView& view = ui.view;

		size_t waiting = view.notices.size() + view.queue.size();
		if (ui.screenshots.empty())
			UpdateTray(view.availability, waiting, false);
		// Hidden in the tray: only the icon needs to be current.
		if ((!IsWindowVisible(ui.window) || IsIconic(ui.window)) && ui.screenshots.empty())
			return;

		std::wstring title = L"Agent Resource Broker";
		if (waiting)
			title += L" (" + std::to_wstring(waiting) + L")";
		SetWindowTextW(ui.window, title.c_str());
		SetWindowTextW(ui.gameLine, W(view.gameLine).c_str());
		SetWindowTextW(ui.machineLine, W(view.machineLine).c_str());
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
		}
	}

	void Layout()
	{
		RECT client;
		GetClientRect(ui.window, &client);
		int width = client.right, height = client.bottom, pad = S(8), button = S(28);
		int buttonWidth = S(170);
		Place(ui.gameLine, pad, pad, width - buttonWidth - 3 * pad, S(20));
		Place(ui.machineLine, pad, pad + S(22), width - buttonWidth - 3 * pad, S(20));
		Place(ui.gameButton, width - buttonWidth - pad, pad + S(6), buttonWidth, button);
		int top = pad + S(48);
		Place(ui.tabs, pad, top, width - 2 * pad, height - top - pad);
		RECT area = { 0, 0, width - 2 * pad, height - top - pad };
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
				if (MessageBoxW(ui.window, question.c_str(), L"End work", MB_YESNO | MB_ICONWARNING) == IDYES)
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
				MessageBoxW(ui.window, L"Give the entry a name and at least one pattern, e.g. MyGame and MyGame*.", L"Watch list", MB_ICONWARNING);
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
			if (MessageBoxW(ui.window, question.c_str(), L"Watch list", MB_YESNO | MB_ICONQUESTION) != IDYES)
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
			SetBkMode((HDC)wParam, TRANSPARENT);
			return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
		}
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

		page = ui.pages[kPageLog];
		ui.log = Make(WC_LISTBOXW, L"", WS_VSCROLL | WS_BORDER | LBS_NOINTEGRALHEIGHT | LBS_NOSEL, page, kLog);
	}

	void MakeFont()
	{
		NONCLIENTMETRICSW metrics{ sizeof(metrics) };
		SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0, ui.dpi);
		if (ui.font)
			DeleteObject(ui.font);
		ui.font = CreateFontIndirectW(&metrics.lfMessageFont);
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
			info->ptMinTrackSize = { S(760), S(480) };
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
			// The broker keeps running in the tray; its menu stops it.
			if (!ui.screenshots.empty())
				DestroyWindow(window);
			else
			{
				ShowWindow(window, SW_HIDE);
				ui.broker->SetDialogVisible(false);
			}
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
			}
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
		if (message == ui.taskbarCreated && message != 0 && ui.screenshots.empty())
		{
			UpdateTray(ui.trayAvailability, ui.trayCount, true);
			return 0;
		}
		return DefWindowProcW(window, message, wParam, lParam);
	}
}

static std::wstring RunCommand()
{
	wchar_t exe[MAX_PATH * 2] = {};
	GetModuleFileNameW(nullptr, exe, MAX_PATH * 2);
	return L"\"" + std::wstring(exe) + L"\" --hidden";
}

bool StartsWithWindows()
{
	// Ticked only when the entry starts this exe: one left by a copy elsewhere is changed by ticking it again.
	wchar_t value[MAX_PATH * 2] = {};
	DWORD size = sizeof(value);
	return RegGetValueW(HKEY_CURRENT_USER, kRunKey, kRunValue, RRF_RT_REG_SZ, nullptr, value, &size) == ERROR_SUCCESS
		&& _wcsicmp(value, RunCommand().c_str()) == 0;
}

bool ShowRunningBroker()
{
	HWND other = FindWindowW(L"AgentBrokerWindow", nullptr);
	return other && PostMessageW(other, RegisterWindowMessageW(kShowMessageName), 0, 0);
}

bool SetStartWithWindows(bool on)
{
	HKEY key = nullptr;
	if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &key) != ERROR_SUCCESS)
		return false;
	LSTATUS status;
	if (on)
	{
		std::wstring command = RunCommand();
		status = RegSetValueExW(key, kRunValue, 0, REG_SZ, (const BYTE*)command.c_str(), (DWORD)((command.size() + 1) * sizeof(wchar_t)));
	}
	else
	{
		status = RegDeleteValueW(key, kRunValue);
		if (status == ERROR_FILE_NOT_FOUND)
			status = ERROR_SUCCESS;
	}
	RegCloseKey(key);
	return status == ERROR_SUCCESS;
}

void RunDialog(Broker& broker, const std::wstring& screenshotFolder, bool hidden)
{
	SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
	CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
	INITCOMMONCONTROLSEX controls{ sizeof(controls), ICC_LISTVIEW_CLASSES | ICC_TAB_CLASSES | ICC_STANDARD_CLASSES };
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

	WNDCLASSW windowClass{};
	windowClass.lpfnWndProc = WindowProc;
	windowClass.hInstance = GetModuleHandleW(nullptr);
	windowClass.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
	windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
	windowClass.hIcon = LoadIconW(windowClass.hInstance, MAKEINTRESOURCEW(kAppIcon));
	windowClass.lpszClassName = L"AgentBrokerWindow";
	RegisterClassW(&windowClass);

	HWND window = CreateWindowExW(WS_EX_CONTROLPARENT, L"AgentBrokerWindow", L"Agent Resource Broker", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
		CW_USEDEFAULT, CW_USEDEFAULT, 1100, 680, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
	RECT rect;
	GetWindowRect(window, &rect);
	SetWindowPos(window, nullptr, rect.left, rect.top, S(1180), S(700), SWP_NOZORDER);
	ui.taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
	ui.showMessage = RegisterWindowMessageW(kShowMessageName);
	if (ui.screenshots.empty())
		UpdateTray(Availability::Free, 0, true);
	if (!ui.screenshots.empty())
		ShowWindow(window, SW_SHOWNOACTIVATE);
	else if (!hidden)
		ShowWindow(window, SW_SHOW);
	ui.broker->SetDialogVisible(IsWindowVisible(window) != FALSE);
	Refresh();
	SetTimer(window, kRefreshTimer, 2000, nullptr);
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
