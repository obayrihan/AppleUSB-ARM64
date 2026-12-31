#include <windows.h>
#include <winioctl.h>
#include <setupapi.h>
#include <usb.h>
#include <usbioctl.h>

#include <cstdio>
#include <vector>

#pragma comment(lib, "setupapi.lib")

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

static void InspectConfiguration(
    const std::vector<BYTE>& data
)
{
    if (data.size() < 9 ||
        data[0] < 9 ||
        data[1] != USB_CONFIGURATION_DESCRIPTOR_TYPE) {

        printf("Invalid configuration descriptor\n");
        return;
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
            return;
        }

        const BYTE* d = data.data() + offset;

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
        return;
    }

    ReportCandidate();
}


// Scan every available configuration.

static void ScanConfigurations(
    HANDLE hub,
    ULONG port,
    UCHAR count
)
{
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
            continue;
        }

        if (header.size() < 9 ||
            header[0] < 9 ||
            header[1] != USB_CONFIGURATION_DESCRIPTOR_TYPE) {

            printf("Invalid descriptor header\n");
            continue;
        }

        USHORT totalLength =
            static_cast<USHORT>(
                header[2] | (header[3] << 8)
                );

        if (totalLength < 9) {
            printf("Invalid descriptor length\n");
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
            continue;
        }

        InspectConfiguration(fullDescriptor);
    }
}


// Inspect one USB hub and all its ports.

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

        ScanConfigurations(
            hub,
            port,
            device.bNumConfigurations
        );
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