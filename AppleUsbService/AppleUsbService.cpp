#include <windows.h>
#include <cfgmgr32.h>
#include <setupapi.h>

#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <string>
#include <set>
#include <cstdarg>
#include <vector>

#pragma comment(lib, "Cfgmgr32.lib")
#pragma comment(lib, "Setupapi.lib")
#pragma comment(lib, "Advapi32.lib")

static const GUID UsbDeviceGuid =
{
    0xa5dcbf10, 0x6530, 0x11d2,
    { 0x90, 0x1f, 0x00, 0xc0,
      0x4f, 0xb9, 0x51, 0xed }
};

static HANDLE StopEvent = nullptr;
static HANDLE DeviceChangeEvent = nullptr;
static std::wstring BackupDirectory;
// Versioned switches prevent an old configurator from masquerading as
// a verified successful scan. Keep these values in sync with CheckCode.
static constexpr DWORD ConfigurationRequired = 10;
static constexpr DWORD NoAppleDevice = 11;
static constexpr DWORD DiscoveryFailed = 12;
static constexpr DWORD RegistryFailed = 13;
static constexpr DWORD PermissionDenied = 14;
static constexpr DWORD ManualReview = 15;
static constexpr DWORD Applied = 20;
static constexpr DWORD Cancelled = 21;
static constexpr DWORD ApplyFailed = 22;
static constexpr DWORD LaunchFailed = 0xFFFFFFFFu;
static constexpr wchar_t ServiceName[] = L"AppleUsbService";
static bool ServiceMode = false;
static HANDLE LogFile = INVALID_HANDLE_VALUE;
static SERVICE_STATUS_HANDLE StatusHandle = nullptr;
static SERVICE_STATUS Status = {};
static SRWLOCK StatusLock = SRWLOCK_INIT;

// The installer must create the protected log directory before starting
// the service. Never create it in an arbitrary user-writable location.
static bool OpenServiceLog()
{
    WCHAR path[32768] = {};
    DWORD n = GetEnvironmentVariableW(L"ProgramData", path, _countof(path));
    if (!n || n >= _countof(path)) return false;
    std::wstring name(path, n);
    name += L"\\AppleUSB-ARM64-Service-Alpha\\Logs\\AppleUsbService.log";
    LogFile = CreateFileW(name.c_str(), FILE_APPEND_DATA | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (LogFile == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info = {};
    if (!GetFileInformationByHandle(LogFile, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT |
                                  FILE_ATTRIBUTE_DIRECTORY))) {
        CloseHandle(LogFile);
        LogFile = INVALID_HANDLE_VALUE;
        return false;
    }
    return true;
}

static void Log(const wchar_t* format, ...)
{
    va_list args;
    va_start(args, format);
    if (!ServiceMode) {
        vfwprintf(stdout, format, args);
        fflush(stdout);
        va_end(args);
        return;
    }
    WCHAR message[4096] = {};
    _vsnwprintf_s(message, _countof(message), _TRUNCATE, format, args);
    va_end(args);
    if (LogFile == INVALID_HANDLE_VALUE) return;
    SYSTEMTIME now = {};
    GetLocalTime(&now);
    WCHAR stamp[64] = {};
    swprintf_s(stamp, L"[%04u-%02u-%02u %02u:%02u:%02u] ",
        static_cast<unsigned>(now.wYear), static_cast<unsigned>(now.wMonth),
        static_cast<unsigned>(now.wDay), static_cast<unsigned>(now.wHour),
        static_cast<unsigned>(now.wMinute), static_cast<unsigned>(now.wSecond));
    std::wstring line = std::wstring(stamp) + message;
    if (line.empty() || line.back() != L'\n') line += L"\n";
    // Each log call writes one UTF-8 record. Child diagnostics are not
    // redirected here: the service records categorized results without identifiers.
    int n = WideCharToMultiByte(CP_UTF8, 0, line.data(),
        static_cast<int>(line.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return;
    std::vector<char> bytes(static_cast<size_t>(n));
    if (WideCharToMultiByte(CP_UTF8, 0, line.data(),
        static_cast<int>(line.size()), bytes.data(), n, nullptr, nullptr) == n) {
        DWORD written = 0;
        WriteFile(LogFile, bytes.data(), static_cast<DWORD>(bytes.size()),
            &written, nullptr);
    }
}

// Call only while holding StatusLock. The control handler never performs
// USB I/O, process waits, or logging.
static bool ReportStatusLocked(DWORD state, DWORD error = ERROR_SUCCESS)
{
    Status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    Status.dwCurrentState = state;
    Status.dwControlsAccepted = state == SERVICE_RUNNING
        ? SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN : 0;
    Status.dwWin32ExitCode = error;
    Status.dwServiceSpecificExitCode = 0;
    Status.dwCheckPoint = (state == SERVICE_START_PENDING ||
                          state == SERVICE_STOP_PENDING) ? 1 : 0;
    Status.dwWaitHint = state == SERVICE_START_PENDING ? 15000 :
                        state == SERVICE_STOP_PENDING ? 20000 : 0;
    return SetServiceStatus(StatusHandle, &Status) != FALSE;
}

static bool ReportStatus(DWORD state, DWORD error = ERROR_SUCCESS)
{
    AcquireSRWLockExclusive(&StatusLock);
    bool ok = ReportStatusLocked(state, error);
    ReleaseSRWLockExclusive(&StatusLock);
    return ok;
}

static DWORD WINAPI ServiceHandler(DWORD control, DWORD, LPVOID, LPVOID)
{
    if (control == SERVICE_CONTROL_INTERROGATE) return NO_ERROR;
    if (control != SERVICE_CONTROL_STOP &&
        control != SERVICE_CONTROL_SHUTDOWN) return ERROR_CALL_NOT_IMPLEMENTED;
    AcquireSRWLockExclusive(&StatusLock);
    if (Status.dwCurrentState == SERVICE_RUNNING) {
        ReportStatusLocked(SERVICE_STOP_PENDING);
        SetEvent(StopEvent);
    }
    ReleaseSRWLockExclusive(&StatusLock);
    return NO_ERROR;
}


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

        Log(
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
    if (ServiceMode) return;
    SYSTEMTIME now = {};
    GetLocalTime(&now);

    Log(
        L"[%02u:%02u:%02u] ",
        static_cast<unsigned int>(now.wHour),
        static_cast<unsigned int>(now.wMinute),
        static_cast<unsigned int>(now.wSecond)
    );
}

// An empty backup path selects read-only --check.
// A nonempty path selects the explicitly authorized --apply workflow.
static DWORD RunConfigurator(const std::wstring& backupPath)
{
    const bool apply = !backupPath.empty();
    if (ServiceMode && apply) {
        Log(L"Service mode refuses registry apply.\n");
        return LaunchFailed;
    }

    WCHAR modulePath[32768] = {};
    DWORD length = GetModuleFileNameW(
        nullptr, modulePath, static_cast<DWORD>(_countof(modulePath))
    );
    if (length == 0 || length >= _countof(modulePath)) {
        Log(L"Unable to resolve executable path.\n");
        return LaunchFailed;
    }

    std::wstring directory(modulePath, length);
    size_t separator = directory.find_last_of(L"\\/");
    if (separator == std::wstring::npos) {
        return LaunchFailed;
    }
    directory.resize(separator);

    const std::wstring executable =
        directory + L"\\AppleUsbConfigurator.exe";

    DWORD attributes = GetFileAttributesW(executable.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES ||
        (attributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (ServiceMode && (attributes & FILE_ATTRIBUTE_REPARSE_POINT))) {
        Log(L"Configurator missing or unsuitable: %ls\n", executable.c_str());
        return LaunchFailed;
    }

    // Only fixed switches are permitted. No command shell or PATH lookup.
    std::wstring commandLine = L"\"" + executable + L"\"";
    if (apply) {
        if (backupPath.find(L'"') != std::wstring::npos) {
            return LaunchFailed;
        }
        commandLine += L" --apply-v2 \"" + backupPath + L"\"";
    }
    else {
        commandLine += L" --check-v2";
    }

    STARTUPINFOW startup = {};
    startup.cb = sizeof(startup);
    WCHAR title[] = L"Apple USB configuration authorization";
    if (apply) startup.lpTitle = title;
    PROCESS_INFORMATION process = {};

    if (WaitForSingleObject(StopEvent, 0) != WAIT_TIMEOUT) {
        return LaunchFailed;
    }

    PrintTimestamp();
    Log(L"Launching AppleUsbConfigurator %ls...\n", apply ? L"--apply-v2" : L"--check-v2");
    if (apply) {
        Log(L"Review the separate authorization console.\n");
        Log(L"Backup destination: %ls\n", backupPath.c_str());
        Log(L"Do not reconnect or close the authorization console during registry writes.\n");
        Log(L"Monitor stop requests take effect after the authorization process exits.\n");
    }
    if (!ServiceMode) fflush(stdout);

    if (!CreateProcessW(
        executable.c_str(), commandLine.data(),
        nullptr, nullptr, FALSE,
        apply ? CREATE_NEW_CONSOLE : (ServiceMode ? CREATE_NO_WINDOW : 0),
        nullptr, directory.c_str(), &startup, &process
    )) {
        Log(L"Configurator launch failed: %lu\n", GetLastError());
        return LaunchFailed;
    }

    CloseHandle(process.hThread);
    DWORD result;
    bool completed = false;

    if (apply) {
        // Never time out or terminate an apply operation. It may be
        // waiting for consent or performing registry writes/rollback.
        result = WaitForSingleObject(process.hProcess, INFINITE);
        completed = result == WAIT_OBJECT_0;
        if (!completed) {
            Log(L"Apply wait failed: %lu. Check the authorization console.\n", GetLastError());
            SetEvent(StopEvent);
        }
    }
    else {
        HANDLE events[] = { StopEvent, process.hProcess };
        result = WaitForMultipleObjects(2, events, FALSE, 60000);
        completed = result == WAIT_OBJECT_0 + 1;
        if (!completed) {
            Log(L"Read-only check interrupted or timed out.\n");
            if (WaitForSingleObject(process.hProcess, 0) != WAIT_OBJECT_0) {
                TerminateProcess(process.hProcess, 1);
            }
            if (WaitForSingleObject(process.hProcess, 5000) != WAIT_OBJECT_0) {
                Log(L"Read-only process shutdown not confirmed; stopping monitor.\n");
                SetEvent(StopEvent);
            }
        }
    }

    DWORD exitCode = LaunchFailed;
    if (completed) {
        if (GetExitCodeProcess(process.hProcess, &exitCode)) {
            Log(L"Configurator exit code: %lu\n", exitCode);
        }
        else {
            Log(L"Unable to retrieve configurator exit code: %lu\n", GetLastError());
            exitCode = LaunchFailed;
        }
    }
    CloseHandle(process.hProcess);
    if (!ServiceMode) fflush(stdout);
    return exitCode;
}

static std::wstring MakeBackupPath()
{
    SYSTEMTIME now = {};
    GetLocalTime(&now);
    WCHAR name[128] = {};
    int written = swprintf_s(
        name, L"AppleUSB-%04u%02u%02u-%02u%02u%02u-%03u-%lu-%llu.reg",
        static_cast<unsigned>(now.wYear),
        static_cast<unsigned>(now.wMonth),
        static_cast<unsigned>(now.wDay),
        static_cast<unsigned>(now.wHour),
        static_cast<unsigned>(now.wMinute),
        static_cast<unsigned>(now.wSecond),
        static_cast<unsigned>(now.wMilliseconds),
        GetCurrentProcessId(),
        static_cast<unsigned long long>(GetTickCount64())
    );
    if (written <= 0) return {};
    return BackupDirectory + L"\\" + name;
}

// Return true only if the configurator reports successful registry apply.
static bool InspectAndConfigure()
{
    DWORD result = RunConfigurator(L"");
    if (result != ConfigurationRequired) {
        switch (result) {
        case 0:
            Log(L"Configuration check: all detected Apple devices verified; already configured.\n");
            break;
        case NoAppleDevice:
            Log(L"Configuration check: no Apple device found during scan.\n");
            break;
        case DiscoveryFailed:
            Log(L"Configuration check: USB discovery incomplete or descriptor read failed.\n");
            break;
        case RegistryFailed:
            Log(L"Configuration check: registry or device identity inspection not confirmed.\n");
            break;
        case PermissionDenied:
            Log(L"Configuration check: access denied during USB or registry inspection.\n");
            break;
        case ManualReview:
            Log(L"Configuration check: unsupported or ambiguous state; manual review required.\n");
            break;
        case LaunchFailed:
            Log(L"Configuration check: process failed, interrupted or timed out.\n");
            break;
        default:
            Log(L"Configuration check: unexpected result %lu; verify configurator version.\n", result);
            break;
        }
        Log(L"No changes made.\n");
        return false;
    }

    Log(L"Eligible configuration change detected.\n");
    if (ServiceMode || BackupDirectory.empty()) {
        Log(ServiceMode ? L"Read-only service: configuration requires separate user authorization.\n"
                        : L"Read-only mode. Restart with --interactive to offer configuration.\n");
        if (!ServiceMode) fflush(stdout);
        return false;
    }
    if (WaitForSingleObject(StopEvent, 0) != WAIT_TIMEOUT) return false;

    const std::wstring backup = MakeBackupPath();
    if (backup.empty()) {
        Log(L"Unable to construct backup path. No changes made.\n");
        return false;
    }

    // The configurator scans again, validates identity and registry state,
    // prompts for APPLY, requires disconnection, and creates its own backup.
    result = RunConfigurator(backup);
    if (result == Applied) {
        Log(L"Registry apply reported successful. Reconnect device to verify USB state.\n");
        Log(L"Keep backup: %ls\n", backup.c_str());
        if (!ServiceMode) fflush(stdout);
        return true;
    }

    if (result == Cancelled) {
        Log(L"Configuration cancelled; no registry changes made.\n");
    } else if (result == ApplyFailed) {
        Log(L"Configuration apply failed or was refused. Review the console and backup before retrying.\n");
    } else {
        Log(L"Apply not confirmed (exit %lu). Review the console and backup before retrying.\n", result);
    }
    if (!ServiceMode) fflush(stdout);
    return false;
}

// Compare the latest device snapshot with the previous one.
static void ProcessDeviceChanges(
    std::set<std::wstring>& previous
)
{
    std::set<std::wstring> current;

    if (!GetPresentAppleDevices(current)) {

        Log(L"Unable to refresh USB device state.\n");
        if (!ServiceMode) fflush(stdout);
        return;
    }

    bool newDeviceDetected = false;

    for (const auto& id : current) {

        if (previous.find(id) == previous.end()) {

            PrintTimestamp();

            Log(
                L"Apple USB device connected\n"
                L"Instance ID: %ls\n\n",
                ServiceMode ? L"[omitted in service log]" : id.c_str()
            );

            newDeviceDetected = true;
        }
    }

    for (const auto& id : previous) {

        if (current.find(id) == current.end()) {

            PrintTimestamp();

            Log(
                L"Apple USB device disconnected\n"
                L"Instance ID: %ls\n\n",
                ServiceMode ? L"[omitted in service log]" : id.c_str()
            );
        }
    }

    previous.swap(current);

    if (!ServiceMode) fflush(stdout);

    if (newDeviceDetected) {
        if (InspectAndConfigure()) {
            // Apply runs while the device is unplugged. A fresh snapshot
            // also catches a quick reconnect that occurred while waiting.
            previous.clear();
            SetEvent(DeviceChangeEvent);
        }
    }
}

// Common monitor loop. Notification callbacks are registered only here.
static int RunMonitor()
{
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

        Log(
            L"USB notification registration failed: 0x%08lX\n",
            static_cast<unsigned long>(result)
        );

        return 1;
    }

    Log(L"USB notification registration successful.\n");
    Log(L"Monitoring Apple USB devices...\n");
    if (ServiceMode) {
        if (!ReportStatus(SERVICE_RUNNING)) {
            Log(L"Could not report SERVICE_RUNNING.\n");
            CM_Unregister_Notification(notification);
            return 1;
        }
    } else {
        Log(L"Press Ctrl+C to stop.\n\n");
    }

    std::set<std::wstring> previous;

    // Discover devices already connected at startup.
    if (WaitForSingleObject(StopEvent, 0) == WAIT_TIMEOUT)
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

            Log(L"USB monitor wait failed.\n");
            exitCode = 1;
            break;
        }
    }

    Log(L"\nStopping USB monitor...\n");

    result = CM_Unregister_Notification(notification);

    if (result != CR_SUCCESS) {

        Log(L"Notification cleanup failed.\n");
        return 1;
    }

    Log(L"AppleUsbService stopped.\n");
    return exitCode;
}

static bool CreateMonitorEvents()
{
    StopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    DeviceChangeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (StopEvent && DeviceChangeEvent) return true;
    Log(L"Failed to create synchronization events.\n");
    return false;
}

static void WINAPI ServiceMain(DWORD, LPWSTR*)
{
    StatusHandle = RegisterServiceCtrlHandlerExW(ServiceName,
        ServiceHandler, nullptr);
    if (!StatusHandle) return;
    if (!ReportStatus(SERVICE_START_PENDING)) return;

    DWORD error = ERROR_SUCCESS;
    BackupDirectory.clear();  // No consent or registry writes in session 0.
    if (!OpenServiceLog()) {
        error = ERROR_OPEN_FAILED;
    } else if (!CreateMonitorEvents()) {
        error = ERROR_NOT_ENOUGH_MEMORY;
    } else {
        Log(L"AppleUsbService v0.5 - read-only Windows service.\n");
        Log(L"Only --check-v2 may run. No automatic registry modification.\n");
        if (RunMonitor() != 0) error = ERROR_GEN_FAILURE;
    }
    if (LogFile != INVALID_HANDLE_VALUE) {
        Log(L"Service exit; Win32 status %lu.\n", error);
        CloseHandle(LogFile);
        LogFile = INVALID_HANDLE_VALUE;
    }
    // StopEvent and DeviceChangeEvent intentionally live until process exit.
    // Avoid racing a control handler or a failed notification unregister.
    // SERVICE_STOPPED is reported once, after all work has ended.
    ReportStatus(SERVICE_STOPPED, error);
}

int wmain(int argc, wchar_t* argv[])
{
    if (argc == 2 && wcscmp(argv[1], L"--service") == 0) {
        ServiceMode = true;
        SERVICE_TABLE_ENTRYW table[] = {
            {const_cast<LPWSTR>(ServiceName), ServiceMain},
            {nullptr, nullptr}
        };
        if (!StartServiceCtrlDispatcherW(table)) {
            fwprintf(stderr, L"Service dispatcher failed: %lu. "
                L"Use --console for manual testing.\n", GetLastError());
            return 1;
        }
        return 0;
    }

    if (argc != 1 && !(argc == 2 && wcscmp(argv[1], L"--console") == 0)) {
        if (argc != 3 || wcscmp(argv[1], L"--interactive") != 0 ||
            !argv[2][0]) {
            Log(L"Usage: AppleUsbService [--console | --interactive backup-directory | --service]\n");
            return 2;
        }
        WCHAR path[32768] = {};
        DWORD length = GetFullPathNameW(
            argv[2], static_cast<DWORD>(_countof(path)), path, nullptr
        );
        if (length == 0 || length >= _countof(path)) {
            Log(L"Invalid backup directory.\n");
            return 2;
        }
        BackupDirectory.assign(path, length);
        DWORD attributes = GetFileAttributesW(BackupDirectory.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES ||
            !(attributes & FILE_ATTRIBUTE_DIRECTORY) ||
            BackupDirectory.find(L'"') != std::wstring::npos) {
            Log(L"Backup directory must already exist.\n");
            return 2;
        }
        // Avoid duplicate separators, except drive root (C:\\).
        while (BackupDirectory.size() > 3 &&
            (BackupDirectory.back() == L'\\' || BackupDirectory.back() == L'/')) {
            BackupDirectory.pop_back();
        }
    }


    Log(L"========================================\n");
    Log(L"AppleUsbService v0.5\n");
    Log(L"Native ARM64 USB Device Monitor\n");
    Log(L"%ls\n", BackupDirectory.empty()
        ? L"Read-only diagnostic mode"
        : L"Interactive authorization mode");
    if (!BackupDirectory.empty()) {
        Log(L"Backup directory: %ls\n", BackupDirectory.c_str());
    }
    Log(L"========================================\n\n");
    if (!CreateMonitorEvents()) return 1;
    if (!SetConsoleCtrlHandler(ConsoleHandler, TRUE)) {
        Log(L"Failed to register console handler.\n");
        return 1;
    }
    const int result = RunMonitor();
    SetConsoleCtrlHandler(ConsoleHandler, FALSE);
    // Event handles remain valid until this process terminates.
    return result;
}
