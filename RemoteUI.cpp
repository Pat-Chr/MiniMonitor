#include "RemoteUI.h"
#include "RemoteTransport.h"
#include "readconfig.h"

#include <algorithm>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace
{
	constexpr int maxProfiles = 16;
	constexpr int serverEnabledId = 2001;
	constexpr int serverPortId = 2002;
	constexpr int serverPasswordId = 2003;
	constexpr int serverSaveId = 2004;
	constexpr int fingerprintId = 2005;
	constexpr int clientEnabledId = 2006;
	constexpr int clientSaveId = 2007;
	constexpr int profileListId = 2008;
	constexpr int hostId = 2009;
	constexpr int portId = 2010;
	constexpr int passwordId = 2011;
	constexpr int profileSaveId = 2012;
	constexpr int profileDeleteId = 2013;
	constexpr int connectId = 2014;
	constexpr int closeId = 2015;
	constexpr wchar_t stateProperty[] = L"MiniMonitorRemoteState";

	struct Profile
	{
		std::wstring host;
		unsigned short port = 0;
		std::wstring protectedPassword;
		std::wstring fingerprint;
	};

	struct WindowState
	{
		int slot = 0;
		unsigned long long id = 0;
		Profile profile;
		std::wstring password;
		std::mutex mutex;
		RemoteDisplay display;
		std::wstring pendingFingerprint;
		std::wstring pendingError;
		bool retryScheduled = false;
		std::chrono::steady_clock::time_point retryAt{};
		bool savePosition = true;
		Remote::Client client;
		std::thread worker;

		~WindowState()
		{
			if (!password.empty())
				SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
		}
	};

	HWND mainWindow = nullptr;
	HWND settingsWindow = nullptr;
	Remote::Server server;
	std::wstring serverFingerprint;
	bool clientEnabled = false;
	bool remoteConfigReady = false;
	unsigned long long nextWindowId = 0;
	std::map<int, Profile> profiles;
	std::map<HWND, std::unique_ptr<WindowState>> windows;

	std::wstring LegacyConfigPath()
	{
		std::wstring path = GetConfigFilePath();
		const size_t separator = path.find_last_of(L"\\/");
		return (separator == std::wstring::npos ? L"" : path.substr(0, separator + 1)) + L"remote.ini";
	}

	bool MigrateRemoteConfig(std::wstring& error)
	{
		const std::wstring source = LegacyConfigPath();
		const std::wstring destination = GetConfigFilePath();
		const DWORD attributes = GetFileAttributesW(source.c_str());
		if (attributes == INVALID_FILE_ATTRIBUTES) {
			if (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND) return true;
			error = L"Could not access remote.ini. LAN monitoring is disabled.";
			return false;
		}
		HANDLE file = CreateFileW(source.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE) {
			error = L"Could not read remote.ini. LAN monitoring is disabled.";
			return false;
		}
		LARGE_INTEGER size{};
		const bool sizeOk = GetFileSizeEx(file, &size) != FALSE;
		CloseHandle(file);
		if (!sizeOk || (attributes & FILE_ATTRIBUTE_DIRECTORY)) {
			error = L"Invalid remote.ini. LAN monitoring is disabled.";
			return false;
		}
		{
			std::vector<wchar_t> sections(32768), names(32768), value(32768), existing(32768);
			const DWORD sectionLength = GetPrivateProfileSectionNamesW(sections.data(), static_cast<DWORD>(sections.size()), source.c_str());
			if (sectionLength >= sections.size() - 2 || (sectionLength == 0 && size.QuadPart != 0)) {
				error = L"Could not read all sections from remote.ini. The original file was retained.";
				return false;
			}
			for (const wchar_t* section = sections.data(); *section; section += wcslen(section) + 1) {
				const DWORD namesLength = GetPrivateProfileStringW(section, nullptr, L"", names.data(), static_cast<DWORD>(names.size()), source.c_str());
				if (namesLength >= names.size() - 2) {
					error = L"Too many entries in remote.ini. The original file was retained.";
					return false;
				}
				for (const wchar_t* name = names.data(); *name; name += wcslen(name) + 1) {
					const DWORD length = GetPrivateProfileStringW(section, name, L"", value.data(), static_cast<DWORD>(value.size()), source.c_str());
					const DWORD previousLength = GetPrivateProfileStringW(section, name, L"\x01", existing.data(), static_cast<DWORD>(existing.size()), destination.c_str());
					if (length >= value.size() - 1 || previousLength >= existing.size() - 1 ||
						(wcscmp(existing.data(), L"\x01") != 0 && wcscmp(existing.data(), value.data()) != 0) ||
						!WritePrivateProfileStringW(section, name, value.data(), destination.c_str())) {
						error = L"Could not safely merge remote.ini into config.txt. The original file was retained.";
						return false;
					}
					GetPrivateProfileStringW(section, name, L"\x01", existing.data(), static_cast<DWORD>(existing.size()), destination.c_str());
					if (wcscmp(existing.data(), value.data()) != 0) {
						error = L"Could not verify the migrated LAN configuration. The original file was retained.";
						return false;
					}
				}
			}
			}
			if (!DeleteFileW(source.c_str())) {
			error = L"LAN settings were copied to config.txt, but remote.ini could not be removed.";
			return false;
		}
		return true;
	}

	std::wstring ReadValue(const std::wstring& section, const wchar_t* key, const wchar_t* fallback = L"")
	{
		wchar_t value[4096]{};
		GetPrivateProfileStringW(section.c_str(), key, fallback, value, _countof(value), GetConfigFilePath().c_str());
		return value;
	}

	bool WriteValue(const std::wstring& section, const wchar_t* key, const std::wstring& value)
	{
		return WritePrivateProfileStringW(section.c_str(), key, value.c_str(), GetConfigFilePath().c_str()) != FALSE;
	}

	std::wstring Section(int slot)
	{
		return L"Client" + std::to_wstring(slot);
	}

	bool ParsePort(const std::wstring& text, unsigned short& port)
	{
		if (text.empty() || text.size() > 5 ||
			!std::all_of(text.begin(), text.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; }))
			return false;
		const unsigned long value = wcstoul(text.c_str(), nullptr, 10);
		if (value == 0 || value > 65535)
			return false;
		port = static_cast<unsigned short>(value);
		return true;
	}

	std::wstring ControlText(HWND window, int id)
	{
		HWND control = GetDlgItem(window, id);
		const int length = GetWindowTextLengthW(control);
		std::vector<wchar_t> text(static_cast<size_t>(length) + 1);
		GetWindowTextW(control, text.data(), static_cast<int>(text.size()));
		return text.data();
	}

	void ShowError(HWND owner, const std::wstring& message)
	{
		MessageBoxW(owner, message.c_str(), L"LAN Monitoring", MB_OK | MB_ICONERROR);
	}

	void CloseAllWindows()
	{
		while (!windows.empty())
			DestroyWindow(windows.begin()->first);
	}

	void StopWindow(WindowState& state)
	{
		state.client.Stop();
		if (state.worker.joinable())
			state.worker.join();
		if (!state.password.empty())
			SecureZeroMemory(state.password.data(), state.password.size() * sizeof(wchar_t));
	}

	void ScheduleRetry(WindowState& state, const std::wstring& error)
	{
		state.display.connected = false;
		state.display.status = L"Retry in 5s";
		state.retryAt = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		state.retryScheduled = true;
		const std::wstring message = L"MiniMonitor remote " + state.profile.host + L": " + error + L"\n";
		OutputDebugStringW(message.c_str());
	}

	bool RestoreRemotePosition(HWND window, int slot)
	{
		const std::wstring saved = ReadValue(Section(slot), L"Position");
		if (saved.empty()) return true;
		LONG x = 0, y = 0;
		wchar_t extra = 0;
		if (swscanf_s(saved.c_str(), L"%ld,%ld%c", &x, &y, &extra, 1u) != 2) {
			OutputDebugStringW(L"MiniMonitor: invalid remote window position.\n");
			return true;
		}
		POINT position{ x, y };
		HMONITOR monitor = MonitorFromPoint(position, MONITOR_DEFAULTTONULL);
		MONITORINFO info{};
		info.cbSize = sizeof(info);
		if (!monitor) return true;
		if (!GetMonitorInfoW(monitor, &info))
			return false;
		// The initial window size differs from its rendered size; only constrain the saved anchor.
		x = (std::max)(info.rcWork.left, (std::min)(x, info.rcWork.right - 1));
		y = (std::max)(info.rcWork.top, (std::min)(y, info.rcWork.bottom - 1));
		return SetWindowPos(window, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE) != FALSE;
	}

	std::wstring SavePosition(HWND window, const WindowState& state)
	{
		if (!state.savePosition) return L"";
		RECT rect{};
		if (!GetWindowRect(window, &rect))
			return L"Could not read the remote window position.";
		const std::wstring position = std::to_wstring(rect.left) + L"," + std::to_wstring(rect.top);
		const std::wstring section = Section(state.slot);
		if (ReadValue(section, L"Position") != position && !WriteValue(section, L"Position", position))
			return L"Could not save the remote window position to config.txt.";
		return L"";
	}

	void RunClient(WindowState& state)
	{
		if (state.worker.joinable())
			state.worker.join();
		state.worker = std::thread([&state]() {
			std::wstring actualFingerprint, computerName, error;
			if (!state.client.Connect(state.profile.host, state.profile.port, state.password,
				state.profile.fingerprint, actualFingerprint, computerName, error)) {
				std::lock_guard<std::mutex> lock(state.mutex);
				if (state.profile.fingerprint.empty() && !actualFingerprint.empty()) {
					state.pendingFingerprint = actualFingerprint;
					state.display.status = L"Verify server";
				}
				else if (!state.profile.fingerprint.empty() && !actualFingerprint.empty() &&
					actualFingerprint != state.profile.fingerprint) {
					state.pendingError = error.empty() ? L"Server security code does not match the saved code." : error;
					state.display.status = L"Security code changed";
				}
				else {
					ScheduleRetry(state, error.empty() ? L"Could not connect to the server." : error);
				}
				return;
			}
			{
				std::lock_guard<std::mutex> lock(state.mutex);
				state.display.computerName = computerName;
				state.display.status = L"Waiting for data";
			}
			Remote::Metrics metrics;
			while (state.client.Read(metrics, error)) {
				std::lock_guard<std::mutex> lock(state.mutex);
				state.display.connected = true;
				state.display.cpu = metrics.cpu;
				state.display.gpu = metrics.gpu;
				state.display.ram = metrics.ram;
				state.display.vram = metrics.vram;
			}
			std::lock_guard<std::mutex> lock(state.mutex);
			ScheduleRetry(state, error.empty() ? L"Connection closed." : error);
		});
	}

	bool OpenProfile(int slot, HWND owner)
	{
		auto profile = profiles.find(slot);
		if (profile == profiles.end())
			return false;
		for (const auto& entry : windows) {
			if (entry.second->slot == slot) {
				ShowWindow(entry.first, SW_SHOWNOACTIVATE);
				return true;
			}
		}
		auto state = std::make_unique<WindowState>();
		state->slot = slot;
		state->id = ++nextWindowId;
		state->profile = profile->second;
		std::wstring error;
		if (!Remote::UnprotectPassword(state->profile.protectedPassword, state->password, error)) {
			ShowError(owner, error.empty() ? L"Could not decrypt the saved client password." : error);
			return false;
		}
		state->display.computerName = state->profile.host;
		state->display.status = L"Connecting";
		HWND window = CreateRemoteMonitorWindow(state.get());
		if (!window) {
			ShowError(owner, L"Could not create the remote monitor window.");
			return false;
		}
		WindowState* rawState = state.get();
		windows.emplace(window, std::move(state));
		const bool positionRestored = RestoreRemotePosition(window, slot);
		RunClient(*rawState);
		if (!positionRestored)
			ShowError(owner, L"Could not restore a remote window position.");
		return true;
	}

	void UpdateProfileList(HWND window)
	{
		HWND list = GetDlgItem(window, profileListId);
		SendMessageW(list, LB_RESETCONTENT, 0, 0);
		for (const auto& entry : profiles) {
			const std::wstring label = entry.second.host + L":" + std::to_wstring(entry.second.port);
			const LRESULT index = SendMessageW(list, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
			if (index >= 0)
				SendMessageW(list, LB_SETITEMDATA, index, entry.first);
		}
	}

	int SelectedSlot(HWND window)
	{
		HWND list = GetDlgItem(window, profileListId);
		const LRESULT index = SendMessageW(list, LB_GETCURSEL, 0, 0);
		return index == LB_ERR ? -1 : static_cast<int>(SendMessageW(list, LB_GETITEMDATA, index, 0));
	}

	void CloseProfile(int slot, bool savePosition = true)
	{
		for (auto it = windows.begin(); it != windows.end(); ++it) {
			if (it->second->slot == slot) {
				it->second->savePosition = savePosition;
				DestroyWindow(it->first);
				return;
			}
		}
	}

	bool SaveProfile(HWND window)
	{
		std::wstring host = ControlText(window, hostId);
		std::wstring password = ControlText(window, passwordId);
		unsigned short port = 0;
		if (host.empty() || host.size() > 255 || host.find_first_of(L"\r\n\t ") != std::wstring::npos ||
			!ParsePort(ControlText(window, portId), port) || password.empty()) {
			ShowError(window, L"Enter a host name or IP address, a port from 1 to 65535, and a password.");
			return false;
		}
		int slot = SelectedSlot(window);
		if (slot < 0) {
			for (slot = 0; slot < maxProfiles && profiles.count(slot); ++slot) {}
			if (slot == maxProfiles) {
				ShowError(window, L"The maximum number of remote computers has been reached.");
				return false;
			}
		}
		Profile profile;
		profile.host = host;
		profile.port = port;
		const auto old = profiles.find(slot);
		if (old != profiles.end() && old->second.host == host && old->second.port == port)
			profile.fingerprint = old->second.fingerprint;
		std::wstring error;
		const bool protectedOk = Remote::ProtectPassword(password, profile.protectedPassword, error);
		SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
		if (!protectedOk) {
			ShowError(window, error.empty() ? L"Could not protect the password." : error);
			return false;
		}
		const std::wstring section = Section(slot);
		if (!WriteValue(section, L"Host", profile.host) ||
			!WriteValue(section, L"Port", std::to_wstring(port)) ||
			!WriteValue(section, L"Password", profile.protectedPassword) ||
			!WriteValue(section, L"Fingerprint", profile.fingerprint)) {
			ShowError(window, L"Could not save the remote profile. Check write access to config.txt.");
			return false;
		}
		CloseProfile(slot);
		profiles[slot] = std::move(profile);
		UpdateProfileList(window);
		SetDlgItemTextW(window, hostId, L"");
		SetDlgItemTextW(window, portId, L"5000");
		SetDlgItemTextW(window, passwordId, L"");
		if (clientEnabled)
			OpenProfile(slot, window);
		return true;
	}

	bool SaveServer(HWND window)
	{
		const bool enabled = IsDlgButtonChecked(window, serverEnabledId) == BST_CHECKED;
		unsigned short port = 0;
		std::wstring password = ControlText(window, serverPasswordId);
		std::wstring encrypted, error;
		if (enabled && !ParsePort(ControlText(window, serverPortId), port)) {
			ShowError(window, L"Enter a server port from 1 to 65535.");
			return false;
		}
		if (enabled && password.empty()) {
			encrypted = ReadValue(L"Server", L"Password");
			if (encrypted.empty() || !Remote::UnprotectPassword(encrypted, password, error) || password.empty()) {
				ShowError(window, error.empty() ? L"Enter a server password." : error);
				return false;
			}
		}
		else if (enabled && !Remote::ProtectPassword(password, encrypted, error)) {
			SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
			ShowError(window, error.empty() ? L"Could not protect the server password." : error);
			return false;
		}
		server.Stop();
		serverFingerprint.clear();
		if (enabled && !server.Start(port, password, serverFingerprint, error)) {
			SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
			WriteValue(L"Server", L"Enabled", L"false");
			CheckDlgButton(window, serverEnabledId, BST_UNCHECKED);
			ShowError(window, error.empty() ? L"Could not start the LAN server." : error);
			return false;
		}
		if (!password.empty())
			SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
		if (!WriteValue(L"Server", L"Enabled", L"false") ||
			(enabled && (!WriteValue(L"Server", L"Port", std::to_wstring(port)) ||
				!WriteValue(L"Server", L"Password", encrypted))) ||
			!WriteValue(L"Server", L"Enabled", enabled ? L"true" : L"false")) {
			server.Stop();
			serverFingerprint.clear();
			ShowError(window, L"Could not save the server settings. The server has been stopped.");
			return false;
		}
		SetDlgItemTextW(window, fingerprintId, serverFingerprint.empty() ? L"Server is off" : serverFingerprint.c_str());
		SetDlgItemTextW(window, serverPasswordId, L"");
		return true;
	}

	void AddControl(HWND window, const wchar_t* type, const wchar_t* text, DWORD style,
		int x, int y, int width, int height, int id)
	{
		CreateWindowW(type, text, WS_CHILD | WS_VISIBLE | style, x, y, width, height,
			window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
	}

	LRESULT CALLBACK SettingsProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
	{
	  static bool g_isDragging = false;
	  static POINT g_dragOffset = { 0, 0 };

	  switch (message) {
	  case WM_CREATE:
		AddControl(window, L"BUTTON", L"Enable server", BS_AUTOCHECKBOX, 15, 15, 150, 22, serverEnabledId);
		AddControl(window, L"STATIC", L"Port", 0, 15, 45, 80, 20, 0);
		AddControl(window, L"EDIT", L"5000", WS_BORDER | ES_AUTOHSCROLL, 110, 42, 100, 23, serverPortId);
		AddControl(window, L"STATIC", L"Password", 0, 225, 45, 75, 20, 0);
		AddControl(window, L"EDIT", L"", WS_BORDER | ES_PASSWORD | ES_AUTOHSCROLL, 305, 42, 180, 23, serverPasswordId);
		AddControl(window, L"BUTTON", L"Apply server", BS_OWNERDRAW, 495, 42, 100, 23, serverSaveId);
		AddControl(window, L"STATIC", L"Security code (blank password keeps the saved one):", 0, 15, 75, 400, 20, 0);
		AddControl(window, L"EDIT", L"Server is off", WS_BORDER | ES_READONLY | ES_AUTOHSCROLL, 15, 98, 580, 23, fingerprintId);
		AddControl(window, L"BUTTON", L"Enable client mode", BS_AUTOCHECKBOX, 15, 140, 180, 22, clientEnabledId);
		AddControl(window, L"BUTTON", L"Apply client mode", BS_OWNERDRAW, 200, 140, 140, 23, clientSaveId);
		AddControl(window, L"STATIC", L"Remote computers", 0, 15, 175, 180, 20, 0);
		AddControl(window, L"LISTBOX", L"", WS_BORDER | WS_VSCROLL | LBS_NOTIFY, 15, 198, 250, 140, profileListId);
		AddControl(window, L"STATIC", L"Host / IP", 0, 285, 198, 90, 20, 0);
		AddControl(window, L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL, 385, 195, 210, 23, hostId);
		AddControl(window, L"STATIC", L"Port", 0, 285, 229, 90, 20, 0);
		AddControl(window, L"EDIT", L"5000", WS_BORDER | ES_AUTOHSCROLL, 385, 226, 100, 23, portId);
		AddControl(window, L"STATIC", L"Password", 0, 285, 260, 90, 20, 0);
		AddControl(window, L"EDIT", L"", WS_BORDER | ES_PASSWORD | ES_AUTOHSCROLL, 385, 257, 210, 23, passwordId);
		AddControl(window, L"BUTTON", L"Add / update", BS_OWNERDRAW, 285, 295, 100, 25, profileSaveId);
		AddControl(window, L"BUTTON", L"Remove", BS_OWNERDRAW, 390, 295, 90, 25, profileDeleteId);
		AddControl(window, L"BUTTON", L"Open window", BS_OWNERDRAW, 485, 295, 110, 25, connectId);
		AddControl(window, L"STATIC", L"Select a computer to edit it; clear the selection to add another.", 0, 15, 350, 570, 20, 0);
		AddControl(window, L"BUTTON", L"New computer", BS_OWNERDRAW, 15, 380, 110, 25, 2016);
		AddControl(window, L"BUTTON", L"Close", BS_OWNERDRAW, 495, 380, 100, 25, closeId);
		SendDlgItemMessageW(window, serverPasswordId, EM_SETLIMITTEXT, 256, 0);
		SendDlgItemMessageW(window, passwordId, EM_SETLIMITTEXT, 256, 0);
		SendDlgItemMessageW(window, hostId, EM_SETLIMITTEXT, 255, 0);
		CheckDlgButton(window, serverEnabledId, serverFingerprint.empty() ? BST_UNCHECKED : BST_CHECKED);
		CheckDlgButton(window, clientEnabledId, clientEnabled ? BST_CHECKED : BST_UNCHECKED);
		SetDlgItemTextW(window, serverPortId, ReadValue(L"Server", L"Port", L"5000").c_str());
		SetDlgItemTextW(window, fingerprintId, serverFingerprint.empty() ? L"Server is off" : serverFingerprint.c_str());
		UpdateProfileList(window);
		return 0;

	  case WM_CTLCOLORSTATIC:
	  case WM_CTLCOLOREDIT:
	  case WM_CTLCOLORBTN:
	  case WM_CTLCOLORLISTBOX:
	  {
		HDC hdc = reinterpret_cast<HDC>(wParam);
		SetTextColor(hdc, RGB(0, 255, 0));
		SetBkColor(hdc, RGB(0, 0, 0));
		SetBkMode(hdc, TRANSPARENT);
		return reinterpret_cast<INT_PTR>(GetStockObject(BLACK_BRUSH));
	  }

	  case WM_DRAWITEM:
	  {
		auto* drawItem = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
		if (drawItem->CtlType != ODT_BUTTON)
		  break;

		FillRect(drawItem->hDC, &drawItem->rcItem, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
		FrameRect(drawItem->hDC, &drawItem->rcItem, static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));

		wchar_t buttonText[64] = {};
		GetWindowTextW(drawItem->hwndItem, buttonText, static_cast<int>(sizeof(buttonText) / sizeof(buttonText[0])));
		SetTextColor(drawItem->hDC, RGB(0, 255, 0));
		SetBkMode(drawItem->hDC, TRANSPARENT);
		DrawTextW(drawItem->hDC, buttonText, -1, &drawItem->rcItem, DT_CENTER | DT_VCENTER | DT_SINGLELINE);

		if (drawItem->itemState & ODS_FOCUS)
		{
		  RECT focusRect = drawItem->rcItem;
		  InflateRect(&focusRect, -4, -4);
		  DrawFocusRect(drawItem->hDC, &focusRect);
		}
		return TRUE;
	  }
		case WM_COMMAND:
			if (LOWORD(wParam) == profileListId && HIWORD(wParam) == LBN_SELCHANGE) {
				const int slot = SelectedSlot(window);
				auto entry = profiles.find(slot);
				if (entry != profiles.end()) {
					std::wstring password, error;
					if (!Remote::UnprotectPassword(entry->second.protectedPassword, password, error)) {
						ShowError(window, error.empty() ? L"Could not decrypt the password." : error);
						return 0;
					}
					SetDlgItemTextW(window, hostId, entry->second.host.c_str());
					SetDlgItemTextW(window, portId, std::to_wstring(entry->second.port).c_str());
					SetDlgItemTextW(window, passwordId, password.c_str());
					if (!password.empty()) SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
				}
				return 0;
			}
			if (HIWORD(wParam) != BN_CLICKED) break;
			switch (LOWORD(wParam)) {
			case serverSaveId: SaveServer(window); return 0;
			case clientSaveId: {
				const bool enabled = IsDlgButtonChecked(window, clientEnabledId) == BST_CHECKED;
				if (!WriteValue(L"Client", L"Enabled", enabled ? L"true" : L"false")) {
					ShowError(window, L"Could not save client mode. Check write access to config.txt.");
					return 0;
				}
				clientEnabled = enabled;
				if (!enabled) CloseAllWindows();
				else for (const auto& entry : profiles) OpenProfile(entry.first, window);
				return 0;
			}
			case profileSaveId: SaveProfile(window); return 0;
			case profileDeleteId: {
				const int slot = SelectedSlot(window);
				if (slot < 0) { ShowError(window, L"Select a remote computer first."); return 0; }
				if (!WritePrivateProfileStringW(Section(slot).c_str(), nullptr, nullptr, GetConfigFilePath().c_str())) {
					ShowError(window, L"Could not remove the remote profile."); return 0;
				}
				CloseProfile(slot, false);
				profiles.erase(slot);
				UpdateProfileList(window);
				SetDlgItemTextW(window, hostId, L"");
				SetDlgItemTextW(window, passwordId, L"");
				return 0;
			}
			case connectId: {
				const int slot = SelectedSlot(window);
				if (!clientEnabled) ShowError(window, L"Enable and apply client mode first.");
				else if (slot < 0) ShowError(window, L"Select a remote computer first.");
				else {
					CloseProfile(slot);
					OpenProfile(slot, window);
				}
				return 0;
			}
			case 2016:
				SendDlgItemMessageW(window, profileListId, LB_SETCURSEL, static_cast<WPARAM>(-1), 0);
				SetDlgItemTextW(window, hostId, L"");
				SetDlgItemTextW(window, portId, L"5000");
				SetDlgItemTextW(window, passwordId, L"");
				return 0;
					case closeId: DestroyWindow(window); return 0;
					}
					break;
				  case WM_CLOSE:
					DestroyWindow(window);
					return 0;
				  case WM_DESTROY:
					settingsWindow = nullptr;
					return 0;

				  case WM_NCLBUTTONDOWN:
					g_isDragging = true;
					RECT windowRect;
					GetWindowRect(window, &windowRect);
					g_dragOffset.x = LOWORD(lParam) - windowRect.left;
					g_dragOffset.y = HIWORD(lParam) - windowRect.top;
					return 0;

				  case WM_LBUTTONDOWN:
				  {
					POINT clickPoint = { LOWORD(lParam), HIWORD(lParam) };
					g_isDragging = true;
					RECT windowRect;
					GetWindowRect(window, &windowRect);
					POINT pt = { LOWORD(lParam), HIWORD(lParam) };
					ClientToScreen(window, &pt);
					g_dragOffset.x = pt.x - windowRect.left;
					g_dragOffset.y = pt.y - windowRect.top;
					return 0;
				  }

				  case WM_MOUSEMOVE:
					if (g_isDragging)
					{
					  POINT pt = { LOWORD(lParam), HIWORD(lParam) };
					  ClientToScreen(window, &pt);
					  int newX = pt.x - g_dragOffset.x;
					  int newY = pt.y - g_dragOffset.y;
					  RECT rc;
					  GetWindowRect(window, &rc);
					  int w = rc.right - rc.left;
					  int h = rc.bottom - rc.top;
					  MoveWindow(window, newX, newY, w, h, TRUE);
					}
					return 0;

				  case WM_LBUTTONUP:
					g_isDragging = false;
					return 0;
				  }
				  return DefWindowProcW(window, message, wParam, lParam);
				}
}

void OpenRemoteSettings(HWND owner)
{
	if (!remoteConfigReady) {
		ShowError(owner, L"LAN configuration is unavailable. Restart after resolving the configuration error.");
		return;
	}
	if (settingsWindow && IsWindow(settingsWindow)) {
		SetForegroundWindow(settingsWindow);
		return;
	}
	static bool classRegistered = false;

	if (!classRegistered)
	{
		WNDCLASSW windowClass = {};
		windowClass.hInstance = GetModuleHandleW(nullptr);
		windowClass.lpfnWndProc = SettingsProc;
		windowClass.lpszClassName = L"MiniMonitorRemoteSettings";
		windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
		windowClass.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));

		RegisterClassW(&windowClass);
		classRegistered = true;
	}

	POINT cursorPosition;
	GetCursorPos(&cursorPosition);

	HMONITOR monitor = MonitorFromPoint(cursorPosition, MONITOR_DEFAULTTONEAREST);
	MONITORINFO monitorInfo = {};
	monitorInfo.cbSize = sizeof(monitorInfo);

	int screenWidth = GetSystemMetrics(SM_CXSCREEN);
	int screenHeight = GetSystemMetrics(SM_CYSCREEN);

	const int windowWidth = 625;
	const int windowHeight = 455;

	int x = cursorPosition.x;
	int y = cursorPosition.y;

	RECT workArea = { 0, 0, screenWidth, screenHeight };
	if (GetMonitorInfoW(monitor, &monitorInfo))
	{
		workArea = monitorInfo.rcWork;
	}

	constexpr int margin = 10;
	const int minX = workArea.left + margin;
	const int minY = workArea.top + margin;
	const int maxX = workArea.right - windowWidth - margin;
	const int maxY = workArea.bottom - windowHeight - margin;
	x = min(max(x, minX), max(minX, maxX));
	y = min(max(y, minY), max(minY, maxY));

	settingsWindow = CreateWindowExW(
		0,
		L"MiniMonitorRemoteSettings",
		L"",
		WS_POPUP | WS_BORDER,
		x,
		y,
		windowWidth,
		windowHeight,
		owner,
		nullptr,
		GetModuleHandleW(nullptr),
		nullptr);

	if (settingsWindow != nullptr)
	{
		ShowWindow(settingsWindow, SW_SHOW);
		UpdateWindow(settingsWindow);
	}
}

void StartRemoteMonitoring(HWND window)
{
	mainWindow = window;
	std::wstring migrationError;
	remoteConfigReady = MigrateRemoteConfig(migrationError);
	if (!remoteConfigReady) {
		ShowError(window, migrationError);
		return;
	}
	for (int slot = 0; slot < maxProfiles; ++slot) {
		Profile profile;
		const std::wstring section = Section(slot);
		profile.host = ReadValue(section, L"Host");
		profile.protectedPassword = ReadValue(section, L"Password");
		profile.fingerprint = ReadValue(section, L"Fingerprint");
		if (profile.host.empty()) continue;
		if (!ParsePort(ReadValue(section, L"Port"), profile.port) || profile.protectedPassword.empty()) {
			ShowError(window, L"A saved remote profile is invalid: " + section);
			continue;
		}
		profiles.emplace(slot, std::move(profile));
	}
	if (ReadValue(L"Server", L"Enabled") == L"true") {
		unsigned short port = 0;
		std::wstring password, error;
		if (!ParsePort(ReadValue(L"Server", L"Port"), port) ||
			!Remote::UnprotectPassword(ReadValue(L"Server", L"Password"), password, error) ||
			password.empty() || !server.Start(port, password, serverFingerprint, error))
			ShowError(window, error.empty() ? L"Could not start the saved LAN server configuration." : error);
		if (!password.empty()) SecureZeroMemory(password.data(), password.size() * sizeof(wchar_t));
	}
	clientEnabled = ReadValue(L"Client", L"Enabled") == L"true";
	if (clientEnabled)
		for (const auto& entry : profiles) OpenProfile(entry.first, window);
}

void StopRemoteMonitoring()
{
	if (settingsWindow && IsWindow(settingsWindow)) DestroyWindow(settingsWindow);
	CloseAllWindows();
	server.Stop();
	mainWindow = nullptr;
}

bool ResetRemoteMonitoring()
{
	HWND owner = mainWindow;
	StopRemoteMonitoring();
	profiles.clear();
	clientEnabled = false;
	serverFingerprint.clear();
	mainWindow = owner;
	if (!DeleteFileW(LegacyConfigPath().c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND)
		return false;
	remoteConfigReady = true;
	return true;
}

void UpdateRemoteMonitoring(float cpu, float gpu, float ram, float vram)
{
	server.Update({ cpu, gpu, ram, vram });
	const std::wstring serverError = server.TakeError();
	if (!serverError.empty()) {
		server.Stop();
		serverFingerprint.clear();
		if (settingsWindow && IsWindow(settingsWindow)) {
			CheckDlgButton(settingsWindow, serverEnabledId, BST_UNCHECKED);
			SetDlgItemTextW(settingsWindow, fingerprintId, L"Server is off");
		}
		ShowError(mainWindow, serverError);
	}
	std::vector<HWND> handles;
	for (const auto& entry : windows) handles.push_back(entry.first);
	for (HWND window : handles) {
		auto it = windows.find(window);
		if (it == windows.end()) continue;
		std::wstring fingerprint, error;
		bool retry = false;
		{
			std::lock_guard<std::mutex> lock(it->second->mutex);
			fingerprint.swap(it->second->pendingFingerprint);
			error.swap(it->second->pendingError);
			if (it->second->retryScheduled && std::chrono::steady_clock::now() >= it->second->retryAt) {
				it->second->retryScheduled = false;
				it->second->display.status = L"Connecting";
				retry = true;
			}
		}
		if (retry)
			RunClient(*it->second);
		InvalidateRect(window, nullptr, FALSE);
		if (!error.empty())
			ShowError(mainWindow, L"Remote " + it->second->profile.host + L":\n" + error);
		if (!fingerprint.empty()) {
			const unsigned long long windowId = it->second->id;
			const std::wstring question = L"Compare this security code with the code shown in LAN Monitoring on " +
				it->second->profile.host + L". Only accept if they match exactly:\n\n" + fingerprint;
			const int answer = MessageBoxW(mainWindow, question.c_str(), L"Verify remote server", MB_YESNO | MB_ICONWARNING);
			it = windows.find(window);
			if (it == windows.end() || it->second->id != windowId) continue;
			if (answer != IDYES) {
				DestroyWindow(window);
				continue;
			}
			WindowState& state = *it->second;
			if (!WriteValue(Section(state.slot), L"Fingerprint", fingerprint)) {
				ShowError(mainWindow, L"Could not save the server security code; connection cancelled.");
				DestroyWindow(window);
				continue;
			}
			state.profile.fingerprint = fingerprint;
			profiles[state.slot].fingerprint = fingerprint;
			{
				std::lock_guard<std::mutex> lock(state.mutex);
				state.display.status = L"Connecting";
			}
			RunClient(state);
		}
	}
}

bool GetRemoteDisplay(HWND window, RemoteDisplay& display)
{
	auto* state = static_cast<WindowState*>(GetPropW(window, stateProperty));
	if (!state) return false;
	std::lock_guard<std::mutex> lock(state->mutex);
	display = state->display;
	return true;
}

void SaveRemoteWindowPosition(HWND window)
{
	auto it = windows.find(window);
	if (it == windows.end()) return;
	const std::wstring error = SavePosition(window, *it->second);
	if (!error.empty()) ShowError(mainWindow, error);
}

void CloseRemoteWindow(HWND window)
{
	auto it = windows.find(window);
	if (it == windows.end()) return;
	const std::wstring error = SavePosition(window, *it->second);
	RemovePropW(window, stateProperty);
	StopWindow(*it->second);
	windows.erase(it);
	if (!error.empty()) ShowError(mainWindow, error);
}
