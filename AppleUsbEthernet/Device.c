#include "driver.h"
#include "device.tmh"
static NTSTATUS
AppleUsbEthernetReadMacAddress(
    _In_ WDFUSBDEVICE UsbDevice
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
                context->UsbDevice
            );

            TraceEvents(
                TRACE_LEVEL_INFORMATION,
                TRACE_DEVICE,
                "MAC discovery completed with status 0x%08X",
                (unsigned int)status
            );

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