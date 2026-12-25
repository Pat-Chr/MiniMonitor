# MiniMonitor
![icon](docs/images/MiniMonitor.png)

Minimalist Windows desktop widget for real-time CPU and GPU utilization monitoring.

![preview](docs/images/preview_1.0.4.0.png)

## General Info on this project:
This was created by an engineer who works on CAD all day and never made a full program by himself.
I am learning to program step by step with the help of local LLM helpers, so please don't judge me for the result. i know it will never be perfect, but every release will be 100% tested and proven working.
I don't let the model write all the code for me, because i really want to learn something with this project, but i also won't turn down good suggestions and answers.
ALSO i am very open for ideas on improvements and new features.

## 🚀 Features
- **Minimalist Design**: Small window that stays out of your way.
- **Low Overhead**: Uses Windows Performance Data Helper (PDH) API for efficient, low-resource monitoring.
- **Real-time Updates**: Refreshes every 200ms.
- **Non-Intrusive**: Uses `WS_EX_TOOLWINDOW` so it does not appear in the taskbar.
- **LAN Monitoring**: Optional password-protected server and multiple remote widgets.

## 🖥️ Display Format
The widget displays current utilization in a stacked format:
```text
CPU:XX%
GPU:XX%
RAM:XX%
VRAM:XX%
```

## 🖱️ Controls
| Action | Result |
| :--- | :--- |
| **SHIFT + Left Click & Drag** | Move the widget around your screen |
| **Double Click** | Close the widget |
| **Right Click** | Open Info/Settings window |

## LAN monitoring (Remote mode)

Remote mode lets you monitor other Windows computers on your local network alongside your own computer. MiniMonitor runs on each computer: the computer being monitored enables **server mode**, while the computer displaying the data enables **client mode**. A computer can use both modes.

Each configured remote computer appears in a separate widget with the same appearance as the local monitor and shows the remote computer's name. It displays the selected CPU, GPU, RAM and VRAM utilization values live. The row visibility settings on the displaying computer apply to its local widget and all remote widgets; they cannot be configured separately. You can move and close each widget using the same controls as the local widget; its position is saved independently. Closing a remote widget does not remove its profile: use **Open window** in LAN Monitoring to reopen it.

### Setup

1. On the computer to monitor, open **Settings > LAN Monitoring**, enable the server, enter a TCP port and a strong password, and select **Apply server**. Note the displayed security code.
2. Allow the chosen TCP port through Windows Firewall for your trusted private network. Use the server computer's LAN IP address or host name on the client.
3. On the client, open **LAN Monitoring**, enable and apply client mode, then add the server's address, port and password. Repeat for up to 16 computers. Each profile opens its own widget and is restored when client mode is enabled at startup.
4. On first connection, compare the entire security code on the client with the code displayed on the server using a trusted channel. Accept only if they match. The password is sent only after verification. A changed code is rejected; remove and recreate the profile only after verifying the server's new code.

Connections use TLS. Passwords and the server's private identity are protected with Windows DPAPI for the current Windows user and stored in `config.txt` next to the executable; this does not protect them from someone with access to that account. Existing `remote.ini` settings are migrated into `config.txt` at startup; the old file is removed only after the settings are copied and verified. If migration fails or conflicting settings exist, the old file is retained and LAN monitoring stays disabled until the problem is resolved. The server is disabled by default. Restrict firewall access to trusted devices, use a unique strong password, and do not expose the port to the Internet. Each remote window remembers its position. If the connection is lost, it retries five seconds after each failed attempt; a changed security code is rejected and must be resolved manually. Resetting settings removes LAN profiles and the server identity, so clients must verify the new security code.

## 🛠️ Technical Details
- **Language**: C++
- **API**: Win32 API, PDH (Performance Data Helper)
- **Dependencies**: Windows system libraries; OpenSSL and the C++ runtime are statically linked via the vcpkg manifest.
- **Build type**: Recommended Release x64 for lowest overhead
- **Window style**: borderless / toolwindow; designed for minimal screen real estate

## 🔨 Build Instructions
### Prerequisites
- **OS**: Windows 10/11
- **IDE**: Microsoft Visual Studio (with "Desktop development with C++" workload installed).
- **Dependencies**: vcpkg with MSBuild integration, or the vcpkg bundled with Visual Studio. The build restores OpenSSL from `vcpkg.json` and requires network access on the first restore.

### Steps
1. Open the solution (`MiniMonitor.slnx` or `.vcxproj`) in Visual Studio.
2. Set the build configuration to **Release**.
3. Set the platform to **x64**.
4. Build the solution (**Ctrl+Shift+B**).
5. Distribute the generated `.exe` from the output folder (e.g., `x64/Release/`). No OpenSSL or Visual C++ runtime DLLs need to be shipped; the application creates `config.txt` beside the executable.

## 🗒️ Version History
See [VERSION_HISTORY.md](./docs/VERSION_HISTORY.md) for the full changelog.

## 🗒️ Planned features and improvements.
- Adding a tooltip that says "Right click for settings" when the user hovers the mouse over the main window. Note: haven't figured out how yet.
- I will make a really really cool logo in SolidWorks someday :)
- Add an option to change the border of the main window to a different color.
- Idea for faster refresh and a speed option, but I have to test how the code behaves if i go too far. The goal would be maybe a save 15Hz.

## Known Bugs and Issues.
- Saving the changes does not affect the settings/info window until you reopen it.

## 📜 License
Copyright © 2026 Patrick Christe

This work is licensed under the Creative Commons Attribution-NonCommercial 4.0 International License (CC BY-NC 4.0).

Summary of Rights:
You are free to:

Share: Copy and redistribute the material in any medium or format.
Adapt: Remix, transform, and build upon the material.

Under the following terms:
Attribution: You must give appropriate credit, provide a link to the license, and indicate if changes were made. 
You may do so in any reasonable manner, but not in any way that suggests the licensor endorses you or your use.
NonCommercial: You may not use the material for commercial purposes.

Additional Notes:
Not applicable when permitted under the Copyright and Related Rights Exceptions of a country where the work is located, 
provided such exceptions are consistent with the tripartite convention on intellectual property.

To view a copy of this license, visit:
https://creativecommons.org/licenses/by-nc/4.0/legalcode
