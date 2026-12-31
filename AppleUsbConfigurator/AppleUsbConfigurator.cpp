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
        printf(
            "Descriptor request failed: %lu\n",
            GetLastError()
        );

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
        printf(
            "Driver key query failed: %lu\n",
            GetLastError()
        );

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
            enumerationComplete =
                GetLastError() == ERROR_NO_MORE_ITEMS;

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
static void InspectRegistryStatus(
    const std::wstring& instanceId,
    USHORT productId
)
{
    if (instanceId.empty()) {
        printf("Registry inspection skipped\n");
        return;
    }

    WCHAR expectedPrefix[64] = {};

    swprintf_s(
        expectedPrefix,
        L"USB\\VID_05AC&PID_%04X\\",
        static_cast<unsigned int>(productId)
    );

    if (_wcsnicmp(
        instanceId.c_str(),
        expectedPrefix,
        wcslen(expectedPrefix)
    ) != 0) {

        printf("Unexpected parent device identity\n");
        return;
    }

    std::wstring parentPath =
        L"SYSTEM\\CurrentControlSet\\Enum\\";

    parentPath += instanceId;

    HKEY parentKey = nullptr;

    LSTATUS result = RegOpenKeyExW(
        HKEY_LOCAL_MACHINE,
        parentPath.c_str(),
        0,
        KEY_QUERY_VALUE,
        &parentKey
    );

    if (result != ERROR_SUCCESS) {

        printf(
            "Cannot open parent registry key: %ld\n",
            result
        );

        return;
    }

    printf("\n--- Registry status ---\n");

    WCHAR service[256] = {};
    DWORD size = sizeof(service);

    result = RegGetValueW(
        parentKey,
        nullptr,
        L"Service",
        RRF_RT_REG_SZ,
        nullptr,
        service,
        &size
    );

    if (result == ERROR_SUCCESS) {

        printf("Parent service: %ls\n", service);
    }

    DWORD configuration = 0;
    size = sizeof(configuration);

    result = RegGetValueW(
        parentKey,
        L"Device Parameters",
        L"OriginalConfigurationValue",
        RRF_RT_REG_DWORD,
        nullptr,
        &configuration,
        &size
    );

    if (result == ERROR_SUCCESS) {

        printf(
            "Registry configuration: %lu\n",
            configuration
        );
    }
    else if (result == ERROR_FILE_NOT_FOUND) {

        printf("Registry configuration: Not set\n");
    }
    else {

        printf(
            "Configuration query failed: %ld\n",
            result
        );
    }

    WCHAR filters[1024] = {};
    size = sizeof(filters);

    result = RegGetValueW(
        parentKey,
        nullptr,
        L"LowerFilters",
        RRF_RT_REG_MULTI_SZ,
        nullptr,
        filters,
        &size
    );

    bool appleFilter = false;

    if (result == ERROR_SUCCESS) {

        printf("Lower filters:\n");

        size_t remaining = size / sizeof(WCHAR);
        const WCHAR* current = filters;

        while (remaining > 0 && *current) {

            size_t length = wcsnlen_s(
                current,
                remaining
            );

            if (length == remaining) {

                printf("Invalid filter list\n");
                break;
            }

            printf("  %ls\n", current);

            if (_wcsicmp(
                current,
                L"AppleLowerFilter"
            ) == 0) {

                appleFilter = true;
            }

            current += length + 1;
            remaining -= length + 1;
        }

        printf(
            "Apple lower filter association: %s\n",
            appleFilter ? "Present" : "Absent"
        );
    }
    else if (result == ERROR_FILE_NOT_FOUND) {

        printf("Lower filters: Not configured\n");

        printf(
            "Apple lower filter association: Absent\n"
        );
    }
    else {

        printf(
            "Lower filter query failed: %ld\n",
            result
        );
    }

    RegCloseKey(parentKey);

    printf("-----------------------\n\n");
}
// Preview configuration changes; never write to the registry.

static void PrintConfigurationPlan(
    const ConfigurationScan& scan,
    unsigned int activeConfiguration,
    const std::wstring& instanceId,
    USHORT productId
)
{
    printf("\n========================================\n");
    printf("Configuration plan\n");
    printf("========================================\n");

    if (!scan.Complete) {
        printf("Status: Incomplete descriptor scan\n");
        printf("Action: None\n");
        return;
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

    if (active && active->HasEthernet) {
        printf("Status: Already configured\n");
        printf("Action: None\n");
        return;
    }
    if (candidates == 0) {
        printf("Status: No Ethernet configuration\n");
        printf("Action: None\n");
        return;
    }
    if (candidates != 1 || !active) {
        printf("Status: Ambiguous configuration\n");
        printf("Action: Manual review required\n");
        return;
    }

    WCHAR prefix[64] = {};
    swprintf_s(prefix, L"USB\\VID_05AC&PID_%04X\\",
        static_cast<unsigned int>(productId));

    if (instanceId.empty() ||
        _wcsnicmp(instanceId.c_str(), prefix, wcslen(prefix)) != 0) {
        printf("Status: Device identity not verified\n");
        printf("Action: None\n");
        return;
    }

    std::wstring parentPath =
        L"SYSTEM\\CurrentControlSet\\Enum\\";
    parentPath += instanceId;

    WCHAR service[256] = {};
    DWORD size = sizeof(service);
    LSTATUS result = RegGetValueW(
        HKEY_LOCAL_MACHINE, parentPath.c_str(), L"Service",
        RRF_RT_REG_SZ, nullptr, service, &size);

    if (result != ERROR_SUCCESS ||
        _wcsicmp(service, L"usbccgp") != 0) {
        printf("Status: Unsupported parent service\n");
        printf("Action: Manual review required\n");
        return;
    }

    std::wstring parametersPath =
        parentPath + L"\\Device Parameters";

    DWORD currentRegistryIndex = 0;
    size = sizeof(currentRegistryIndex);
    result = RegGetValueW(
        HKEY_LOCAL_MACHINE, parametersPath.c_str(),
        L"OriginalConfigurationValue", RRF_RT_REG_DWORD,
        nullptr, &currentRegistryIndex, &size);

    if (result != ERROR_SUCCESS ||
        size != sizeof(currentRegistryIndex) ||
        currentRegistryIndex != active->Index) {
        printf("Status: Registry mapping not verified\n");
        printf("Action: Manual review required\n");
        return;
    }

    printf("Ethernet USB configuration: %u\n", target->Value);
    printf("Current registry index: %lu\n", currentRegistryIndex);
    printf("Proposed registry index: %u\n", target->Index);
    printf("Status: Configuration change required\n");
    printf("Action: Preview only; filter review required\n");
    printf("No modifications performed\n");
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
        printf(
            "Hub information request failed: %lu\n",
            GetLastError()
        );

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
            continue;
        }

        if (returned <
            sizeof(USB_NODE_CONNECTION_INFORMATION_EX)) {
            continue;
        }

        if (connection->ConnectionStatus != DeviceConnected) {
            continue;
        }

        const auto& device =
            connection->DeviceDescriptor;

        if (device.idVendor != APPLE_VENDOR_ID) {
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
        std::wstring driverKey =
            GetUsbDriverKey(hub, port);

        std::wstring instanceId =
            FindDeviceInstanceId(driverKey);

        InspectRegistryStatus(
            instanceId,
            device.idProduct
        );

        PrintConfigurationPlan(
            scan,
            connection->CurrentConfigurationValue,
            instanceId,
            device.idProduct
        );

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


// Enumerate all USB hub device interfaces.

int main()
{
    printf("AppleUsbConfigurator v0.1\n");
    printf("USB configuration discovery\n");
    printf("Read-only diagnostic mode\n\n");

    HDEVINFO devices = SetupDiGetClassDevsW(
        &UsbHubGuid,
        nullptr,
        nullptr,
        DIGCF_PRESENT | DIGCF_DEVICEINTERFACE
    );

    if (devices == INVALID_HANDLE_VALUE) {

        printf(
            "USB enumeration failed: %lu\n",
            GetLastError()
        );

        return 1;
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
            if (GetLastError() != ERROR_NO_MORE_ITEMS) {
                printf("Hub enumeration interrupted\n");
            }

            break;
        }

        DWORD required = 0;

        SetupDiGetDeviceInterfaceDetailW(
            devices,
            &iface,
            nullptr,
            0,
            &required,
            nullptr
        );

        if (required <
            sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) {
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

            printf(
                "Unable to open hub %lu: %lu\n",
                i,
                GetLastError()
            );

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
    printf("Apple devices found: %u\n", found);
    printf("No system changes made\n");

    return found > 0 ? 0 : 1;
}