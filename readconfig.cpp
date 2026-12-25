// readconfig.cpp
// reads the config file and creates the necessary variables for the program to use
// Also creates the config file and gives it the standard values.

#include <windows.h>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>
#include "readconfig.h"

namespace
{
    std::vector<std::string> cachedConfigLines;
    FILETIME cachedConfigWriteTime{};
    bool settingsCacheLoaded = false;

    bool ConfigWriteTime(FILETIME& writeTime)
    {
        WIN32_FILE_ATTRIBUTE_DATA fileData{};
        if (!GetFileAttributesExW(GetConfigFilePath().c_str(), GetFileExInfoStandard, &fileData))
            return false;

        writeTime = fileData.ftLastWriteTime;
        return true;
    }
}

std::wstring GetConfigFilePath()
{
    wchar_t path[MAX_PATH]{};
    const DWORD pathLength = GetModuleFileNameW(nullptr, path, _countof(path));
    if (pathLength > 0 && pathLength < _countof(path))
    {
        const size_t separator = std::wstring(path, pathLength).find_last_of(L"\\/");
        if (separator != std::wstring::npos)
            path[separator + 1] = L'\0';
        else
            path[0] = L'\0';
    }
    else
    {
        const DWORD currentDirectoryLength = GetCurrentDirectoryW(_countof(path), path);
        if (currentDirectoryLength == 0 || currentDirectoryLength >= _countof(path))
            path[0] = L'\0';
        else
        {
            size_t length = wcslen(path);
            if (length > 0 && path[length - 1] != L'\\' && path[length - 1] != L'/')
                path[length++] = L'\\';
            path[length] = L'\0';
        }
    }

    std::wstring configPath(path);
    configPath += L"config.txt";
    return configPath;
}

void ReloadSettingsCache()
{
    cachedConfigLines.clear();
    const std::wstring path = GetConfigFilePath();
    std::ifstream file(path, std::ios::binary);
    std::string line;
    while (std::getline(file, line))
        cachedConfigLines.push_back(line);

    ConfigWriteTime(cachedConfigWriteTime);
    settingsCacheLoaded = true;
}

static void RefreshSettingsCacheIfChanged()
{
    FILETIME currentWriteTime{};
    if (!settingsCacheLoaded || !ConfigWriteTime(currentWriteTime) ||
        CompareFileTime(&currentWriteTime, &cachedConfigWriteTime) != 0)
        ReloadSettingsCache();
}

void EnsureConfigFileExists()
{
    const std::wstring path = GetConfigFilePath();
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES)
    {
        ReloadSettingsCache();
        return;
    }

    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
    {
        wchar_t message[512]{};
        swprintf_s(message, L"EnsureConfigFileExists: CreateFileW failed (err=%lu) Path=%s\n",
            GetLastError(), path.c_str());
        OutputDebugStringW(message);
        ReloadSettingsCache();
        return;
    }

    if (GetLastError() != ERROR_ALREADY_EXISTS)
    {
        constexpr char content[] =
            "# MiniMonitor configuration file\n"
            "# Key=Value\n"
            "text_color=0,255,100\n"
            "bg_color=0,0,0\n"
            "window_pos=100,100\n"
            "ShowBorder=true\n"
            "ShowComputerName=true\n"
            "ShowCPULine=true\n"
            "ShowGPULine=true\n"
            "ShowRAMLine=true\n"
            "ShowVRAMLine=true\n"
            "bg_transparent=false\n"
            "HighlightHighLoad=false\n";
        DWORD written = 0;
        WriteFile(file, content, static_cast<DWORD>(sizeof(content) - 1), &written, nullptr);
    }

    CloseHandle(file);
    ReloadSettingsCache();
}

// Read from settings.
// Searches for the name of the setting, then returns the value.
// Input: "SettingName" Output: "SettingValue"
// Use like this:
// std::wstring wBgColor;
// ReadFromSettings(L"bg_color", wBgColor)
void ReadFromSettings(const std::wstring& SettingName, std::wstring& SettingValue)
{
    RefreshSettingsCacheIfChanged();

    for (const std::string& cachedLine : cachedConfigLines)
    {
        const char* line = cachedLine.c_str();
        const size_t lineLength = cachedLine.size();
        if (lineLength >= 3 &&
            static_cast<unsigned char>(line[0]) == 0xEF &&
            static_cast<unsigned char>(line[1]) == 0xBB &&
            static_cast<unsigned char>(line[2]) == 0xBF)
            line += 3;

        while (*line == ' ' || *line == '\t')
            ++line;
        if (*line == '[')
            break;
        if (*line == '#' || *line == ';')
            continue;
        const char* delimiter = strchr(line, '=');
        if (!delimiter)
            delimiter = strchr(line, ' ');
        if (!delimiter)
            continue;
        const char* keyEnd = delimiter;
        while (keyEnd > line && (keyEnd[-1] == ' ' || keyEnd[-1] == '\t'))
            --keyEnd;
        std::wstring key;
        for (const char* character = line; character < keyEnd; ++character)
            key.push_back(static_cast<unsigned char>(*character));
        if (key != SettingName)
            continue;

        std::wstring value;
        for (const char* valueCharacter = delimiter + 1;
            *valueCharacter && *valueCharacter != '\n' && *valueCharacter != '\r';
            ++valueCharacter)
            value.push_back(static_cast<wchar_t>(*valueCharacter));
        SettingValue = value;
        break;
    }
}
