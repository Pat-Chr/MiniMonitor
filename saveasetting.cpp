// file: saveasetting.cpp
// file: SaveASetting.cpp
// Generic function to save any setting to a configuration file.
#include <fstream>
#include <string>
#include "saveasetting.h"
#include "readconfig.h"

/**
 * Saves a generic setting value to a configuration file.
 * 
 * @param settingName Name of the setting (key) to save.
 * @param settingValue Value of the setting to store.
 * 
 * @remarks
 * - Reads existing config.txt, updates or adds the specified setting line
 * - Expects wide strings (wstring) as input
 * - Writes updated content to config.txt (truncating previous content)
 * - If setting doesn't exist, creates a new entry with the provided name and value
 * @returns void
 */
void SaveSettings(const std::vector<std::pair<std::wstring, std::wstring>>& settings)
{
    std::ifstream inputFile(GetConfigFilePath());
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(inputFile, line))
        lines.push_back(line);

    for (const auto& setting : settings)
    {
        const std::string settingName(setting.first.begin(), setting.first.end());
        const std::string settingLine = settingName + "=" +
            std::string(setting.second.begin(), setting.second.end());
        bool foundSetting = false;

        for (std::string& configLine : lines)
        {
            if (configLine.rfind(settingName, 0) == 0)
            {
                configLine = settingLine;
                foundSetting = true;
            }
        }

        if (!foundSetting)
            lines.push_back(settingLine);
    }

    std::ofstream outputFile(GetConfigFilePath(), std::ios::trunc);
    if (!outputFile)
        return;

    for (const std::string& outputLine : lines)
        outputFile << outputLine << '\n';

    outputFile.close();
    ReloadSettingsCache();
}

void SaveASetting(const std::wstring& settingName, const std::wstring& settingValue)
{
    SaveSettings({ { settingName, settingValue } });
}
