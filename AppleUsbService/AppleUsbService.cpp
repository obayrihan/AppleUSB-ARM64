#include <windows.h>
#include <cfgmgr32.h>
#include <setupapi.h>

#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <string>
#include <set>

#pragma comment(lib, "Cfgmgr32.lib")
#pragma comment(lib, "Setupapi.lib")

static const GUID UsbDeviceGuid =
{
    0xa5dcbf10, 0x6530, 0x11d2,
    { 0x90, 0x1f, 0x00, 0xc0,
      0x4f, 0xb9, 0x51, 0xed }
};

static HANDLE StopEvent = nullptr;
static HANDLE DeviceChangeEvent = nullptr;

// Handle Ctrl+C and Ctrl+Break.

static BOOL WINAPI ConsoleHandler(DWORD controlType)
{
    if (controlType == CTRL_C_EVENT ||
        controlType == CTRL_BREAK_EVENT) {

        SetEvent(StopEvent);
        return TRUE;
    }

    return FALSE;
}

// Receive native Windows USB notifications.

static DWORD CALLBACK UsbNotificationCallback(
    HCMNOTIFICATION notification,
    PVOID context,
    CM_NOTIFY_ACTION action,
    PCM_NOTIFY_EVENT_DATA eventData,
    DWORD eventDataSize
)
{
    UNREFERENCED_PARAMETER(notification);
    UNREFERENCED_PARAMETER(eventData);
    UNREFERENCED_PARAMETER(eventDataSize);

    if (action == CM_NOTIFY_ACTION_DEVICEINTERFACEARRIVAL ||
        action == CM_NOTIFY_ACTION_DEVICEINTERFACEREMOVAL) {

        SetEvent(static_cast<HANDLE>(context));
    }

    return ERROR_SUCCESS;
}

// Identify Apple USB parent devices.
// No hardcoded product IDs or serial numbers.

static bool IsAppleParent(const std::wstring& id)
{
    const std::wstring prefix = L"USB\\VID_05AC&PID_";

    const size_t pos = prefix.size();

    if (id.size() <= pos + 5) {
        return false;
    }

    if (_wcsnicmp(
        id.c_str(),
        prefix.c_str(),
        pos
    ) != 0) {
        return false;
    }

    for (size_t i = pos; i < pos + 4; ++i) {
        if (!iswxdigit(id[i])) {
            return false;
        }
    }

    // Reject composite child interfaces such as &MI_02.
    return id[pos + 4] == L'\\';
}

// Enumerate present Apple USB parent devices.

static bool GetPresentAppleDevices(
    std::set<std::wstring>& result
)
{
    result.clear();

    HDEVINFO devices = SetupDiGetClassDevsW(
        nullptr,
        L"USB",
        nullptr,
        DIGCF_ALLCLASSES | DIGCF_PRESENT
    );

    if (devices == INVALID_HANDLE_VALUE) {

        wprintf(
            L"Device enumeration failed: %lu\n",
            GetLastError()
        );

        return false;
    }

    bool success = true;

    for (DWORD i = 0;; ++i) {

        SP_DEVINFO_DATA info = {};
        info.cbSize = sizeof(info);

        if (!SetupDiEnumDeviceInfo(
            devices,
            i,
            &info
        )) {

            if (GetLastError() != ERROR_NO_MORE_ITEMS) {
                success = false;
            }

            break;
        }

        WCHAR instanceId[1024] = {};

        if (!SetupDiGetDeviceInstanceIdW(
            devices,
            &info,
            instanceId,
            static_cast<DWORD>(_countof(instanceId)),
            nullptr
        )) {

            success = false;
            break;
        }

        if (IsAppleParent(instanceId)) {
            result.insert(instanceId);
        }
    }

    SetupDiDestroyDeviceInfoList(devices);

    return success;
}

static void PrintTimestamp()
{
    SYSTEMTIME now = {};
    GetLocalTime(&now);

    wprintf(
        L"[%02u:%02u:%02u] ",
        static_cast<unsigned int>(now.wHour),
        static_cast<unsigned int>(now.wMinute),
        static_cast<unsigned int>(now.wSecond)
    );
}

// Compare the latest device snapshot with the previous one.
static void RunConfigurator()
{
    WCHAR modulePath[32768] = {};

    DWORD length = GetModuleFileNameW(
        nullptr,
        modulePath,
        static_cast<DWORD>(_countof(modulePath))
    );

    if (length == 0 || length >= _countof(modulePath)) {

        wprintf(L"Unable to resolve executable path.\n");
        return;
    }

    std::wstring directory(modulePath, length);

    size_t separator = directory.find_last_of(L"\\/");

    if (separator == std::wstring::npos) {
        return;
    }

    directory.resize(separator);

    std::wstring executable =
        directory + L"\\AppleUsbConfigurator.exe";

    if (GetFileAttributesW(executable.c_str()) ==
        INVALID_FILE_ATTRIBUTES) {

        wprintf(
            L"Configurator not found: %ls\n",
            executable.c_str()
        );

        return;
    }

    std::wstring commandLine =
        L"\"" + executable + L"\" --scan";

    STARTUPINFOW startup = {};
    startup.cb = sizeof(startup);

    PROCESS_INFORMATION process = {};

    if (WaitForSingleObject(StopEvent, 0) ==
        WAIT_OBJECT_0) {
        return;
    }

    PrintTimestamp();
    wprintf(L"Launching AppleUsbConfigurator...\n\n");
    fflush(stdout);

    BOOL started = CreateProcessW(
        executable.c_str(),
        commandLine.data(),
        nullptr,
        nullptr,
        FALSE,
        0,
        nullptr,
        directory.c_str(),
        &startup,
        &process
    );

    if (!started) {

        wprintf(
            L"Configurator launch failed: %lu\n",
            GetLastError()
        );

        return;
    }

    CloseHandle(process.hThread);

    HANDLE events[] = {
        StopEvent,
        process.hProcess
    };

    DWORD result = WaitForMultipleObjects(
        2,
        events,
        FALSE,
        60000
    );

    if (result == WAIT_OBJECT_0 + 1) {

        DWORD exitCode = 0;

        if (GetExitCodeProcess(
            process.hProcess,
            &exitCode
        )) {

            wprintf(
                L"\nConfigurator exit code: %lu\n",
                exitCode
            );
        }
    }
    else {

        wprintf(L"\nConfigurator interrupted or timed out.\n");

        // Safe only because this invocation is read-only.
        if (!TerminateProcess(process.hProcess, 1) ||
            WaitForSingleObject(
                process.hProcess, 5000
            ) != WAIT_OBJECT_0) {

            wprintf(L"Configurator shutdown not confirmed.\n");

            SetEvent(StopEvent);
        }
    }

    CloseHandle(process.hProcess);

    fflush(stdout);
}
static void ProcessDeviceChanges(
    std::set<std::wstring>& previous
)
{
    std::set<std::wstring> current;

    if (!GetPresentAppleDevices(current)) {

        wprintf(L"Unable to refresh USB device state.\n");
        fflush(stdout);
        return;
    }

    bool newDeviceDetected = false;

    for (const auto& id : current) {

        if (previous.find(id) == previous.end()) {

            PrintTimestamp();

            wprintf(
                L"Apple USB device connected\n"
                L"Instance ID: %ls\n\n",
                id.c_str()
            );

            newDeviceDetected = true;
        }
    }

    for (const auto& id : previous) {

        if (current.find(id) == current.end()) {

            PrintTimestamp();

            wprintf(
                L"Apple USB device disconnected\n"
                L"Instance ID: %ls\n\n",
                id.c_str()
            );
        }
    }

    previous.swap(current);

    fflush(stdout);

    if (newDeviceDetected) {
        RunConfigurator();
    }
}

int wmain()
{
    wprintf(L"========================================\n");
    wprintf(L"AppleUsbService v0.2\n");
    wprintf(L"Native ARM64 USB Device Monitor\n");
    wprintf(L"Read-only diagnostic mode\n");
    wprintf(L"========================================\n\n");

    StopEvent = CreateEventW(
        nullptr, TRUE, FALSE, nullptr
    );

    DeviceChangeEvent = CreateEventW(
        nullptr, FALSE, FALSE, nullptr
    );

    if (!StopEvent || !DeviceChangeEvent) {

        wprintf(L"Failed to create synchronization events.\n");

        if (StopEvent) CloseHandle(StopEvent);
        if (DeviceChangeEvent) CloseHandle(DeviceChangeEvent);

        return 1;
    }

    if (!SetConsoleCtrlHandler(ConsoleHandler, TRUE)) {

        wprintf(L"Failed to register console handler.\n");

        CloseHandle(DeviceChangeEvent);
        CloseHandle(StopEvent);

        return 1;
    }

    CM_NOTIFY_FILTER filter = {};

    filter.cbSize = sizeof(filter);

    filter.FilterType =
        CM_NOTIFY_FILTER_TYPE_DEVICEINTERFACE;

    filter.u.DeviceInterface.ClassGuid =
        UsbDeviceGuid;

    HCMNOTIFICATION notification = nullptr;

    CONFIGRET result = CM_Register_Notification(
        &filter,
        DeviceChangeEvent,
        UsbNotificationCallback,
        &notification
    );

    if (result != CR_SUCCESS) {

        wprintf(
            L"USB notification registration failed: 0x%08lX\n",
            static_cast<unsigned long>(result)
        );

        SetConsoleCtrlHandler(ConsoleHandler, FALSE);

        CloseHandle(DeviceChangeEvent);
        CloseHandle(StopEvent);

        return 1;
    }

    wprintf(L"USB notification registration successful.\n");
    wprintf(L"Monitoring Apple USB devices...\n");
    wprintf(L"Press Ctrl+C to stop.\n\n");

    std::set<std::wstring> previous;

    // Discover devices already connected at startup.
    ProcessDeviceChanges(previous);

    HANDLE events[] = {
        StopEvent,
        DeviceChangeEvent
    };

    int exitCode = 0;

    while (true) {

        DWORD waitResult = WaitForMultipleObjects(
            2,
            events,
            FALSE,
            INFINITE
        );

        if (waitResult == WAIT_OBJECT_0) {
            break;
        }

        if (waitResult == WAIT_OBJECT_0 + 1) {

            // Allow time for USB enumeration to settle.
            if (WaitForSingleObject(
                StopEvent, 1500
            ) == WAIT_OBJECT_0) {
                break;
            }

            ProcessDeviceChanges(previous);
        }
        else {

            wprintf(L"USB monitor wait failed.\n");
            exitCode = 1;
            break;
        }
    }

    wprintf(L"\nStopping USB monitor...\n");

    result = CM_Unregister_Notification(notification);

    if (result != CR_SUCCESS) {

        wprintf(L"Notification cleanup failed.\n");
        return 1;
    }

    SetConsoleCtrlHandler(ConsoleHandler, FALSE);

    CloseHandle(DeviceChangeEvent);
    CloseHandle(StopEvent);

    wprintf(L"AppleUsbService stopped.\n");

    return exitCode;
}