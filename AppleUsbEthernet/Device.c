#include "driver.h"
#include "device.tmh"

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

    return STATUS_SUCCESS;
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