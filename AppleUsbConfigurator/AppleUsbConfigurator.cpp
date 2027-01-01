#include <windows.h>
#include <winioctl.h>
#include <setupapi.h>
#include <usb.h>
#include <usbioctl.h>

#include <cstdio>
#include <vector>
#include <string>
#include <cwchar>
#include <cstddef>
#include <cstring>

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "advapi32.lib")

static const GUID UsbHubGuid =
{
    0xf18a0e88, 0xc30c, 0x11d0,
    { 0x88, 0x15, 0x00, 0xa0,
      0xc9, 0x06, 0xbe, 0xd8 }
};

constexpr USHORT APPLE_VENDOR_ID = 0x05AC;

constexpr UCHAR APPLE_ETHERNET_CLASS = 0xFF;
constexpr UCHAR APPLE_ETHERNET_SUBCLASS = 0xFD;
constexpr UCHAR APPLE_ETHERNET_PROTOCOL = 0x01;


// Protocol v2: no success is inferred from an empty plan.
// --check and --check-v2 use the same result codes. --apply preserves its
// legacy exit codes; --apply-v2 exposes explicit success/cancel/failure.
enum CheckCode : int {
    Configured = 0,
    ConfigurationRequired = 10,
    NoAppleDevice = 11,
    DiscoveryFailed = 12,
    RegistryFailed = 13,
    PermissionDenied = 14,
    ManualReview = 15,
    Applied = 20,
    Cancelled = 21,
    ApplyFailed = 22
};

static bool discoveryIncomplete = false;
static bool discoveryAccessDenied = false;
static std::vector<CheckCode> deviceResults;
static std::wstring targetInstanceId;

static void RecordDiscoveryError(DWORD error)
{
    discoveryIncomplete = true;
    if (error == ERROR_ACCESS_DENIED || error == ERROR_PRIVILEGE_NOT_HELD)
        discoveryAccessDenied = true;
}

static CheckCode RegistryError(LSTATUS error)
{
    return (error == ERROR_ACCESS_DENIED || error == ERROR_PRIVILEGE_NOT_HELD)
        ? PermissionDenied : RegistryFailed;
}

static bool SafeParentId(const std::wstring& id);

// Retrieve configuration descriptor by index.

static bool ReadConfiguration(
    HANDLE hub,
    ULONG port,
    UCHAR index,
    USHORT length,
    std::vector<BYTE>& descriptor
)
{
    const DWORD headerSize =
        sizeof(USB_DESCRIPTOR_REQUEST);

    DWORD size = headerSize + length;

    std::vector<BYTE> buffer(size, 0);

    auto request =
        reinterpret_cast<PUSB_DESCRIPTOR_REQUEST>(
            buffer.data()
            );

    request->ConnectionIndex = port;

    request->SetupPacket.wValue =
        static_cast<USHORT>(
            (USB_CONFIGURATION_DESCRIPTOR_TYPE << 8)
            | index
            );

    request->SetupPacket.wIndex = 0;
    request->SetupPacket.wLength = length;

    DWORD returned = 0;

    BOOL success = DeviceIoControl(
        hub,
        IOCTL_USB_GET_DESCRIPTOR_FROM_NODE_CONNECTION,
        buffer.data(),
        size,
        buffer.data(),
        size,
        &returned,
        nullptr
    );

    if (!success) {
        DWORD error = GetLastError();
        RecordDiscoveryError(error);
        printf("Descriptor request failed: %lu\n", error);

        return false;
    }

    if (returned < headerSize + length ||
        returned > size) {

        printf("Incomplete descriptor response\n");
        return false;
    }

    descriptor.assign(
        buffer.begin() + headerSize,
        buffer.begin() + returned
    );

    return true;
}


// Inspect all interfaces and endpoints
// in a configuration descriptor.

static bool InspectConfiguration(
    const std::vector<BYTE>& data,
    bool& hasEthernet
)
{
    hasEthernet = false;
    if (data.size() < 9 ||
        data[0] < 9 ||
        data[1] != USB_CONFIGURATION_DESCRIPTOR_TYPE) {

        printf("Invalid configuration descriptor\n");
        return false;
    }

    unsigned int configuration = data[5];

    printf(
        "\nConfiguration value: %u\n",
        configuration
    );

    printf(
        "Number of interfaces: %u\n",
        static_cast<unsigned int>(data[4])
    );

    bool ethernet = false;
    bool bulkIn = false;
    bool bulkOut = false;

    unsigned int interfaceNumber = 0;
    unsigned int alternateSetting = 0;

    auto ReportCandidate = [&]()
        {
            if (ethernet && bulkIn && bulkOut) {
                hasEthernet = true;
                printf(
                    "\n  *** APPLE ETHERNET CANDIDATE ***\n"
                );

                printf(
                    "  Configuration: %u\n"
                    "  Interface: %u\n"
                    "  Alternate setting: %u\n\n",
                    configuration,
                    interfaceNumber,
                    alternateSetting
                );
            }
        };

    size_t offset = 0;

    while (offset + 2 <= data.size()) {

        BYTE length = data[offset];
        BYTE type = data[offset + 1];

        if (length < 2 ||
            length > data.size() - offset) {

            printf("Malformed USB descriptor\n");
            return false;
        }

        const BYTE* d = data.data() + offset;

        if ((type == USB_INTERFACE_DESCRIPTOR_TYPE && length < 9) ||
            (type == USB_ENDPOINT_DESCRIPTOR_TYPE && length < 7)) {
            printf("Undersized USB interface or endpoint descriptor\n");
            return false;
        }

        if (type == USB_INTERFACE_DESCRIPTOR_TYPE &&
            length >= 9) {

            ReportCandidate();

            interfaceNumber = d[2];
            alternateSetting = d[3];

            bulkIn = false;
            bulkOut = false;

            ethernet =
                d[5] == APPLE_ETHERNET_CLASS &&
                d[6] == APPLE_ETHERNET_SUBCLASS &&
                d[7] == APPLE_ETHERNET_PROTOCOL;

            printf(
                "\n  Interface %u Alternate %u\n"
                "  Class=%02X Subclass=%02X Protocol=%02X\n"
                "  Endpoints=%u\n",
                interfaceNumber,
                alternateSetting,
                static_cast<unsigned int>(d[5]),
                static_cast<unsigned int>(d[6]),
                static_cast<unsigned int>(d[7]),
                static_cast<unsigned int>(d[4])
            );

            if (ethernet) {
                printf(
                    "  Apple Ethernet signature detected\n"
                );
            }
        }

        if (type == USB_ENDPOINT_DESCRIPTOR_TYPE &&
            length >= 7) {

            BYTE address = d[2];
            BYTE transferType = d[3] & 0x03;

            unsigned int maxPacket =
                d[4] | (d[5] << 8);

            bool directionIn =
                (address & 0x80) != 0;

            printf(
                "    Endpoint=0x%02X Direction=%s "
                "Type=%u MaxPacket=%u\n",
                static_cast<unsigned int>(address),
                directionIn ? "IN" : "OUT",
                static_cast<unsigned int>(transferType),
                maxPacket
            );

            if (ethernet && transferType == 2) {

                if (directionIn) {
                    bulkIn = true;
                }
                else {
                    bulkOut = true;
                }
            }
        }

        offset += length;
    }

    if (offset != data.size()) {
        printf("Trailing incomplete descriptor\n");
        return false;
    }

    ReportCandidate();

    return true;
}


// Scan every available configuration.


struct ConfigurationResult
{
    unsigned int Index;
    unsigned int Value;
    bool HasEthernet;
};

struct ConfigurationScan
{
    std::vector<ConfigurationResult> Configurations;
    bool Complete = true;
};

static ConfigurationScan ScanConfigurations(
    HANDLE hub,
    ULONG port,
    UCHAR count
)
{
    ConfigurationScan scan;
    if (count == 0) scan.Complete = false;

    for (unsigned int i = 0; i < count; ++i) {

        printf(
            "\n========== Descriptor index %u ==========\n",
            i
        );

        std::vector<BYTE> header;

        if (!ReadConfiguration(
            hub,
            port,
            static_cast<UCHAR>(i),
            9,
            header
        )) {
            scan.Complete = false;
            continue;
        }

        if (header.size() < 9 ||
            header[0] < 9 ||
            header[1] != USB_CONFIGURATION_DESCRIPTOR_TYPE) {

            printf("Invalid descriptor header\n");
            scan.Complete = false;
            continue;
        }

        USHORT totalLength =
            static_cast<USHORT>(
                header[2] | (header[3] << 8)
                );

        if (totalLength < 9) {
            printf("Invalid descriptor length\n");
            scan.Complete = false;
            continue;
        }

        std::vector<BYTE> fullDescriptor;

        if (!ReadConfiguration(
            hub,
            port,
            static_cast<UCHAR>(i),
            totalLength,
            fullDescriptor
        )) {
            scan.Complete = false;
            continue;
        }

        if (fullDescriptor.size() != totalLength ||
            fullDescriptor[5] != header[5] ||
            fullDescriptor[5] == 0 ||
            fullDescriptor[0] != header[0] ||
            fullDescriptor[1] != USB_CONFIGURATION_DESCRIPTOR_TYPE ||
            (fullDescriptor[2] | (fullDescriptor[3] << 8)) != totalLength) {
            scan.Complete = false;
            continue;
        }

        bool hasEthernet = false;
        if (!InspectConfiguration(fullDescriptor, hasEthernet)) {
            scan.Complete = false;
            continue;
        }

        for (const auto& previous : scan.Configurations) {
            if (previous.Value == fullDescriptor[5]) {
                scan.Complete = false;
            }
        }

        scan.Configurations.push_back({
            i,
            fullDescriptor[5],
            hasEthernet
            });
    }

    return scan;
}


// Inspect one USB hub and all its ports.
static std::wstring GetUsbDriverKey(
    HANDLE hub,
    ULONG port
)
{
    std::vector<BYTE> buffer(4096, 0);

    auto request =
        reinterpret_cast<
        PUSB_NODE_CONNECTION_DRIVERKEY_NAME
        >(buffer.data());

    request->ConnectionIndex = port;

    DWORD returned = 0;

    BOOL success = DeviceIoControl(
        hub,
        IOCTL_USB_GET_NODE_CONNECTION_DRIVERKEY_NAME,
        buffer.data(),
        sizeof(USB_NODE_CONNECTION_DRIVERKEY_NAME),
        buffer.data(),
        static_cast<DWORD>(buffer.size()),
        &returned,
        nullptr
    );

    if (!success) {
        DWORD error = GetLastError();
        RecordDiscoveryError(error);
        printf("Driver key query failed: %lu\n", error);

        return {};
    }

    constexpr size_t offset =
        offsetof(
            USB_NODE_CONNECTION_DRIVERKEY_NAME,
            DriverKeyName
        );

    if (returned < offset + sizeof(WCHAR) ||
        returned > buffer.size() ||
        request->ActualLength > returned ||
        request->ActualLength < offset + sizeof(WCHAR)) {

        return {};
    }

    size_t maxCharacters =
        (request->ActualLength - offset) / sizeof(WCHAR);

    size_t length = wcsnlen_s(
        request->DriverKeyName,
        maxCharacters
    );

    if (length == 0 || length == maxCharacters) {
        return {};
    }

    return std::wstring(
        request->DriverKeyName,
        length
    );
}
static std::wstring FindDeviceInstanceId(
    const std::wstring& driverKey
)
{
    if (driverKey.empty()) {
        return {};
    }

    HDEVINFO devices = SetupDiGetClassDevsW(
        nullptr,
        L"USB",
        nullptr,
        DIGCF_ALLCLASSES | DIGCF_PRESENT
    );

    if (devices == INVALID_HANDLE_VALUE) {
        RecordDiscoveryError(GetLastError());
        return {};
    }

    std::wstring result;
    unsigned int matches = 0;
    bool enumerationComplete = false;

    for (DWORD i = 0;; ++i) {

        SP_DEVINFO_DATA info = {};
        info.cbSize = sizeof(info);

        if (!SetupDiEnumDeviceInfo(
            devices,
            i,
            &info
        )) {
            DWORD error = GetLastError();
            enumerationComplete = error == ERROR_NO_MORE_ITEMS;
            if (!enumerationComplete) RecordDiscoveryError(error);
            break;
        }

        WCHAR key[1024] = {};

        DWORD type = 0;
        DWORD required = 0;

        if (!SetupDiGetDeviceRegistryPropertyW(
            devices,
            &info,
            SPDRP_DRIVER,
            &type,
            reinterpret_cast<PBYTE>(key),
            sizeof(key),
            &required
        )) {
            continue;
        }

        if (type != REG_SZ ||
            required < sizeof(WCHAR) ||
            required > sizeof(key)) {

            continue;
        }

        key[1023] = L'\0';

        if (_wcsicmp(
            key,
            driverKey.c_str()
        ) != 0) {
            continue;
        }

        WCHAR instanceId[512] = {};

        if (!SetupDiGetDeviceInstanceIdW(
            devices,
            &info,
            instanceId,
            512,
            nullptr
        )) {
            continue;
        }

        result = instanceId;
        ++matches;
    }

    SetupDiDestroyDeviceInfoList(devices);

    if (matches != 1 || !enumerationComplete) {
        return {};
    }

    return result;
}
// Read only the exact registry state understood by the existing apply path.
// Unknown filter lists are deliberately not eligible for automation.
struct RegistryInspection {
    CheckCode Code = RegistryFailed;
    DWORD Index = 0;
    bool AppleFilter = false;
};

static RegistryInspection InspectRegistryStatus(
    const std::wstring& instanceId,
    USHORT productId
)
{
    RegistryInspection state;
    WCHAR expectedPrefix[64] = {};
    swprintf_s(expectedPrefix, L"USB\\VID_05AC&PID_%04X\\",
        static_cast<unsigned int>(productId));

    if (!SafeParentId(instanceId) ||
        _wcsnicmp(instanceId.c_str(), expectedPrefix,
            wcslen(expectedPrefix)) != 0) {
        printf("Registry inspection: device identity not verified\n");
        return state;
    }

    const std::wstring parentPath =
        L"SYSTEM\\CurrentControlSet\\Enum\\" + instanceId;
    HKEY parent = nullptr;
    LSTATUS result = RegOpenKeyExW(HKEY_LOCAL_MACHINE, parentPath.c_str(),
        0, KEY_QUERY_VALUE, &parent);
    if (result != ERROR_SUCCESS) {
        printf("Cannot open parent registry key: %ld\n", result);
        state.Code = RegistryError(result);
        return state;
    }

    // Always close the handle, even on a failed property query.
    auto finish = [&](CheckCode code) {
        RegCloseKey(parent);
        printf("-----------------------\n\n");
        state.Code = code;
        return state;
    };

    printf("\n--- Registry status ---\n");
    WCHAR service[256] = {};
    DWORD size = sizeof(service);
    result = RegGetValueW(parent, nullptr, L"Service", RRF_RT_REG_SZ,
        nullptr, service, &size);
    if (result != ERROR_SUCCESS) {
        printf("Parent service query failed: %ld\n", result);
        return finish(RegistryError(result));
    }
    printf("Parent service: %ls\n", service);
    if (_wcsicmp(service, L"usbccgp") != 0) {
        printf("Unsupported parent service\n");
        return finish(ManualReview);
    }

    size = sizeof(state.Index);
    result = RegGetValueW(parent, L"Device Parameters",
        L"OriginalConfigurationValue", RRF_RT_REG_DWORD,
        nullptr, &state.Index, &size);
    if (result != ERROR_SUCCESS || size != sizeof(state.Index)) {
        printf("Registry configuration query failed or invalid: %ld\n", result);
        return finish(RegistryError(result));
    }
    printf("Registry configuration: %lu\n", state.Index);

    const WCHAR expectedFilter[] = L"AppleLowerFilter\0";
    BYTE filters[512] = {};
    DWORD type = 0;
    size = sizeof(filters);
    result = RegQueryValueExW(parent, L"LowerFilters", nullptr,
        &type, filters, &size);
    if (result == ERROR_FILE_NOT_FOUND) {
        printf("Lower filters: Not configured\n");
        printf("Apple lower filter association: Absent\n");
        return finish(Configured); // Registry read succeeded, not a USB verdict.
    }
    if (result != ERROR_SUCCESS) {
        printf("Lower filter query failed: %ld\n", result);
        return finish(RegistryError(result));
    }
    if (type != REG_MULTI_SZ || size != sizeof(expectedFilter) ||
        memcmp(filters, expectedFilter, size) != 0) {
        printf("Lower filters: Unsupported list; manual review required\n");
        return finish(ManualReview);
    }

    state.AppleFilter = true;
    printf("Lower filters:\n  AppleLowerFilter\n");
    printf("Apple lower filter association: Present\n");
    return finish(Configured);
}
// Preview configuration changes; never write to the registry.

struct ApplyPlan {
    std::wstring InstanceId;
    DWORD OldIndex;
    DWORD NewIndex;
    bool AppleFilter;
};

static std::vector<ApplyPlan> pendingPlans;

static CheckCode PrintConfigurationPlan(
    const ConfigurationScan& scan,
    unsigned int activeConfiguration,
    const std::wstring& instanceId,
    const RegistryInspection& registry
)
{
    printf("\n========================================\n");
    printf("Configuration plan\n");
    printf("========================================\n");

    if (!scan.Complete) {
        printf("Status: Incomplete descriptor scan\nAction: None\n");
        return DiscoveryFailed;
    }

    const ConfigurationResult* active = nullptr;
    const ConfigurationResult* target = nullptr;
    unsigned int candidates = 0;
    for (const auto& config : scan.Configurations) {
        if (config.Value == activeConfiguration) active = &config;
        if (config.HasEthernet) {
            target = &config;
            ++candidates;
        }
    }

    printf("Current USB configuration: %u\n", activeConfiguration);
    printf("Ethernet configurations found: %u\n", candidates);
    if (!active || candidates == 0) {
        printf("Status: Unsupported or ambiguous configuration\nAction: Manual review required\n");
        return ManualReview;
    }
    if (registry.Code != Configured) {
        printf("Status: Registry inspection not confirmed\nAction: Manual review required\n");
        return registry.Code;
    }
    if (registry.Index != active->Index) {
        printf("Status: Registry mapping not verified\nAction: Manual review required\n");
        return RegistryFailed;
    }
    if (active->HasEthernet) {
        if (registry.AppleFilter) {
            printf("Status: Ethernet active; Apple filter association requires review\nAction: None\n");
            return ManualReview;
        }
        printf("Status: Already configured\nAction: None\n");
        return Configured;
    }
    if (candidates != 1 || !target ||
        active->Value != active->Index + 1 ||
        target->Value != target->Index + 1 ||
        target->Index == active->Index) {
        printf("Status: Ambiguous or unverified configuration mapping\nAction: Manual review required\n");
        return ManualReview;
    }

    printf("Ethernet USB configuration: %u\n", target->Value);
    printf("Current registry index: %lu\n", registry.Index);
    printf("Proposed registry index: %u\n", target->Index);
    printf("Status: Configuration change required\n");
    printf("Action: Preview only; filter review required\n");
    printf("No modifications performed\n");
    pendingPlans.push_back({instanceId, registry.Index,
        static_cast<DWORD>(target->Index), registry.AppleFilter});
    return ConfigurationRequired;
}

static unsigned int ScanHub(HANDLE hub)
{
    USB_NODE_INFORMATION information = {};

    information.NodeType = UsbHub;

    DWORD returned = 0;

    if (!DeviceIoControl(
        hub,
        IOCTL_USB_GET_NODE_INFORMATION,
        &information,
        sizeof(information),
        &information,
        sizeof(information),
        &returned,
        nullptr
    )) {
        DWORD error = GetLastError();
        RecordDiscoveryError(error);
        printf("Hub information request failed: %lu\n", error);
        return 0;
    }

    if (returned < sizeof(information)) {
        RecordDiscoveryError(ERROR_INVALID_DATA);
        printf("Incomplete hub information\n");
        return 0;
    }

    ULONG ports =
        information.u.HubInformation
        .HubDescriptor.bNumberOfPorts;

    unsigned int found = 0;

    for (ULONG port = 1; port <= ports; ++port) {

        std::vector<BYTE> buffer(65536, 0);

        auto connection =
            reinterpret_cast<
            PUSB_NODE_CONNECTION_INFORMATION_EX
            >(buffer.data());

        connection->ConnectionIndex = port;

        returned = 0;

        if (!DeviceIoControl(
            hub,
            IOCTL_USB_GET_NODE_CONNECTION_INFORMATION_EX,
            buffer.data(),
            static_cast<DWORD>(buffer.size()),
            buffer.data(),
            static_cast<DWORD>(buffer.size()),
            &returned,
            nullptr
        )) {
            DWORD error = GetLastError();
            RecordDiscoveryError(error);
            printf("Hub port query failed (port %lu): %lu\n", port, error);
            continue;
        }

        if (returned < offsetof(USB_NODE_CONNECTION_INFORMATION_EX, PipeList) ||
            returned > buffer.size()) {
            RecordDiscoveryError(ERROR_INVALID_DATA);
            printf("Incomplete hub port response (port %lu)\n", port);
            continue;
        }

        if (connection->ConnectionStatus != DeviceConnected) {
            if (connection->ConnectionStatus != NoDeviceConnected) {
                RecordDiscoveryError(ERROR_INVALID_DATA);
                printf("Hub port %lu not in a settled state: %u\n",
                    port, static_cast<unsigned int>(connection->ConnectionStatus));
            }
            continue;
        }

        const auto& device =
            connection->DeviceDescriptor;

        if (device.idVendor != APPLE_VENDOR_ID) {
            continue;
        }

        std::wstring driverKey, instanceId;
        if (!targetInstanceId.empty()) {
            driverKey = GetUsbDriverKey(hub, port);
            instanceId = FindDeviceInstanceId(driverKey);
            WCHAR expectedPrefix[64] = {};
            swprintf_s(expectedPrefix, L"USB\\VID_05AC&PID_%04X\\",
                static_cast<unsigned int>(device.idProduct));
            if (!SafeParentId(instanceId) ||
                _wcsnicmp(instanceId.c_str(), expectedPrefix,
                    wcslen(expectedPrefix)) != 0) {
                RecordDiscoveryError(ERROR_INVALID_DATA);
                printf("Target check: unable to verify Apple device identity\n");
                continue;
            }
            if (_wcsicmp(instanceId.c_str(), targetInstanceId.c_str()) != 0)
                continue;
        }

        ++found;

        printf(
            "\n========================================\n"
            "Apple USB device detected\n"
            "========================================\n"
        );

        printf(
            "Port: %lu\n"
            "Vendor ID: %04X\n"
            "Product ID: %04X\n"
            "Device revision: %04X\n"
            "Active configuration: %u\n"
            "Available configurations: %u\n",
            port,
            static_cast<unsigned int>(device.idVendor),
            static_cast<unsigned int>(device.idProduct),
            static_cast<unsigned int>(device.bcdDevice),
            static_cast<unsigned int>(
                connection->CurrentConfigurationValue
                ),
            static_cast<unsigned int>(
                device.bNumConfigurations
                )
        );


        const ConfigurationScan scan = ScanConfigurations(
            hub,
            port,
            device.bNumConfigurations
        );
        if (targetInstanceId.empty()) {
            driverKey = GetUsbDriverKey(hub, port);
            instanceId = FindDeviceInstanceId(driverKey);
        }

        const RegistryInspection registry = InspectRegistryStatus(
            instanceId, device.idProduct);

        deviceResults.push_back(PrintConfigurationPlan(
            scan, connection->CurrentConfigurationValue,
            instanceId, registry));

        if (!driverKey.empty()) {

            printf(
                "Driver key: %ls\n",
                driverKey.c_str()
            );
        }

        if (!instanceId.empty()) {

            printf(
                "PnP instance ID: %ls\n",
                instanceId.c_str()
            );
        }
        else {

            printf(
                "Unable to uniquely identify PnP device\n"
            );
        }
    }

    return found;
}


struct ApplyState {
    DWORD Index = 0;
    bool AppleFilter = false;
};

static const WCHAR AppleFilterValue[] = L"AppleLowerFilter\0";

static bool SafeParentId(const std::wstring& id)
{
    const std::wstring prefix = L"USB\\VID_05AC&PID_";
    if (id.size() <= prefix.size() + 5 ||
        _wcsnicmp(id.c_str(), prefix.c_str(), prefix.size()) != 0)
        return false;
    size_t i = prefix.size();
    for (; i < prefix.size() + 4; ++i) {
        WCHAR c = id[i];
        if (!((c >= L'0' && c <= L'9') ||
            (c >= L'A' && c <= L'F') ||
            (c >= L'a' && c <= L'f'))) return false;
    }
    if (id[i++] != L'\\') return false;
    for (; i < id.size(); ++i) {
        WCHAR c = id[i];
        if (!((c >= L'0' && c <= L'9') ||
            (c >= L'A' && c <= L'Z') ||
            (c >= L'a' && c <= L'z') ||
            c == L'&' || c == L'_' || c == L'-')) return false;
    }
    return true;
}

static bool ReadApplyState(HKEY parent, HKEY params, ApplyState& state)
{
    WCHAR service[256] = {};
    DWORD size = sizeof(service);
    if (RegGetValueW(parent, nullptr, L"Service", RRF_RT_REG_SZ,
        nullptr, service, &size) != ERROR_SUCCESS ||
        _wcsicmp(service, L"usbccgp") != 0) return false;

    size = sizeof(state.Index);
    if (RegGetValueW(params, nullptr, L"OriginalConfigurationValue",
        RRF_RT_REG_DWORD, nullptr, &state.Index, &size) != ERROR_SUCCESS ||
        size != sizeof(state.Index) || state.Index > 255) return false;

    BYTE filters[512] = {};
    DWORD type = 0;
    size = sizeof(filters);
    LSTATUS result = RegQueryValueExW(parent, L"LowerFilters", nullptr,
        &type, filters, &size);
    if (result == ERROR_FILE_NOT_FOUND) {
        state.AppleFilter = false;
        return true;
    }
    if (result != ERROR_SUCCESS || type != REG_MULTI_SZ ||
        size != sizeof(AppleFilterValue) ||
        memcmp(filters, AppleFilterValue, size) != 0) return false;
    state.AppleFilter = true;
    return true;
}

static bool SameState(const ApplyState& a, const ApplyState& b)
{
    return a.Index == b.Index && a.AppleFilter == b.AppleFilter;
}

static bool ReadPathState(const std::wstring& path, ApplyState& state)
{
    HKEY parent = nullptr, params = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0,
        KEY_QUERY_VALUE, &parent) != ERROR_SUCCESS) return false;
    bool ok = RegOpenKeyExW(parent, L"Device Parameters", 0,
        KEY_QUERY_VALUE, &params) == ERROR_SUCCESS;
    if (ok) {
        ok = ReadApplyState(parent, params, state);
        RegCloseKey(params);
    }
    RegCloseKey(parent);
    return ok;
}

// Fail closed if presence cannot be established.
static bool DeviceIsAbsent(const std::wstring& id)
{
    HDEVINFO devices = SetupDiGetClassDevsW(nullptr, L"USB", nullptr,
        DIGCF_ALLCLASSES | DIGCF_PRESENT);
    if (devices == INVALID_HANDLE_VALUE) return false;
    bool absent = false;
    for (DWORD i = 0;; ++i) {
        SP_DEVINFO_DATA info = {};
        info.cbSize = sizeof(info);
        if (!SetupDiEnumDeviceInfo(devices, i, &info)) {
            absent = GetLastError() == ERROR_NO_MORE_ITEMS;
            break;
        }
        WCHAR actual[1024] = {};
        if (!SetupDiGetDeviceInstanceIdW(devices, &info, actual,
            static_cast<DWORD>(_countof(actual)), nullptr)) break;
        if (_wcsicmp(actual, id.c_str()) == 0) break;
    }
    SetupDiDestroyDeviceInfoList(devices);
    return absent;
}

// Backup the two relevant values only, including absence of LowerFilters.
// CREATE_NEW prevents silently replacing an existing backup.
static bool WriteBackup(const wchar_t* file, const std::wstring& path,
    const ApplyState& state)
{
    std::wstring data = L"\xFEFF"
        L"Windows Registry Editor Version 5.00\r\n\r\n[HKEY_LOCAL_MACHINE\\";
    data += path + L"]\r\n";
    if (state.AppleFilter) {
        data += L"\"LowerFilters\"=hex(7):";
        const BYTE* bytes = reinterpret_cast<const BYTE*>(AppleFilterValue);
        for (size_t i = 0; i < sizeof(AppleFilterValue); ++i) {
            WCHAR hex[3] = {};
            swprintf_s(hex, L"%02x", static_cast<unsigned int>(bytes[i]));
            if (i) data += L",";
            data += hex;
        }
        data += L"\r\n";
    }
    else {
        data += L"\"LowerFilters\"=-\r\n";
    }
    data += L"\r\n[HKEY_LOCAL_MACHINE\\" + path +
        L"\\Device Parameters]\r\n\"OriginalConfigurationValue\"=dword:";
    WCHAR hex[9] = {};
    swprintf_s(hex, L"%08lx", state.Index);
    data += hex;
    data += L"\r\n\r\n";

    HANDLE output = CreateFileW(file, GENERIC_WRITE, 0, nullptr,
        CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (output == INVALID_HANDLE_VALUE) return false;
    DWORD length = static_cast<DWORD>(data.size() * sizeof(WCHAR));
    DWORD written = 0;
    bool ok = WriteFile(output, data.data(), length, &written, nullptr) &&
        written == length && FlushFileBuffers(output);
    if (!CloseHandle(output)) ok = false;
    return ok;
}

static bool RestoreState(HKEY parent, HKEY params, const ApplyState& before)
{
    LSTATUS index = RegSetValueExW(params, L"OriginalConfigurationValue",
        0, REG_DWORD, reinterpret_cast<const BYTE*>(&before.Index),
        sizeof(before.Index));
    LSTATUS filter;
    if (before.AppleFilter) {
        filter = RegSetValueExW(parent, L"LowerFilters", 0, REG_MULTI_SZ,
            reinterpret_cast<const BYTE*>(AppleFilterValue),
            sizeof(AppleFilterValue));
    }
    else {
        filter = RegDeleteValueW(parent, L"LowerFilters");
        if (filter == ERROR_FILE_NOT_FOUND) filter = ERROR_SUCCESS;
    }
    ApplyState actual;
    return index == ERROR_SUCCESS && filter == ERROR_SUCCESS &&
        ReadApplyState(parent, params, actual) && SameState(before, actual);
}

static int ApplyConfiguration(const ApplyPlan& plan, const wchar_t* backup)
{
    if (!SafeParentId(plan.InstanceId) ||
        plan.OldIndex == plan.NewIndex || plan.NewIndex > 255) {
        printf("Apply refused: invalid plan.\n");
        return 2;
    }
    const std::wstring path = L"SYSTEM\\CurrentControlSet\\Enum\\" +
        plan.InstanceId;
    ApplyState before;
    if (!ReadPathState(path, before) || before.Index != plan.OldIndex ||
        before.AppleFilter != plan.AppleFilter) {
        printf("Apply refused: registry changed or unsupported filter state.\n");
        return 2;
    }
    printf("\nTarget: %ls\n", plan.InstanceId.c_str());
    printf("Registry index: %lu -> %lu\n", before.Index, plan.NewIndex);
    printf("AppleLowerFilter: %s\n", before.AppleFilter ?
        "remove ONLY this device association" : "already absent; leave unchanged");
    printf("Backup: %ls\n", backup);
    printf("This may affect Apple device synchronization.\n");
    printf("Disconnect the target USB device. Keep it disconnected until finished.\n");
    printf("Type APPLY and press Enter to authorize these changes: ");
    fflush(stdout);
    char answer[32] = {};
    if (!fgets(answer, sizeof(answer), stdin) ||
        (strcmp(answer, "APPLY\n") != 0 && strcmp(answer, "APPLY\r\n") != 0)) {
        printf("Cancelled. No changes made.\n");
        return Cancelled;
    }

    ApplyState offline;
    if (!DeviceIsAbsent(plan.InstanceId) || !ReadPathState(path, offline) ||
        !SameState(before, offline)) {
        printf("Apply refused: device still present or state changed.\n");
        return 2;
    }
    if (!WriteBackup(backup, path, before)) {
        printf("Backup failed. No registry changes. Use a new backup filename.\n");
        return 2;
    }

    HKEY parent = nullptr, params = nullptr;
    const REGSAM access = KEY_QUERY_VALUE | KEY_SET_VALUE;
    LSTATUS result = RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0,
        access, &parent);
    if (result == ERROR_SUCCESS)
        result = RegOpenKeyExW(parent, L"Device Parameters", 0, access, &params);
    if (result != ERROR_SUCCESS) {
        if (parent) RegCloseKey(parent);
        printf("Cannot open registry keys for writing: %ld. No changes made.\n", result);
        return 2;
    }

    ApplyState check;
    if (!DeviceIsAbsent(plan.InstanceId) ||
        !ReadApplyState(parent, params, check) || !SameState(check, before)) {
        RegCloseKey(params);
        RegCloseKey(parent);
        printf("Apply refused: device presence or registry state changed.\n");
        return 2;
    }

    result = RegSetValueExW(params, L"OriginalConfigurationValue", 0,
        REG_DWORD, reinterpret_cast<const BYTE*>(&plan.NewIndex),
        sizeof(plan.NewIndex));
    bool changed = result == ERROR_SUCCESS;
    if (changed && before.AppleFilter)
        result = RegDeleteValueW(parent, L"LowerFilters");
    ApplyState actual;
    bool ok = result == ERROR_SUCCESS &&
        ReadApplyState(parent, params, actual) &&
        actual.Index == plan.NewIndex && !actual.AppleFilter;
    if (!ok) {
        // Only attempt rollback if the first write succeeded.
        if (changed) {
            bool restored = RestoreState(parent, params, before);
            printf("Apply failed. Automatic rollback: %s\n",
                restored ? "verified" : "FAILED; keep device disconnected and use backup");
        }
        else {
            printf("Initial registry write failed: %ld. No filter change made.\n", result);
        }
    }
    RegCloseKey(params);
    RegCloseKey(parent);

    if (!ok) return 3;
    printf("Registry changes applied and verified.\n");
    printf("Reconnect the device and run --check-device with the target instance ID to verify actual USB configuration.\n");
    printf("Keep backup: %ls\n", backup);
    return 0;
}

// Aggregate all visible devices. A missing hub/port is not equivalent to
// absence of Apple devices. Never offer an apply after a partial scan.
static CheckCode SummarizeCheck(unsigned int found, unsigned int hubs)
{
    if (discoveryAccessDenied) return PermissionDenied;
    for (CheckCode code : deviceResults)
        if (code == PermissionDenied) return PermissionDenied;
    if (discoveryIncomplete || hubs == 0 || deviceResults.size() != found)
        return DiscoveryFailed;
    for (CheckCode code : deviceResults)
        if (code == DiscoveryFailed) return DiscoveryFailed;
    for (CheckCode code : deviceResults)
        if (code == RegistryFailed) return RegistryFailed;
    for (CheckCode code : deviceResults)
        if (code == ManualReview) return ManualReview;
    if (found == 0) return NoAppleDevice;
    if (!targetInstanceId.empty() && found != 1) return ManualReview;
    if (pendingPlans.empty()) {
        for (CheckCode code : deviceResults)
            if (code != Configured) return ManualReview;
        return Configured;
    }
    if (found != 1 || pendingPlans.size() != 1 ||
        deviceResults.front() != ConfigurationRequired)
        return ManualReview;

    const ApplyPlan& plan = pendingPlans.front();
    if (!SafeParentId(plan.InstanceId) ||
        (!targetInstanceId.empty() &&
            _wcsicmp(plan.InstanceId.c_str(), targetInstanceId.c_str()) != 0))
        return ManualReview;
    const std::wstring path = L"SYSTEM\\CurrentControlSet\\Enum\\" + plan.InstanceId;
    ApplyState state;
    if (!ReadPathState(path, state) || state.Index != plan.OldIndex ||
        state.AppleFilter != plan.AppleFilter)
        return RegistryFailed;
    return ConfigurationRequired;
}

static const char* CheckMessage(CheckCode code)
{
    switch (code) {
    case Configured: return "All detected Apple devices verified; already configured";
    case ConfigurationRequired: return "Eligible configuration change";
    case NoAppleDevice: return "No Apple device found";
    case DiscoveryFailed: return "USB discovery incomplete or descriptor read failed";
    case RegistryFailed: return "Registry or device identity inspection not confirmed";
    case PermissionDenied: return "Access denied during discovery or registry inspection";
    default: return "Unsupported or ambiguous configuration; manual review required";
    }
}

// Enumerate all USB hub device interfaces.

int wmain(int argc, wchar_t* argv[])
{
    const bool targetedCheck = argc == 3 &&
        wcscmp(argv[1], L"--check-device") == 0;
    const bool targetedApply = argc == 4 &&
        wcscmp(argv[1], L"--apply-device") == 0;
    const bool targeted = targetedCheck || targetedApply;
    if (targeted) {
        targetInstanceId = argv[2];
        if (!SafeParentId(targetInstanceId)) {
            printf("Invalid Apple USB parent instance ID.\n");
            return 2;
        }
    }
    const bool check = targetedCheck ||
        (argc == 2 &&
        (wcscmp(argv[1], L"--check") == 0 ||
            wcscmp(argv[1], L"--check-v2") == 0));

    const bool applyV2 = argc == 3 && wcscmp(argv[1], L"--apply-v2") == 0;
    const wchar_t* backup = targetedApply ? argv[3] : (argc == 3 ? argv[2] : nullptr);
    const bool apply =
        (targetedApply || (argc == 3 &&
            (wcscmp(argv[1], L"--apply") == 0 || applyV2))) &&
        backup && backup[0] != L'\0';

    const bool scan =
        argc == 1 ||
        (argc == 2 &&
            (wcscmp(argv[1], L"--scan") == 0 ||
                wcscmp(argv[1], L"--plan") == 0));

    if (!apply && !scan && !check) {

        printf(
            "Usage: AppleUsbConfigurator "
            "[--scan | --plan | --check | --check-v2 | --check-device instance-id | --apply backup.reg | --apply-v2 backup.reg | --apply-device instance-id backup.reg]\n"
        );

        return argc == 2 &&
            wcscmp(argv[1], L"--help") == 0 ? 0 : 2;
    }
    printf("AppleUsbConfigurator v0.6\n");
    printf("USB configuration discovery\n");
    printf("%s\n\n", apply ? "Interactive authorization mode" : "Read-only diagnostic mode");

    HDEVINFO devices = SetupDiGetClassDevsW(
        &UsbHubGuid,
        nullptr,
        nullptr,
        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE
    );

    if (devices == INVALID_HANDLE_VALUE) {

        DWORD error = GetLastError();
        RecordDiscoveryError(error);
        printf("USB enumeration failed: %lu\n", error);
        if (check || targetedApply) return discoveryAccessDenied ? PermissionDenied : DiscoveryFailed;
        return applyV2 ? ApplyFailed : 1;
    }

    unsigned int found = 0;
    unsigned int hubs = 0;

    for (DWORD i = 0;; ++i) {

        SP_DEVICE_INTERFACE_DATA iface = {};
        iface.cbSize = sizeof(iface);

        if (!SetupDiEnumDeviceInterfaces(
            devices,
            nullptr,
            &UsbHubGuid,
            i,
            &iface
        )) {
            DWORD error = GetLastError();
            if (error != ERROR_NO_MORE_ITEMS) {
                RecordDiscoveryError(error);
                printf("Hub enumeration interrupted: %lu\n", error);
            }

            break;
        }

        DWORD required = 0;

        BOOL detailSizeOk = SetupDiGetDeviceInterfaceDetailW(
            devices, &iface, nullptr, 0, &required, nullptr);
        DWORD detailError = detailSizeOk ? ERROR_SUCCESS : GetLastError();
        if ((!detailSizeOk && detailError != ERROR_INSUFFICIENT_BUFFER) ||
            required < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) {
            RecordDiscoveryError(detailError);
            printf("Hub path size query failed: %lu\n", detailError);
            continue;
        }

        std::vector<BYTE> buffer(required, 0);

        auto detail =
            reinterpret_cast<
            PSP_DEVICE_INTERFACE_DETAIL_DATA_W
            >(buffer.data());

        detail->cbSize =
            sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);

        if (!SetupDiGetDeviceInterfaceDetailW(
            devices,
            &iface,
            detail,
            required,
            nullptr,
            nullptr
        )) {
            DWORD error = GetLastError();
            RecordDiscoveryError(error);
            printf("Hub path query failed: %lu\n", error);
            continue;
        }

        HANDLE hub = CreateFileW(
            detail->DevicePath,
            GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr
        );

        if (hub == INVALID_HANDLE_VALUE) {

            DWORD error = GetLastError();
            RecordDiscoveryError(error);
            printf("Unable to open hub %lu: %lu\n", i, error);

            continue;
        }

        ++hubs;

        found += ScanHub(hub);

        CloseHandle(hub);
    }

    SetupDiDestroyDeviceInfoList(devices);

    printf("\n========================================\n");
    printf("Discovery completed\n");
    printf("USB hubs opened: %u\n", hubs);
    printf("%s: %u\n", targeted ? "Matching Apple devices found" : "Apple devices found", found);
    printf("No system changes made\n");
    const CheckCode result = SummarizeCheck(found, hubs);
    const char* message = CheckMessage(result);
    if (targeted && result == Configured)
        message = "Selected Apple device verified; already configured";
    if (targeted && result == NoAppleDevice)
        message = "Selected Apple device not found";
    printf("Check result: %s\n", message);
    printf("Check code: %d\n", static_cast<int>(result));

    if (check) return result;
    if (apply) {
        // Targeted apply is idempotent and preserves the diagnostic refusal codes.
        // Never fall back to another device or implicitly select a different plan.
        if (targetedApply && result != ConfigurationRequired) {
            printf("Targeted apply: no changes made.\n");
            return result;
        }
        if (result != ConfigurationRequired) {
            printf("Apply refused: a complete, eligible single-device plan is required.\n");
            return applyV2 ? ApplyFailed : 2;
        }
        const int outcome = ApplyConfiguration(pendingPlans.front(), backup);
        if (applyV2 || targetedApply) {
            if (outcome == 0) return Applied;
            if (outcome == Cancelled) return Cancelled;
            return ApplyFailed;
        }
        return outcome == Cancelled ? 2 : outcome;
    }
    // Preserve scan/plan's original exit convention for existing scripts.
    return found > 0 ? 0 : 1;
}
