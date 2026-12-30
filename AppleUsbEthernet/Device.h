#define APPLE_MAX_MULTICAST_ADDRESSES 64
/*++

Module Name:

    device.h

Abstract:

    This file contains the device definitions.

Environment:

    User-mode Driver Framework 2

--*/

#include "public.h"

EXTERN_C_START

//
// The device context performs the same job as
// a WDM device extension in the driver frameworks
//

typedef struct _DEVICE_CONTEXT
{
    ULONG PrivateDeviceData;
    WDFUSBDEVICE UsbDevice;

    NETADAPTER Adapter;

    WDFUSBPIPE BulkInPipe;
    WDFUSBPIPE BulkOutPipe;

    UCHAR MacAddress[6];
    volatile LONG CarrierUp;
    WDFTIMER CarrierTimer;
    volatile LONG CarrierPollBusy;
    SRWLOCK ReceiveFilterLock;

    NET_PACKET_FILTER_FLAGS ReceiveFilterFlags;

    SIZE_T MulticastAddressCount;

    UCHAR MulticastAddresses[APPLE_MAX_MULTICAST_ADDRESSES][6];

} DEVICE_CONTEXT, * PDEVICE_CONTEXT;
static __inline BOOLEAN
AppleUsbEthernetIsCarrierUp(
    _In_ PDEVICE_CONTEXT Context
)
{
    return InterlockedCompareExchange(
        &Context->CarrierUp,
        0,
        0
    ) != 0;
}


WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, DeviceGetContext)
typedef struct _APPLE_ADAPTER_CONTEXT
{
    PDEVICE_CONTEXT DeviceContext;

} APPLE_ADAPTER_CONTEXT, * PAPPLE_ADAPTER_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(
    APPLE_ADAPTER_CONTEXT,
    AppleAdapterGetContext
)
BOOLEAN
AppleUsbEthernetAcceptRxFrame(
    _In_ PDEVICE_CONTEXT Context,
    _In_reads_bytes_(FrameLength) const UCHAR* Frame,
    _In_ ULONG FrameLength
);
EVT_NET_ADAPTER_CREATE_TXQUEUE AppleEvtCreateTxQueue;
EVT_NET_ADAPTER_CREATE_RXQUEUE AppleEvtCreateRxQueue;

//
// Function to initialize the device and its callbacks
//
NTSTATUS
AppleUsbEthernetCreateDevice(
    _Inout_ PWDFDEVICE_INIT DeviceInit
    );

EVT_WDF_DEVICE_PREPARE_HARDWARE
AppleUsbEthernetEvtDevicePrepareHardware;

EVT_WDF_DEVICE_RELEASE_HARDWARE
AppleUsbEthernetEvtDeviceReleaseHardware;

EXTERN_C_END
