#include "driver.h"
#include "device.tmh"
#include <string.h>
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
#if 0 // Previous USB transport diagnostics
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
static BOOLEAN
AppleUsbEthernetInspectDhcpOffer(
    _In_reads_bytes_(FrameLength) const UCHAR* Frame,
    _In_ ULONG FrameLength,
    _In_reads_(6) const UCHAR* MacAddress
)
{
    const UCHAR* ip;
    const UCHAR* udp;
    const UCHAR* dhcp;

    ULONG ipHeaderLength;
    ULONG ipTotalLength;
    ULONG udpLength;
    ULONG dhcpLength;
    ULONG offset;

    BOOLEAN offer = FALSE;

    if (FrameLength < 14 + 20 + 8 + 240) {
        return FALSE;
    }

    // IPv4 Ethernet frame.
    if (Frame[12] != 0x08 || Frame[13] != 0x00) {
        return FALSE;
    }

    ip = Frame + 14;

    if ((ip[0] >> 4) != 4 || ip[9] != 17) {
        return FALSE;
    }

    ipHeaderLength = (ip[0] & 0x0F) * 4;
    ipTotalLength = ((ULONG)ip[2] << 8) | ip[3];

    if (ipHeaderLength < 20 ||
        ipTotalLength > FrameLength - 14 ||
        ipTotalLength < ipHeaderLength + 8 + 240) {

        return FALSE;
    }

    // Do not process fragmented IPv4 packets.
    if ((((ULONG)ip[6] << 8) | ip[7]) & 0x3FFF) {
        return FALSE;
    }

    udp = ip + ipHeaderLength;

    // DHCP server port 67 -> client port 68.
    if (udp[0] != 0 || udp[1] != 67 ||
        udp[2] != 0 || udp[3] != 68) {

        return FALSE;
    }

    udpLength = ((ULONG)udp[4] << 8) | udp[5];

    if (udpLength < 248 ||
        udpLength > ipTotalLength - ipHeaderLength) {

        return FALSE;
    }

    dhcp = udp + 8;
    dhcpLength = udpLength - 8;

    // BOOTP reply, Ethernet hardware address.
    if (dhcp[0] != 2 ||
        dhcp[1] != 1 ||
        dhcp[2] != 6) {

        return FALSE;
    }

    // Match our diagnostic transaction ID.
    if (dhcp[4] != 0x41 ||
        dhcp[5] != 0x55 ||
        dhcp[6] != 0x42 ||
        dhcp[7] != 0x31) {

        return FALSE;
    }

    // Match our MAC address.
    for (ULONG i = 0; i < 6; i++) {
        if (dhcp[28 + i] != MacAddress[i]) {
            return FALSE;
        }
    }

    // Validate DHCP magic cookie.
    if (dhcp[236] != 99 ||
        dhcp[237] != 130 ||
        dhcp[238] != 83 ||
        dhcp[239] != 99) {

        return FALSE;
    }

    // Parse DHCP options safely.
    offset = 240;

    while (offset < dhcpLength) {

        UCHAR code = dhcp[offset++];
        ULONG optionLength;

        if (code == 0) {
            continue;
        }

        if (code == 255) {

            if (offer) {

                TraceEvents(
                    TRACE_LEVEL_INFORMATION,
                    TRACE_DEVICE,
                    "DHCP OFFER: IP=%u.%u.%u.%u ServerSource=%u.%u.%u.%u",
                    (unsigned int)dhcp[16],
                    (unsigned int)dhcp[17],
                    (unsigned int)dhcp[18],
                    (unsigned int)dhcp[19],
                    (unsigned int)ip[12],
                    (unsigned int)ip[13],
                    (unsigned int)ip[14],
                    (unsigned int)ip[15]
                );

                return TRUE;
            }

            return FALSE;
        }

        if (offset >= dhcpLength) {
            return FALSE;
        }

        optionLength = dhcp[offset++];

        if (optionLength > dhcpLength - offset) {
            return FALSE;
        }

        // Option 53, value 2 = DHCP Offer.
        if (code == 53 && optionLength == 1) {
            offer = (dhcp[offset] == 2);
        }

        offset += optionLength;
    }

    return FALSE;
}

static NTSTATUS
AppleUsbEthernetInspectNcm(
    _In_reads_bytes_(Length) const UCHAR* Buffer,
    _In_ ULONG Length,
    _In_reads_(6) const UCHAR* MacAddress,
    _Out_ PBOOLEAN OfferFound
)
{
    ULONG headerLength;
    ULONG sequence;
    ULONG blockLength;
    ULONG ndpOffset;
    ULONG ndpLength;
    ULONG frameCount = 0;
    ULONG limit;
    BOOLEAN offerFound = FALSE;

    *OfferFound = FALSE;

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
            *OfferFound = offerFound;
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
        if (etherType == 0x0800) {

            if (AppleUsbEthernetInspectDhcpOffer(
                frame,
                frameLength,
                MacAddress
            )) {
                offerFound = TRUE;
            }
        }
    }

    return STATUS_DEVICE_DATA_ERROR;
}
static NTSTATUS
AppleUsbEthernetProbeRx(
    _In_ WDFUSBPIPE BulkInPipe,
    _In_reads_(6) const UCHAR* MacAddress,
    _In_ BOOLEAN WaitForOffer
)
{
    WDFMEMORY memory;
    WDF_MEMORY_DESCRIPTOR memoryDescriptor;
    WDF_REQUEST_SEND_OPTIONS options;

    PVOID rawBuffer;
    PUCHAR buffer;
    ULONG bytesRead;
    ULONG maxAttempts;

    NTSTATUS status;
    NTSTATUS result = STATUS_IO_TIMEOUT;

    BOOLEAN offerFound;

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

    maxAttempts = WaitForOffer ? 8 : 4;

    TraceEvents(
        TRACE_LEVEL_INFORMATION,
        TRACE_DEVICE,
        "Starting USB receive probe WaitForOffer=%u",
        (unsigned int)WaitForOffer
    );

    for (ULONG attempt = 0; attempt < maxAttempts; attempt++) {

        bytesRead = 0;
        offerFound = FALSE;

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

            if (status == STATUS_IO_TIMEOUT) {
                continue;
            }

            result = status;
            break;
        }

        if (bytesRead < 4 || bytesRead > 65536) {
            continue;
        }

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

            status = AppleUsbEthernetInspectNcm(
                buffer,
                bytesRead,
                MacAddress,
                &offerFound
            );

            TraceEvents(
                TRACE_LEVEL_INFORMATION,
                TRACE_DEVICE,
                "NCM inspection status: 0x%08X",
                (unsigned int)status
            );

            if (!NT_SUCCESS(status)) {
                continue;
            }

            if (!WaitForOffer || offerFound) {

                result = STATUS_SUCCESS;

                if (WaitForOffer) {

                    TraceEvents(
                        TRACE_LEVEL_INFORMATION,
                        TRACE_DEVICE,
                        "Matching DHCP Offer validated"
                    );
                }

                break;
            }
        }
    }

    if (WaitForOffer && !NT_SUCCESS(result)) {

        TraceEvents(
            TRACE_LEVEL_WARNING,
            TRACE_DEVICE,
            "DHCP Offer not received: 0x%08X",
            (unsigned int)result
        );
    }

    WdfObjectDelete(memory);

    return result;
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
#endif

static NTSTATUS
AppleUsbEthernetInitializeDataPath(
    _Inout_ PDEVICE_CONTEXT Context,
    _In_ WDFUSBINTERFACE UsbInterface
)
{
    WDFUSBDEVICE UsbDevice = Context->UsbDevice;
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
    Context->BulkInPipe = bulkInPipe;
    Context->BulkOutPipe = bulkOutPipe;
    InterlockedExchange(&Context->CarrierUp, carrierUp ? 1 : 0);

    TraceEvents(
        TRACE_LEVEL_INFORMATION,
        TRACE_DEVICE,
        "USB data path ready for Windows network queues"
    );

    return STATUS_SUCCESS;
}
EVT_NET_ADAPTER_SET_RECEIVE_FILTER
AppleEvtSetReceiveFilter;

VOID
AppleEvtSetReceiveFilter(
    _In_ NETADAPTER Adapter,
    _In_ NETRECEIVEFILTER ReceiveFilter
)
{
    PDEVICE_CONTEXT context;
    NET_PACKET_FILTER_FLAGS flags;
    const NET_ADAPTER_LINK_LAYER_ADDRESS* addresses;
    SIZE_T count;
    SIZE_T copied = 0;

    context =
        AppleAdapterGetContext(Adapter)->DeviceContext;

    flags =
        NetReceiveFilterGetPacketFilter(ReceiveFilter);

    count =
        NetReceiveFilterGetMulticastAddressCount(ReceiveFilter);

    addresses =
        NetReceiveFilterGetMulticastAddressList(ReceiveFilter);

    AcquireSRWLockExclusive(&context->ReceiveFilterLock);

    context->ReceiveFilterFlags = flags;

    if (addresses != NULL) {

        for (SIZE_T i = 0;
            i < count && copied < APPLE_MAX_MULTICAST_ADDRESSES;
            i++) {

            if (addresses[i].Length == 6) {

                CopyMemory(
                    context->MulticastAddresses[copied],
                    addresses[i].Address,
                    6
                );

                copied++;
            }
        }
    }

    context->MulticastAddressCount = copied;

    ReleaseSRWLockExclusive(&context->ReceiveFilterLock);

    TraceEvents(
        TRACE_LEVEL_INFORMATION,
        TRACE_DEVICE,
        "Receive filter updated: Flags=0x%08X Multicast=%u",
        (unsigned int)flags,
        (unsigned int)copied
    );
}


BOOLEAN
AppleUsbEthernetAcceptRxFrame(
    _In_ PDEVICE_CONTEXT Context,
    _In_reads_bytes_(FrameLength) const UCHAR* Frame,
    _In_ ULONG FrameLength
)
{
    static const UCHAR broadcast[6] = {
        0xFF, 0xFF, 0xFF,
        0xFF, 0xFF, 0xFF
    };

    NET_PACKET_FILTER_FLAGS flags;
    BOOLEAN accepted = FALSE;

    if (FrameLength < 14) {
        return FALSE;
    }

    AcquireSRWLockShared(&Context->ReceiveFilterLock);

    flags = Context->ReceiveFilterFlags;

    if (flags & NetPacketFilterFlagPromiscuous) {

        accepted = TRUE;

    }
    else if (memcmp(Frame, broadcast, 6) == 0) {

        accepted =
            (flags & NetPacketFilterFlagBroadcast) != 0;

    }
    else if (Frame[0] & 0x01) {

        if (flags & NetPacketFilterFlagAllMulticast) {

            accepted = TRUE;

        }
        else if (flags & NetPacketFilterFlagMulticast) {

            for (SIZE_T i = 0;
                i < Context->MulticastAddressCount;
                i++) {

                if (memcmp(
                    Frame,
                    Context->MulticastAddresses[i],
                    6
                ) == 0) {

                    accepted = TRUE;
                    break;
                }
            }
        }

    }
    else if (flags & NetPacketFilterFlagDirected) {

        accepted =
            memcmp(Frame, Context->MacAddress, 6) == 0;
    }

    ReleaseSRWLockShared(&Context->ReceiveFilterLock);

    return accepted;
}
static VOID
AppleUsbEthernetConfigureAdapter(
    _In_ NETADAPTER Adapter,
    _In_reads_(6) const UCHAR* MacAddress
)
{
    NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES filterCapabilities;
    NET_ADAPTER_LINK_LAYER_ADDRESS address;
    NET_ADAPTER_LINK_LAYER_CAPABILITIES linkCapabilities;
    NET_ADAPTER_TX_CAPABILITIES txCapabilities;
    NET_ADAPTER_RX_CAPABILITIES rxCapabilities;

    NET_ADAPTER_LINK_LAYER_ADDRESS_INIT(
        &address,
        6,
        MacAddress
    );

    NetAdapterSetPermanentLinkLayerAddress(
        Adapter,
        &address
    );

    NetAdapterSetCurrentLinkLayerAddress(
        Adapter,
        &address
    );

    NET_ADAPTER_LINK_LAYER_CAPABILITIES_INIT(
        &linkCapabilities,
        480000000ULL,
        480000000ULL
    );

    NetAdapterSetLinkLayerCapabilities(
        Adapter,
        &linkCapabilities
    );

    NetAdapterSetLinkLayerMtuSize(
        Adapter,
        1500
    );

    NET_ADAPTER_TX_CAPABILITIES_INIT(
        &txCapabilities,
        1
    );

    NET_ADAPTER_RX_CAPABILITIES_INIT_SYSTEM_MANAGED(
        &rxCapabilities,
        1514,
        1
    );

    NetAdapterSetDataPathCapabilities(
        Adapter,
        &txCapabilities,
        &rxCapabilities
    );
    NET_ADAPTER_RECEIVE_FILTER_CAPABILITIES_INIT(
        &filterCapabilities,
        AppleEvtSetReceiveFilter
    );

    filterCapabilities.SupportedPacketFilters =
        (NET_PACKET_FILTER_FLAGS)(
            NetPacketFilterFlagDirected |
            NetPacketFilterFlagMulticast |
            NetPacketFilterFlagAllMulticast |
            NetPacketFilterFlagBroadcast |
            NetPacketFilterFlagPromiscuous
            );

    filterCapabilities.MaximumMulticastAddresses =
        APPLE_MAX_MULTICAST_ADDRESSES;

    NetAdapterSetReceiveFilterCapabilities(
        Adapter,
        &filterCapabilities
    );

    TraceEvents(
        TRACE_LEVEL_INFORMATION,
        TRACE_DEVICE,
        "Receive filter capabilities registered"
    );

    TraceEvents(
        TRACE_LEVEL_INFORMATION,
        TRACE_DEVICE,
        "Network adapter capabilities configured"
    );
}
static VOID
AppleUsbEthernetUpdateLinkState(
    _In_ PDEVICE_CONTEXT Context
)
{
    NET_ADAPTER_LINK_STATE linkState;

    if (AppleUsbEthernetIsCarrierUp(Context)) {

        NET_ADAPTER_LINK_STATE_INIT(
            &linkState,
            480000000ULL,
            MediaConnectStateConnected,
            MediaDuplexStateFull,
            NetAdapterPauseFunctionTypeUnsupported,
            NetAdapterAutoNegotiationFlagNone
        );
    }
    else {

        NET_ADAPTER_LINK_STATE_INIT_DISCONNECTED(
            &linkState
        );
    }

    NetAdapterSetLinkState(
        Context->Adapter,
        &linkState
    );

    TraceEvents(
        TRACE_LEVEL_INFORMATION,
        TRACE_DEVICE,
        "Network link state updated: Carrier=%u",
        (unsigned int)AppleUsbEthernetIsCarrierUp(Context)
    );
}
EVT_WDF_TIMER AppleEvtCarrierTimer;
EVT_WDF_DEVICE_D0_ENTRY AppleEvtDeviceD0Entry;
EVT_WDF_DEVICE_D0_EXIT AppleEvtDeviceD0Exit;

VOID
AppleEvtCarrierTimer(
    _In_ WDFTIMER Timer
)
{
    WDFDEVICE device;
    PDEVICE_CONTEXT context;

    WDF_USB_CONTROL_SETUP_PACKET setupPacket;
    WDF_REQUEST_SEND_OPTIONS options;
    WDF_MEMORY_DESCRIPTOR memoryDescriptor;

    UCHAR buffer[64] = { 0 };
    ULONG bytesTransferred = 0;
    NTSTATUS status;

    device = (WDFDEVICE)WdfTimerGetParentObject(Timer);
    context = DeviceGetContext(device);

    if (InterlockedCompareExchange(
        &context->CarrierPollBusy, 1, 0
    ) != 0) {
        return;
    }

    if (context->UsbDevice == NULL) {
        goto Exit;
    }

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
        buffer,
        sizeof(buffer)
    );

    WDF_REQUEST_SEND_OPTIONS_INIT(
        &options,
        WDF_REQUEST_SEND_OPTION_TIMEOUT
    );

    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(
        &options,
        WDF_REL_TIMEOUT_IN_MS(500)
    );

    status = WdfUsbTargetDeviceSendControlTransferSynchronously(
        context->UsbDevice,
        NULL,
        &options,
        &setupPacket,
        &memoryDescriptor,
        &bytesTransferred
    );

    TraceEvents(
        TRACE_LEVEL_INFORMATION,
        TRACE_DEVICE,
        "Carrier poll: Status=0x%08X Bytes=%u Data=%02X %02X %02X %02X",
        (unsigned int)status,
        (unsigned int)bytesTransferred,
        (unsigned int)buffer[0],
        (unsigned int)buffer[1],
        (unsigned int)buffer[2],
        (unsigned int)buffer[3]
    );
    if (NT_SUCCESS(status) && bytesTransferred == 4) {

        LONG newCarrier;
        LONG previousCarrier;

        if (buffer[1] == 0x04) {
            newCarrier = 1;
        }
        else if (buffer[1] == 0x03) {
            newCarrier = 0;
        }
        else {
            goto Exit;
        }

        previousCarrier = InterlockedExchange(
            &context->CarrierUp,
            newCarrier
        );

        if (previousCarrier != newCarrier) {

            TraceEvents(
                TRACE_LEVEL_INFORMATION,
                TRACE_DEVICE,
                "Carrier transition: %u -> %u",
                (unsigned int)previousCarrier,
                (unsigned int)newCarrier
            );

            if (context->Adapter != NULL) {
                AppleUsbEthernetUpdateLinkState(context);
            }
        }
    }
Exit:

    InterlockedExchange(&context->CarrierPollBusy, 0);
}


NTSTATUS
AppleEvtDeviceD0Entry(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE PreviousState
)
{
    PDEVICE_CONTEXT context;

    UNREFERENCED_PARAMETER(PreviousState);

    context = DeviceGetContext(Device);

    if (context->CarrierTimer != NULL) {

        WdfTimerStart(
            context->CarrierTimer,
            WDF_REL_TIMEOUT_IN_MS(2000)
        );
    }

    return STATUS_SUCCESS;
}


NTSTATUS
AppleEvtDeviceD0Exit(
    _In_ WDFDEVICE Device,
    _In_ WDF_POWER_DEVICE_STATE TargetState
)
{
    PDEVICE_CONTEXT context;

    UNREFERENCED_PARAMETER(TargetState);

    context = DeviceGetContext(Device);

    if (context->CarrierTimer != NULL) {
        WdfTimerStop(context->CarrierTimer, TRUE);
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
    NETADAPTER_INIT* adapterInit;
    NET_ADAPTER_DATAPATH_CALLBACKS datapathCallbacks;
    WDF_OBJECT_ATTRIBUTES adapterAttributes;
    WDF_TIMER_CONFIG timerConfig;
    WDF_OBJECT_ATTRIBUTES timerAttributes;
    status = NetDeviceInitConfig(DeviceInit);

    if (!NT_SUCCESS(status)) {

        TraceEvents(
            TRACE_LEVEL_ERROR,
            TRACE_DEVICE,
            "NetDeviceInitConfig failed: 0x%08X",
            (unsigned int)status
        );

        return status;
    }

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnpCallbacks);

    pnpCallbacks.EvtDevicePrepareHardware =
        AppleUsbEthernetEvtDevicePrepareHardware;

    pnpCallbacks.EvtDeviceReleaseHardware =
        AppleUsbEthernetEvtDeviceReleaseHardware;

    pnpCallbacks.EvtDeviceD0Entry =
        AppleEvtDeviceD0Entry;

    pnpCallbacks.EvtDeviceD0Exit =
        AppleEvtDeviceD0Exit;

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
    InitializeSRWLock(&deviceContext->ReceiveFilterLock);

    deviceContext->ReceiveFilterFlags =
        (NET_PACKET_FILTER_FLAGS)0;

    deviceContext->MulticastAddressCount = 0;

    ZeroMemory(
        deviceContext->MulticastAddresses,
        sizeof(deviceContext->MulticastAddresses)
    );
    deviceContext->PrivateDeviceData = 0;
    deviceContext->UsbDevice = NULL;
    deviceContext->Adapter = NULL;
    deviceContext->BulkInPipe = NULL;
    deviceContext->BulkOutPipe = NULL;
    InterlockedExchange(&deviceContext->CarrierUp, 0);
    deviceContext->CarrierTimer = NULL;
    deviceContext->CarrierPollBusy = 0;

    WDF_TIMER_CONFIG_INIT_PERIODIC(
        &timerConfig,
        AppleEvtCarrierTimer,
        2000
    );

    timerConfig.AutomaticSerialization = FALSE;

    WDF_OBJECT_ATTRIBUTES_INIT(&timerAttributes);

    timerAttributes.ParentObject = device;

    status = WdfTimerCreate(
        &timerConfig,
        &timerAttributes,
        &deviceContext->CarrierTimer
    );

    if (!NT_SUCCESS(status)) {
        return status;
    }

    ZeroMemory(
        deviceContext->MacAddress,
        sizeof(deviceContext->MacAddress)
    );

    adapterInit = NetAdapterInitAllocate(device);

    if (adapterInit == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    NET_ADAPTER_DATAPATH_CALLBACKS_INIT(
        &datapathCallbacks,
        AppleEvtCreateTxQueue,
        AppleEvtCreateRxQueue
    );

    NetAdapterInitSetDatapathCallbacks(
        adapterInit,
        &datapathCallbacks
    );

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(
        &adapterAttributes,
        APPLE_ADAPTER_CONTEXT
    );

    status = NetAdapterCreate(
        adapterInit,
        &adapterAttributes,
        &deviceContext->Adapter
    );


    NetAdapterInitFree(adapterInit);

    if (!NT_SUCCESS(status)) {

        TraceEvents(
            TRACE_LEVEL_ERROR,
            TRACE_DEVICE,
            "NetAdapterCreate failed: 0x%08X",
            (unsigned int)status
        );

        return status;
    }
    AppleAdapterGetContext(
        deviceContext->Adapter
    )->DeviceContext = deviceContext;
    TraceEvents(
        TRACE_LEVEL_INFORMATION,
        TRACE_DEVICE,
        "NETADAPTER object created successfully"
    );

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
            if (!NT_SUCCESS(status)) {
                return status;
            }

            CopyMemory(
                context->MacAddress,
                macAddress,
                6
            );

            status = AppleUsbEthernetInitializeDataPath(
                context,
                usbInterface
            );

            TraceEvents(
                TRACE_LEVEL_INFORMATION,
                TRACE_DEVICE,
                "Data path initialization status: 0x%08X",
                (unsigned int)status
            );

            if (!NT_SUCCESS(status)) {
                return status;
            }

            AppleUsbEthernetConfigureAdapter(
                context->Adapter,
                context->MacAddress
            );

            AppleUsbEthernetUpdateLinkState(
                context
            );

            TraceEvents(
                TRACE_LEVEL_INFORMATION,
                TRACE_DEVICE,
                "Starting Windows network adapter"
            );

            status = NetAdapterStart(
                context->Adapter
            );

            TraceEvents(
                TRACE_LEVEL_INFORMATION,
                TRACE_DEVICE,
                "NetAdapterStart returned 0x%08X",
                (unsigned int)status
            );

            return status;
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
    
    if (context->CarrierTimer != NULL) {
        WdfTimerStop(context->CarrierTimer, TRUE);
    }

    if (context->Adapter != NULL) {

        TraceEvents(
            TRACE_LEVEL_INFORMATION,
            TRACE_DEVICE,
            "Stopping Windows network adapter"
        );

        NetAdapterStop(context->Adapter);
    }

    InterlockedExchange(&context->CarrierUp, 0);
    context->BulkInPipe = NULL;
    context->BulkOutPipe = NULL;

    if (context->UsbDevice != NULL) {

        WdfObjectDelete(context->UsbDevice);

        context->UsbDevice = NULL;
    }

    return STATUS_SUCCESS;
}