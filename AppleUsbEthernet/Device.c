#include "driver.h"
#include "device.tmh"
static NTSTATUS
AppleUsbEthernetReadMacAddress(
    _In_ WDFUSBDEVICE UsbDevice,
    _Out_writes_(6) UCHAR* MacAddress
)

{
    WDF_USB_CONTROL_SETUP_PACKET setupPacket;
    WDF_MEMORY_DESCRIPTOR memoryDescriptor;
    WDF_REQUEST_SEND_OPTIONS options;

    UCHAR buffer[64] = { 0 };
    ULONG bytesTransferred = 0;
    NTSTATUS status;

    WDF_USB_CONTROL_SETUP_PACKET_INIT_VENDOR(
        &setupPacket,
        BmRequestDeviceToHost,
        BmRequestToDevice,
        0x00,
        0x0000,
        0x0002
    );

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(
        &memoryDescriptor,
        buffer,
        sizeof(buffer)
    );

    WDF_REQUEST_SEND_OPTIONS_INIT(
        &options,
        WDF_REQUEST_SEND_OPTION_TIMEOUT
    );

    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(
        &options,
        WDF_REL_TIMEOUT_IN_MS(3000)
    );

    TraceEvents(
        TRACE_LEVEL_INFORMATION,
        TRACE_DEVICE,
        "Requesting Apple USB Ethernet MAC address"
    );

    status = WdfUsbTargetDeviceSendControlTransferSynchronously(
        UsbDevice,
        NULL,
        &options,
        &setupPacket,
        &memoryDescriptor,
        &bytesTransferred
    );

    if (!NT_SUCCESS(status)) {

        TraceEvents(
            TRACE_LEVEL_ERROR,
            TRACE_DEVICE,
            "MAC request failed: 0x%08X",
            (unsigned int)status
        );

        return status;
    }

    TraceEvents(
        TRACE_LEVEL_INFORMATION,
        TRACE_DEVICE,
        "MAC request returned %u bytes",
        (unsigned int)bytesTransferred
    );

    if (bytesTransferred != 6) {

        TraceEvents(
            TRACE_LEVEL_ERROR,
            TRACE_DEVICE,
            "Unexpected MAC response length"
        );

        return STATUS_DEVICE_DATA_ERROR;
    }

    TraceEvents(
        TRACE_LEVEL_INFORMATION,
        TRACE_DEVICE,
        "MAC address: %02X:%02X:%02X:%02X:%02X:%02X",
        (unsigned int)buffer[0],
        (unsigned int)buffer[1],
        (unsigned int)buffer[2],
        (unsigned int)buffer[3],
        (unsigned int)buffer[4],
        (unsigned int)buffer[5]
    );
    CopyMemory(MacAddress, buffer, 6);
    return STATUS_SUCCESS;
}
static USHORT
AppleUsbEthernetReadLe16(
    _In_reads_(2) const UCHAR* Buffer
)
{
    return (USHORT)(
        (USHORT)Buffer[0] |
        ((USHORT)Buffer[1] << 8)
        );
}


static NTSTATUS
AppleUsbEthernetInspectNcm(
    _In_reads_bytes_(Length) const UCHAR* Buffer,
    _In_ ULONG Length
)
{
    ULONG headerLength;
    ULONG sequence;
    ULONG blockLength;
    ULONG ndpOffset;
    ULONG ndpLength;
    ULONG frameCount = 0;
    ULONG limit;

    if (Length < 108) {
        return STATUS_DEVICE_DATA_ERROR;
    }

    if (Buffer[0] != 0x4E ||
        Buffer[1] != 0x43 ||
        Buffer[2] != 0x4D ||
        Buffer[3] != 0x48) {

        return STATUS_DEVICE_DATA_ERROR;
    }

    headerLength = AppleUsbEthernetReadLe16(Buffer + 4);
    sequence = AppleUsbEthernetReadLe16(Buffer + 6);
    blockLength = AppleUsbEthernetReadLe16(Buffer + 8);
    ndpOffset = AppleUsbEthernetReadLe16(Buffer + 10);

    TraceEvents(
        TRACE_LEVEL_INFORMATION,
        TRACE_DEVICE,
        "NCM header: Length=%u Sequence=%u Block=%u NDP=%u",
        (unsigned int)headerLength,
        (unsigned int)sequence,
        (unsigned int)blockLength,
        (unsigned int)ndpOffset
    );

    if (headerLength != 12 || ndpOffset != 12) {
        return STATUS_DEVICE_DATA_ERROR;
    }

    limit = Length;

    if (blockLength != 0) {

        if (blockLength < 108 || blockLength > Length) {
            return STATUS_DEVICE_DATA_ERROR;
        }

        limit = blockLength;
    }

    //
    // Validate NCM0 datagram pointer table.
    //
    if (Buffer[12] != 0x4E ||
        Buffer[13] != 0x43 ||
        Buffer[14] != 0x4D ||
        Buffer[15] != 0x30) {

        return STATUS_DEVICE_DATA_ERROR;
    }

    ndpLength = AppleUsbEthernetReadLe16(Buffer + 16);

    TraceEvents(
        TRACE_LEVEL_INFORMATION,
        TRACE_DEVICE,
        "NCM0 table length=%u",
        (unsigned int)ndpLength
    );

    //
    // Inspect the fixed Apple datagram pointer area.
    //
    for (ULONG i = 0; i < 22; i++) {

        ULONG entry = 20 + i * 4;

        ULONG frameOffset =
            AppleUsbEthernetReadLe16(Buffer + entry);

        ULONG frameLength =
            AppleUsbEthernetReadLe16(Buffer + entry + 2);

        ULONG etherType;
        const UCHAR* frame;

        if (frameOffset == 0 && frameLength == 0) {

            TraceEvents(
                TRACE_LEVEL_INFORMATION,
                TRACE_DEVICE,
                "NCM inspection complete: %u Ethernet frames",
                (unsigned int)frameCount
            );

            return STATUS_SUCCESS;
        }

        if (frameOffset < 108 ||
            frameOffset >= limit ||
            frameLength < 14 ||
            frameLength > limit - frameOffset) {

            TraceEvents(
                TRACE_LEVEL_ERROR,
                TRACE_DEVICE,
                "Invalid Ethernet datagram boundaries"
            );

            return STATUS_DEVICE_DATA_ERROR;
        }

        frame = Buffer + frameOffset;

        etherType =
            ((ULONG)frame[12] << 8) | frame[13];

        frameCount++;

        TraceEvents(
            TRACE_LEVEL_INFORMATION,
            TRACE_DEVICE,
            "Ethernet frame=%u Offset=%u Length=%u EtherType=0x%04X",
            (unsigned int)frameCount,
            (unsigned int)frameOffset,
            (unsigned int)frameLength,
            (unsigned int)etherType
        );
    }

    return STATUS_DEVICE_DATA_ERROR;
}
static NTSTATUS
AppleUsbEthernetProbeRx(
    _In_ WDFUSBPIPE BulkInPipe
)
{
    WDFMEMORY memory;
    WDF_MEMORY_DESCRIPTOR memoryDescriptor;
    WDF_REQUEST_SEND_OPTIONS options;

    PVOID rawBuffer;
    PUCHAR buffer;
    ULONG bytesRead;
    NTSTATUS status;

    status = WdfMemoryCreate(
        WDF_NO_OBJECT_ATTRIBUTES,
        NonPagedPool,
        0,
        65536,
        &memory,
        &rawBuffer
    );

    if (!NT_SUCCESS(status)) {
        return status;
    }

    buffer = (PUCHAR)rawBuffer;

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(
        &memoryDescriptor,
        buffer,
        65536
    );

    WDF_REQUEST_SEND_OPTIONS_INIT(
        &options,
        WDF_REQUEST_SEND_OPTION_TIMEOUT
    );

    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(
        &options,
        WDF_REL_TIMEOUT_IN_MS(1000)
    );

    TraceEvents(
        TRACE_LEVEL_INFORMATION,
        TRACE_DEVICE,
        "Starting USB receive probe"
    );

    for (ULONG attempt = 0; attempt < 4; attempt++) {

        bytesRead = 0;

        status = WdfUsbTargetPipeReadSynchronously(
            BulkInPipe,
            NULL,
            &options,
            &memoryDescriptor,
            &bytesRead
        );

        TraceEvents(
            TRACE_LEVEL_INFORMATION,
            TRACE_DEVICE,
            "RX attempt=%u Status=0x%08X Bytes=%u",
            (unsigned int)(attempt + 1),
            (unsigned int)status,
            (unsigned int)bytesRead
        );

        if (!NT_SUCCESS(status)) {
            continue;
        }

        if (bytesRead >= 4) {

            TraceEvents(
                TRACE_LEVEL_INFORMATION,
                TRACE_DEVICE,
                "RX header: %02X %02X %02X %02X",
                (unsigned int)buffer[0],
                (unsigned int)buffer[1],
                (unsigned int)buffer[2],
                (unsigned int)buffer[3]
            );

            if (bytesRead == 4 &&
                buffer[0] == 0x00 &&
                buffer[1] == 0x01) {

                TraceEvents(
                    TRACE_LEVEL_INFORMATION,
                    TRACE_DEVICE,
                    "Apple USB control frame received"
                );

                continue;
            }

            if (bytesRead >= 12 &&
                buffer[0] == 0x4E &&
                buffer[1] == 0x43 &&
                buffer[2] == 0x4D &&
                buffer[3] == 0x48) {

                TraceEvents(
                    TRACE_LEVEL_INFORMATION,
                    TRACE_DEVICE,
                    "NCM transfer block signature detected"
                );

                status = AppleUsbEthernetInspectNcm(
                    buffer,
                    bytesRead
                );

                TraceEvents(
                    TRACE_LEVEL_INFORMATION,
                    TRACE_DEVICE,
                    "NCM inspection status: 0x%08X",
                    (unsigned int)status
                );

                break;
            }
        }
    }

    WdfObjectDelete(memory);

    return status;
}
static NTSTATUS
AppleUsbEthernetSendDhcpDiscover(
    _In_ WDFUSBPIPE BulkOutPipe,
    _In_reads_(6) const UCHAR* MacAddress
)
{
    UCHAR frame[342] = { 0 };

    PUCHAR ip = frame + 14;
    PUCHAR udp = ip + 20;
    PUCHAR dhcp = udp + 8;

    ULONG sum = 0;
    USHORT checksum;
    ULONG bytesWritten = 0;
    NTSTATUS status;

    WDF_MEMORY_DESCRIPTOR memoryDescriptor;
    WDF_REQUEST_SEND_OPTIONS options;

    //
    // Ethernet header.
    //
    for (ULONG i = 0; i < 6; i++) {
        frame[i] = 0xFF;
        frame[6 + i] = MacAddress[i];
    }

    frame[12] = 0x08;
    frame[13] = 0x00;

    //
    // IPv4 header: 0.0.0.0 -> 255.255.255.255.
    //
    ip[0] = 0x45;
    ip[2] = 0x01;
    ip[3] = 0x48;
    ip[8] = 64;
    ip[9] = 17;

    ip[16] = 255;
    ip[17] = 255;
    ip[18] = 255;
    ip[19] = 255;

    for (ULONG i = 0; i < 20; i += 2) {
        sum += ((ULONG)ip[i] << 8) | ip[i + 1];
    }

    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }

    checksum = (USHORT)(~sum);

    ip[10] = (UCHAR)(checksum >> 8);
    ip[11] = (UCHAR)checksum;

    //
    // UDP: client port 68 -> server port 67.
    //
    udp[1] = 68;
    udp[3] = 67;
    udp[4] = 0x01;
    udp[5] = 0x34;

    //
    // DHCP Discover message.
    //
    dhcp[0] = 1;
    dhcp[1] = 1;
    dhcp[2] = 6;

    // Diagnostic transaction ID: 0x41554231.
    dhcp[4] = 0x41;
    dhcp[5] = 0x55;
    dhcp[6] = 0x42;
    dhcp[7] = 0x31;

    dhcp[10] = 0x80;

    CopyMemory(dhcp + 28, MacAddress, 6);

    // DHCP magic cookie.
    dhcp[236] = 99;
    dhcp[237] = 130;
    dhcp[238] = 83;
    dhcp[239] = 99;

    // Option 53: DHCP Discover.
    dhcp[240] = 53;
    dhcp[241] = 1;
    dhcp[242] = 1;

    // Option 61: client identifier.
    dhcp[243] = 61;
    dhcp[244] = 7;
    dhcp[245] = 1;

    CopyMemory(dhcp + 246, MacAddress, 6);

    // End of options.
    dhcp[252] = 255;

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(
        &memoryDescriptor,
        frame,
        sizeof(frame)
    );

    WDF_REQUEST_SEND_OPTIONS_INIT(
        &options,
        WDF_REQUEST_SEND_OPTION_TIMEOUT
    );

    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(
        &options,
        WDF_REL_TIMEOUT_IN_MS(2000)
    );

    TraceEvents(
        TRACE_LEVEL_INFORMATION,
        TRACE_DEVICE,
        "Sending DHCP Discover XID=0x41554231"
    );

    status = WdfUsbTargetPipeWriteSynchronously(
        BulkOutPipe,
        NULL,
        &options,
        &memoryDescriptor,
        &bytesWritten
    );

    TraceEvents(
        TRACE_LEVEL_INFORMATION,
        TRACE_DEVICE,
        "DHCP TX status=0x%08X Bytes=%u",
        (unsigned int)status,
        (unsigned int)bytesWritten
    );

    if (NT_SUCCESS(status) &&
        bytesWritten != sizeof(frame)) {

        return STATUS_DEVICE_DATA_ERROR;
    }

    return status;
}
static NTSTATUS
AppleUsbEthernetInitializeDataPath(
    _In_ WDFUSBDEVICE UsbDevice,
    _In_ WDFUSBINTERFACE UsbInterface,
    _In_reads_(6) const UCHAR* MacAddress
)
{
    WDF_USB_CONTROL_SETUP_PACKET setupPacket;
    WDF_REQUEST_SEND_OPTIONS options;
    WDF_USB_INTERFACE_SELECT_SETTING_PARAMS settingParams;
    WDF_MEMORY_DESCRIPTOR memoryDescriptor;

    NTSTATUS status;
    ULONG bytesTransferred = 0;
    UCHAR pipeCount;
    UCHAR carrierBuffer[64] = { 0 };

    BOOLEAN bulkInFound = FALSE;
    BOOLEAN bulkOutFound = FALSE;
    WDFUSBPIPE bulkInPipe = NULL;
    WDFUSBPIPE bulkOutPipe = NULL;
    BOOLEAN carrierUp;

    //
    // Enable Apple NCM mode.
    //
    WDF_USB_CONTROL_SETUP_PACKET_INIT_VENDOR(
        &setupPacket,
        BmRequestHostToDevice,
        BmRequestToInterface,
        0x04,
        0x0000,
        0x0002
    );

    WDF_REQUEST_SEND_OPTIONS_INIT(
        &options,
        WDF_REQUEST_SEND_OPTION_TIMEOUT
    );

    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(
        &options,
        WDF_REL_TIMEOUT_IN_MS(3000)
    );

    TraceEvents(
        TRACE_LEVEL_INFORMATION,
        TRACE_DEVICE,
        "Enabling Apple NCM mode"
    );

    status = WdfUsbTargetDeviceSendControlTransferSynchronously(
        UsbDevice,
        NULL,
        &options,
        &setupPacket,
        NULL,
        &bytesTransferred
    );

    if (!NT_SUCCESS(status)) {

        TraceEvents(
            TRACE_LEVEL_ERROR,
            TRACE_DEVICE,
            "NCM enable failed: 0x%08X",
            (unsigned int)status
        );

        return status;
    }

    TraceEvents(
        TRACE_LEVEL_INFORMATION,
        TRACE_DEVICE,
        "NCM mode enabled successfully"
    );

    //
    // Select alternate setting 1.
    //
    if (WdfUsbInterfaceGetNumSettings(UsbInterface) < 2) {
        return STATUS_NOT_SUPPORTED;
    }

    WDF_USB_INTERFACE_SELECT_SETTING_PARAMS_INIT_SETTING(
        &settingParams,
        1
    );

    status = WdfUsbInterfaceSelectSetting(
        UsbInterface,
        WDF_NO_OBJECT_ATTRIBUTES,
        &settingParams
    );

    if (!NT_SUCCESS(status)) {

        TraceEvents(
            TRACE_LEVEL_ERROR,
            TRACE_DEVICE,
            "Alternate setting selection failed: 0x%08X",
            (unsigned int)status
        );

        return status;
    }

    TraceEvents(
        TRACE_LEVEL_INFORMATION,
        TRACE_DEVICE,
        "Alternate setting 1 selected"
    );

    //
    // Discover configured USB pipes.
    //
    pipeCount = WdfUsbInterfaceGetNumConfiguredPipes(
        UsbInterface
    );

    TraceEvents(
        TRACE_LEVEL_INFORMATION,
        TRACE_DEVICE,
        "Configured pipes: %u",
        (unsigned int)pipeCount
    );

    for (UCHAR i = 0; i < pipeCount; i++) {

        WDF_USB_PIPE_INFORMATION pipeInfo;
        WDFUSBPIPE pipe;

        WDF_USB_PIPE_INFORMATION_INIT(&pipeInfo);

        pipe = WdfUsbInterfaceGetConfiguredPipe(
            UsbInterface,
            i,
            &pipeInfo
        );

        if (pipe == NULL) {
            continue;
        }

        TraceEvents(
            TRACE_LEVEL_INFORMATION,
            TRACE_DEVICE,
            "Pipe=%u Endpoint=0x%02X Type=%u MaxPacket=%u",
            (unsigned int)i,
            (unsigned int)pipeInfo.EndpointAddress,
            (unsigned int)pipeInfo.PipeType,
            (unsigned int)pipeInfo.MaximumPacketSize
        );

        if (pipeInfo.PipeType == WdfUsbPipeTypeBulk) {

            if (pipeInfo.EndpointAddress & 0x80) {
                bulkInFound = TRUE;
                bulkInPipe = pipe;
            }
            else {
                bulkOutFound = TRUE;
                bulkOutPipe = pipe;
            }
        }
    }

    if (!bulkInFound || !bulkOutFound) {

        TraceEvents(
            TRACE_LEVEL_ERROR,
            TRACE_DEVICE,
            "Required bulk endpoints not found"
        );

        return STATUS_NOT_SUPPORTED;
    }

    TraceEvents(
        TRACE_LEVEL_INFORMATION,
        TRACE_DEVICE,
        "Both bulk endpoints validated"
    );

    //
    // Query Apple Ethernet carrier status.
    //
    WDF_USB_CONTROL_SETUP_PACKET_INIT_VENDOR(
        &setupPacket,
        BmRequestDeviceToHost,
        BmRequestToDevice,
        0x45,
        0x0000,
        0x0002
    );

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(
        &memoryDescriptor,
        carrierBuffer,
        sizeof(carrierBuffer)
    );

    bytesTransferred = 0;

    status = WdfUsbTargetDeviceSendControlTransferSynchronously(
        UsbDevice,
        NULL,
        &options,
        &setupPacket,
        &memoryDescriptor,
        &bytesTransferred
    );

    if (!NT_SUCCESS(status)) {

        TraceEvents(
            TRACE_LEVEL_ERROR,
            TRACE_DEVICE,
            "Carrier request failed: 0x%08X",
            (unsigned int)status
        );

        return status;
    }

    TraceEvents(
        TRACE_LEVEL_INFORMATION,
        TRACE_DEVICE,
        "Carrier response length: %u",
        (unsigned int)bytesTransferred
    );

    if (bytesTransferred == 0) {
        return STATUS_DEVICE_DATA_ERROR;
    }

    for (ULONG i = 0; i < bytesTransferred; i++) {

        TraceEvents(
            TRACE_LEVEL_INFORMATION,
            TRACE_DEVICE,
            "Carrier byte[%u] = 0x%02X",
            (unsigned int)i,
            (unsigned int)carrierBuffer[i]
        );
    }

    carrierUp = (bytesTransferred == 1)
        ? (carrierBuffer[0] == 0x04)
        : (carrierBuffer[1] == 0x04);

    TraceEvents(
        TRACE_LEVEL_INFORMATION,
        TRACE_DEVICE,
        "Carrier active: %u",
        (unsigned int)carrierUp
    );
    status = AppleUsbEthernetProbeRx(bulkInPipe);

    TraceEvents(
        TRACE_LEVEL_INFORMATION,
        TRACE_DEVICE,
        "RX probe completed: 0x%08X",
        (unsigned int)status
    );
    if (carrierUp) {

        status = AppleUsbEthernetSendDhcpDiscover(
            bulkOutPipe,
            MacAddress
        );

        if (NT_SUCCESS(status)) {

            status = AppleUsbEthernetProbeRx(bulkInPipe);

            TraceEvents(
                TRACE_LEVEL_INFORMATION,
                TRACE_DEVICE,
                "Post-transmission RX status: 0x%08X",
                (unsigned int)status
            );
        }
    }
    return STATUS_SUCCESS;
}
NTSTATUS
AppleUsbEthernetCreateDevice(
    _Inout_ PWDFDEVICE_INIT DeviceInit
)
{
    WDF_OBJECT_ATTRIBUTES deviceAttributes;
    WDF_PNPPOWER_EVENT_CALLBACKS pnpCallbacks;
    PDEVICE_CONTEXT deviceContext;
    WDFDEVICE device;
    NTSTATUS status;

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCallbacks);

    pnpCallbacks.EvtDevicePrepareHardware =
        AppleUsbEthernetEvtDevicePrepareHardware;

    pnpCallbacks.EvtDeviceReleaseHardware =
        AppleUsbEthernetEvtDeviceReleaseHardware;

    WdfDeviceInitSetPnpPowerEventCallbacks(
        DeviceInit,
        &pnpCallbacks
    );

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(
        &deviceAttributes,
        DEVICE_CONTEXT
    );

    status = WdfDeviceCreate(
        &DeviceInit,
        &deviceAttributes,
        &device
    );

    if (!NT_SUCCESS(status)) {
        return status;
    }

    deviceContext = DeviceGetContext(device);
    deviceContext->PrivateDeviceData = 0;
    deviceContext->UsbDevice = NULL;

    status = WdfDeviceCreateDeviceInterface(
        device,
        &GUID_DEVINTERFACE_AppleUsbEthernet,
        NULL
    );

    if (!NT_SUCCESS(status)) {
        return status;
    }

    return AppleUsbEthernetQueueInitialize(device);
}


NTSTATUS
AppleUsbEthernetEvtDevicePrepareHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated

)
{
    PDEVICE_CONTEXT context;
    WDF_USB_DEVICE_CREATE_CONFIG config;
    USB_DEVICE_DESCRIPTOR descriptor;
    NTSTATUS status;
    UCHAR interfaceCount;
    UCHAR macAddress[6] = { 0 };

    UNREFERENCED_PARAMETER(ResourcesRaw);
    UNREFERENCED_PARAMETER(ResourcesTranslated);

    context = DeviceGetContext(Device);

    if (context->UsbDevice == NULL) {

        WDF_USB_DEVICE_CREATE_CONFIG_INIT(
            &config,
            USBD_CLIENT_CONTRACT_VERSION_602
        );

        status = WdfUsbTargetDeviceCreateWithParameters(
            Device,
            &config,
            WDF_NO_OBJECT_ATTRIBUTES,
            &context->UsbDevice
        );

        if (!NT_SUCCESS(status)) {
            context->UsbDevice = NULL;

            TraceEvents(
                TRACE_LEVEL_ERROR,
                TRACE_DEVICE,
                "USB initialization failed: 0x%08X",
                status
            );

            return status;
        }
    }

    WdfUsbTargetDeviceGetDeviceDescriptor(
        context->UsbDevice,
        &descriptor
    );

    interfaceCount = WdfUsbTargetDeviceGetNumInterfaces(
        context->UsbDevice
    );

    TraceEvents(
        TRACE_LEVEL_INFORMATION,
        TRACE_DEVICE,
        "USB VID=%04X PID=%04X Configurations=%u Interfaces=%u",
        (unsigned int)descriptor.idVendor,
        (unsigned int)descriptor.idProduct,
        (unsigned int)descriptor.bNumConfigurations,
        (unsigned int)interfaceCount
    );

    //
    // Restrict this experimental driver to the tested iPad.
    //
    if (descriptor.idVendor != 0x05AC ||
        descriptor.idProduct != 0x12AB) {

        TraceEvents(
            TRACE_LEVEL_ERROR,
            TRACE_DEVICE,
            "Unsupported Apple USB device"
        );

        return STATUS_NOT_SUPPORTED;
    }

    //
    // Locate the Apple USB Ethernet interface.
    //
    for (UCHAR i = 0; i < interfaceCount; i++) {

        WDFUSBINTERFACE usbInterface;
        USB_INTERFACE_DESCRIPTOR interfaceDescriptor;

        usbInterface = WdfUsbTargetDeviceGetInterface(
            context->UsbDevice,
            i
        );

        if (usbInterface == NULL) {
            continue;
        }

        if (WdfUsbInterfaceGetNumSettings(usbInterface) == 0) {
            continue;
        }

        ZeroMemory(
            &interfaceDescriptor,
            sizeof(interfaceDescriptor)
        );

        WdfUsbInterfaceGetDescriptor(
            usbInterface,
            0,
            &interfaceDescriptor
        );

        TraceEvents(
            TRACE_LEVEL_INFORMATION,
            TRACE_DEVICE,
            "Interface=%u Class=%02X Subclass=%02X Protocol=%02X",
            (unsigned int)interfaceDescriptor.bInterfaceNumber,
            (unsigned int)interfaceDescriptor.bInterfaceClass,
            (unsigned int)interfaceDescriptor.bInterfaceSubClass,
            (unsigned int)interfaceDescriptor.bInterfaceProtocol
        );

        if (interfaceDescriptor.bInterfaceNumber == 0x02 &&
            interfaceDescriptor.bInterfaceClass == 0xFF &&
            interfaceDescriptor.bInterfaceSubClass == 0xFD &&
            interfaceDescriptor.bInterfaceProtocol == 0x01) {

            TraceEvents(
                TRACE_LEVEL_INFORMATION,
                TRACE_DEVICE,
                "Apple USB Ethernet interface validated"
            );

            status = AppleUsbEthernetReadMacAddress(
                context->UsbDevice,
                macAddress
            );

            TraceEvents(
                TRACE_LEVEL_INFORMATION,
                TRACE_DEVICE,
                "MAC discovery completed with status 0x%08X",
                (unsigned int)status
            );
            if (NT_SUCCESS(status)) {

                status = AppleUsbEthernetInitializeDataPath(
                    context->UsbDevice,
                    usbInterface,
                    macAddress
                );

                TraceEvents(
                    TRACE_LEVEL_INFORMATION,
                    TRACE_DEVICE,
                    "Data path initialization status: 0x%08X",
                    (unsigned int)status
                );
            }
            return STATUS_SUCCESS;
        }
    }

    TraceEvents(
        TRACE_LEVEL_ERROR,
        TRACE_DEVICE,
        "Expected Apple USB Ethernet interface not found"
    );

    return STATUS_NOT_SUPPORTED;
}


NTSTATUS
AppleUsbEthernetEvtDeviceReleaseHardware(
    _In_ WDFDEVICE Device,
    _In_ WDFCMRESLIST ResourcesTranslated
)
{
    PDEVICE_CONTEXT context;

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    context = DeviceGetContext(Device);

    if (context->UsbDevice != NULL) {
        WdfObjectDelete(context->UsbDevice);
        context->UsbDevice = NULL;
    }

    return STATUS_SUCCESS;
}