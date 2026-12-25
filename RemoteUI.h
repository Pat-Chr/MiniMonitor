#pragma once

#include <windows.h>
#include <string>

struct RemoteDisplay
{
	std::wstring computerName;
	std::wstring status;
	float cpu = 0;
	float gpu = 0;
	float ram = 0;
	float vram = 0;
	bool connected = false;
};

void OpenRemoteSettings(HWND owner);
void StartRemoteMonitoring(HWND mainWindow);
void StopRemoteMonitoring();
bool ResetRemoteMonitoring();
void UpdateRemoteMonitoring(float cpu, float gpu, float ram, float vram);
bool GetRemoteDisplay(HWND window, RemoteDisplay& display);
void SaveRemoteWindowPosition(HWND window);
void CloseRemoteWindow(HWND window);
HWND CreateRemoteMonitorWindow(void* state);
