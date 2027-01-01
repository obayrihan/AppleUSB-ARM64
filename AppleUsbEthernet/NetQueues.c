#include "driver.h"
#include <net/virtualaddress.h>
#define APPLE_RX_BUFFER_SIZE 65536
#define APPLE_NCM_MAX_DATAGRAMS 22

typedef struct _APPLE_NET_QUEUE_CONTEXT
{
    PDEVICE_CONTEXT DeviceContext;
    const NET_RING_COLLECTION* Rings;

    NET_EXTENSION VirtualAddressExtension;

    BOOLEAN NotificationEnabled;
    SRWLOCK TxLock;

    WDFREQUEST TxRequest;

    BOOLEAN TxCompleted;
    BOOLEAN TxCanceling;

    ULONG TxSubmittedLength;
    NTSTATUS TxCompletionStatus;

    ULONG64 TxPacketsSent;
    ULONG64 TxPacketsFailed;
    SRWLOCK RxLock;

    WDFMEMORY RxMemory;
    PUCHAR RxBuffer;

    BOOLEAN RxReadPending;
    BOOLEAN RxCompleted;
    BOOLEAN RxCanceling;
    BOOLEAN RxFaulted;

    ULONG RxBytes;
    NTSTATUS RxCompletionStatus;

    ULONG64 RxPacketsReceived;
    ULONG64 RxPacketsDropped;
    ULONG64 RxMalformedBlocks;

} APPLE_NET_QUEUE_CONTEXT, * PAPPLE_NET_QUEUE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(
    APPLE_NET_QUEUE_CONTEXT,
    AppleNetQueueGetContext
)
#define APPLE_ETHERNET_MAX_FRAME 1514
#define APPLE_ETHERNET_MIN_FRAME 60
#define APPLE_ETHERNET_HEADER_SIZE 14

 NTSTATUS
AppleCopyTxPacket(
    _In_ PAPPLE_NET_QUEUE_CONTEXT Context,
    _In_ const NET_PACKET* Packet,
    _Out_writes_bytes_(BufferCapacity) PUCHAR Buffer,
    _In_ ULONG BufferCapacity,
    _Out_ PULONG FrameLength
)
{
    NET_RING* fragmentRing;
    UINT32 fragmentIndex;
    ULONG totalLength = 0;

    *FrameLength = 0;

        fragmentRing =
        Context->Rings->Rings[NetRingTypeFragment];
    fragmentIndex = Packet->FragmentIndex;

    if (Packet->FragmentCount == 0) {
        return STATUS_INVALID_PARAMETER;
    }

    if (fragmentIndex >= fragmentRing->NumberOfElements) {
        return STATUS_INVALID_PARAMETER;
    }

    if (Packet->FragmentCount >
        NetRingGetRangeCount(
            fragmentRing,
            fragmentIndex,
            fragmentRing->EndIndex
        )) {
        return STATUS_INVALID_PARAMETER;
    }

    for (UINT32 i = 0; i < Packet->FragmentCount; i++) {

        const NET_FRAGMENT* fragment;
        const NET_FRAGMENT_VIRTUAL_ADDRESS* address;
        ULONG length;
        ULONG offset;

        fragment = NetRingGetFragmentAtIndex(
            fragmentRing,
            fragmentIndex
        );

        address = NetExtensionGetFragmentVirtualAddress(
            &Context->VirtualAddressExtension,
            fragmentIndex
        );

        length = (ULONG)fragment->ValidLength;
        offset = (ULONG)fragment->Offset;

        if (offset > fragment->Capacity ||
            length > fragment->Capacity - offset) {

            return STATUS_INVALID_PARAMETER;
        }

        if (length > BufferCapacity - totalLength) {
            return STATUS_BUFFER_TOO_SMALL;
        }

        if (length != 0) {

            if (address == NULL ||
                address->VirtualAddress == NULL) {

                return STATUS_INVALID_PARAMETER;
            }

            CopyMemory(
                Buffer + totalLength,
                (PUCHAR)address->VirtualAddress + offset,
                length
            );

            totalLength += length;
        }

        fragmentIndex = NetRingIncrementIndex(
            fragmentRing,
            fragmentIndex
        );
    }

    if (totalLength < APPLE_ETHERNET_HEADER_SIZE ||
        totalLength > APPLE_ETHERNET_MAX_FRAME) {

        return STATUS_INVALID_PARAMETER;
    }

    if (totalLength < APPLE_ETHERNET_MIN_FRAME) {

        if (BufferCapacity < APPLE_ETHERNET_MIN_FRAME) {
            return STATUS_BUFFER_TOO_SMALL;
        }

        ZeroMemory(
            Buffer + totalLength,
            APPLE_ETHERNET_MIN_FRAME - totalLength
        );

        totalLength = APPLE_ETHERNET_MIN_FRAME;
    }

    *FrameLength = totalLength;

    return STATUS_SUCCESS;
}
 NTSTATUS
AppleSendTxFrame(
    _In_ PDEVICE_CONTEXT DeviceContext,
    _In_reads_bytes_(FrameLength) PUCHAR Frame,
    _In_ ULONG FrameLength
)
{
    WDF_MEMORY_DESCRIPTOR memoryDescriptor;
    WDF_REQUEST_SEND_OPTIONS options;
    ULONG bytesWritten = 0;
    NTSTATUS status;

    if (DeviceContext->BulkOutPipe == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    if (!AppleUsbEthernetIsCarrierUp(DeviceContext)) {
        return STATUS_DEVICE_NOT_READY;
    }

    if (FrameLength < APPLE_ETHERNET_MIN_FRAME ||
        FrameLength > APPLE_ETHERNET_MAX_FRAME) {

        return STATUS_INVALID_PARAMETER;
    }

    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(
        &memoryDescriptor,
        Frame,
        FrameLength
    );

    WDF_REQUEST_SEND_OPTIONS_INIT(
        &options,
        WDF_REQUEST_SEND_OPTION_TIMEOUT
    );

    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(
        &options,
        WDF_REL_TIMEOUT_IN_MS(1000)
    );

    status = WdfUsbTargetPipeWriteSynchronously(
        DeviceContext->BulkOutPipe,
        NULL,
        &options,
        &memoryDescriptor,
        &bytesWritten
    );

    if (!NT_SUCCESS(status)) {
        return status;
    }

    if (bytesWritten != FrameLength) {
        return STATUS_DEVICE_DATA_ERROR;
    }

    return STATUS_SUCCESS;
}
 EVT_WDF_REQUEST_COMPLETION_ROUTINE AppleTxUsbCompletion;

 VOID
     AppleTxUsbCompletion(
         _In_ WDFREQUEST Request,
         _In_ WDFIOTARGET Target,
         _In_ PWDF_REQUEST_COMPLETION_PARAMS Params,
         _In_ WDFCONTEXT CompletionContext
     )
 {
     NETPACKETQUEUE queue;
     PAPPLE_NET_QUEUE_CONTEXT context;
     NTSTATUS status;

     UNREFERENCED_PARAMETER(Target);

     queue = (NETPACKETQUEUE)CompletionContext;
     context = AppleNetQueueGetContext(queue);

     status = Params->IoStatus.Status;

     AcquireSRWLockExclusive(&context->TxLock);

     if (NT_SUCCESS(status)) {

         if (Params->Parameters.Usb.Completion == NULL ||
             Params->Parameters.Usb.Completion
             ->Parameters.PipeWrite.Length
             != context->TxSubmittedLength) {

             status = STATUS_DEVICE_DATA_ERROR;
         }
     }

     context->TxCompletionStatus = status;
     context->TxRequest = NULL;
     context->TxCompleted = TRUE;

     if (context->NotificationEnabled) {

         context->NotificationEnabled = FALSE;

         NetTxQueueNotifyMoreCompletedPacketsAvailable(
             queue
         );
     }

     ReleaseSRWLockExclusive(&context->TxLock);

     WdfObjectDelete(Request);

     WdfObjectDereference(queue);
 }
 static NTSTATUS
     AppleSubmitTxFrame(
         _In_ NETPACKETQUEUE Queue,
         _In_reads_bytes_(FrameLength) const UCHAR* Frame,
         _In_ ULONG FrameLength
     )
 {
     PAPPLE_NET_QUEUE_CONTEXT context;
     WDFUSBPIPE pipe;
     WDFIOTARGET target;

     WDFREQUEST request;
     WDFMEMORY memory;

     WDF_OBJECT_ATTRIBUTES attributes;
     WDF_REQUEST_SEND_OPTIONS options;

     PVOID buffer;
     NTSTATUS status;

     context = AppleNetQueueGetContext(Queue);
     pipe = context->DeviceContext->BulkOutPipe;

     if (pipe == NULL ||
         !AppleUsbEthernetIsCarrierUp(context->DeviceContext)){
         return STATUS_DEVICE_NOT_READY;
     }

     if (FrameLength < APPLE_ETHERNET_MIN_FRAME ||
         FrameLength > APPLE_ETHERNET_MAX_FRAME) {

         return STATUS_INVALID_PARAMETER;
     }

     target = WdfUsbTargetPipeGetIoTarget(pipe);

     status = WdfRequestCreate(
         WDF_NO_OBJECT_ATTRIBUTES,
         target,
         &request
     );

     if (!NT_SUCCESS(status)) {
         return status;
     }

     WDF_OBJECT_ATTRIBUTES_INIT(&attributes);

     attributes.ParentObject = request;

     status = WdfMemoryCreate(
         &attributes,
         NonPagedPoolNx,
         0,
         FrameLength,
         &memory,
         &buffer
     );

     if (!NT_SUCCESS(status)) {
         WdfObjectDelete(request);
         return status;
     }

     CopyMemory(buffer, Frame, FrameLength);

     status = WdfUsbTargetPipeFormatRequestForWrite(
         pipe,
         request,
         memory,
         NULL
     );

     if (!NT_SUCCESS(status)) {
         WdfObjectDelete(request);
         return status;
     }

     status = WdfRequestAllocateTimer(request);

     if (!NT_SUCCESS(status)) {
         WdfObjectDelete(request);
         return status;
     }

     WdfRequestSetCompletionRoutine(
         request,
         AppleTxUsbCompletion,
         Queue
     );

     WDF_REQUEST_SEND_OPTIONS_INIT(
         &options,
         WDF_REQUEST_SEND_OPTION_TIMEOUT
     );

     WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(
         &options,
         WDF_REL_TIMEOUT_IN_MS(1000)
     );

     WdfObjectReference(Queue);

     AcquireSRWLockExclusive(&context->TxLock);

     context->TxRequest = request;
     context->TxCompleted = FALSE;
     context->TxSubmittedLength = FrameLength;

     ReleaseSRWLockExclusive(&context->TxLock);

     if (!WdfRequestSend(request, target, &options)) {

         status = WdfRequestGetStatus(request);

         AcquireSRWLockExclusive(&context->TxLock);

         context->TxRequest = NULL;

         ReleaseSRWLockExclusive(&context->TxLock);

         WdfObjectDelete(request);
         WdfObjectDereference(Queue);

         return status;
     }

     return STATUS_SUCCESS;
 }
EVT_PACKET_QUEUE_ADVANCE AppleEvtTxAdvance;
EVT_PACKET_QUEUE_ADVANCE AppleEvtRxAdvance;
EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED AppleEvtQueueNotification;
EVT_PACKET_QUEUE_CANCEL AppleEvtQueueCancel;


VOID
AppleEvtTxAdvance(
    _In_ NETPACKETQUEUE PacketQueue
)
{
    PAPPLE_NET_QUEUE_CONTEXT context;
    NET_RING* packetRing;
    NET_RING* fragmentRing;

    BOOLEAN completed;
    NTSTATUS completionStatus;

    context = AppleNetQueueGetContext(PacketQueue);

    packetRing =
        context->Rings->Rings[NetRingTypePacket];

    fragmentRing =
        context->Rings->Rings[NetRingTypeFragment];

    AcquireSRWLockExclusive(&context->TxLock);

    if (context->TxRequest != NULL) {

        ReleaseSRWLockExclusive(&context->TxLock);
        return;
    }

    completed = context->TxCompleted;
    completionStatus = context->TxCompletionStatus;

    context->TxCompleted = FALSE;

    ReleaseSRWLockExclusive(&context->TxLock);

    if (completed) {

        if (NT_SUCCESS(completionStatus)) {
            context->TxPacketsSent++;
        }
        else {
            context->TxPacketsFailed++;
        }

        fragmentRing->BeginIndex = fragmentRing->NextIndex;
        packetRing->BeginIndex = packetRing->NextIndex;
    }

    while (packetRing->NextIndex != packetRing->EndIndex) {

        NET_PACKET* packet;
        UCHAR frame[APPLE_ETHERNET_MAX_FRAME];
        ULONG frameLength = 0;
        NTSTATUS status;

        packet = NetRingGetPacketAtIndex(
            packetRing,
            packetRing->NextIndex
        );

        status = STATUS_CANCELLED;

        if (!packet->Ignore && !context->TxCanceling) {

            status = AppleCopyTxPacket(
                context,
                packet,
                frame,
                sizeof(frame),
                &frameLength
            );
        }

        if (!packet->Ignore && packet->FragmentCount != 0) {

            fragmentRing->NextIndex = NetRingAdvanceIndex(
                fragmentRing,
                packet->FragmentIndex,
                packet->FragmentCount
            );
        }

        packetRing->NextIndex = NetRingIncrementIndex(
            packetRing,
            packetRing->NextIndex
        );

        if (NT_SUCCESS(status)) {

            status = AppleSubmitTxFrame(
                PacketQueue,
                frame,
                frameLength
            );

            if (NT_SUCCESS(status)) {
                return;
            }
        }

        if (!packet->Ignore) {
            context->TxPacketsFailed++;
        }

        fragmentRing->BeginIndex = fragmentRing->NextIndex;
        packetRing->BeginIndex = packetRing->NextIndex;
    }
}

static BOOLEAN
AppleIndicateRxFrame(
    _In_ PAPPLE_NET_QUEUE_CONTEXT Context,
    _In_reads_bytes_(FrameLength) const UCHAR* Frame,
    _In_ ULONG FrameLength
)
{
    NET_RING* packetRing;
    NET_RING* fragmentRing;

    NET_PACKET* packet;
    NET_FRAGMENT* fragment;

    const NET_FRAGMENT_VIRTUAL_ADDRESS* address;

    UINT32 packetIndex;
    UINT32 fragmentIndex;

    packetRing =
        Context->Rings->Rings[NetRingTypePacket];

    fragmentRing =
        Context->Rings->Rings[NetRingTypeFragment];

    if (packetRing->BeginIndex == packetRing->EndIndex ||
        fragmentRing->BeginIndex == fragmentRing->EndIndex) {

        return FALSE;
    }

    if (FrameLength < APPLE_ETHERNET_HEADER_SIZE ||
        FrameLength > APPLE_ETHERNET_MAX_FRAME) {

        return FALSE;
    }
    if (!AppleUsbEthernetAcceptRxFrame(
        Context->DeviceContext,
        Frame,
        FrameLength
    )) {
        return FALSE;
    }
    packetIndex = packetRing->BeginIndex;
    fragmentIndex = fragmentRing->BeginIndex;

    packet = NetRingGetPacketAtIndex(
        packetRing,
        packetIndex
    );

    fragment = NetRingGetFragmentAtIndex(
        fragmentRing,
        fragmentIndex
    );

    address = NetExtensionGetFragmentVirtualAddress(
        &Context->VirtualAddressExtension,
        fragmentIndex
    );

    if (address == NULL ||
        address->VirtualAddress == NULL ||
        FrameLength > fragment->Capacity) {

        return FALSE;
    }

    CopyMemory(
        address->VirtualAddress,
        Frame,
        FrameLength
    );

    fragment->Offset = 0;
    fragment->ValidLength = FrameLength;

    packet->FragmentIndex = fragmentIndex;
    packet->FragmentCount = 1;
    packet->Ignore = 0;

    packet->Layout.Layer2Type =
        NetPacketLayer2TypeEthernet;

    packet->Layout.Layer2HeaderLength = 14;

    packet->Layout.Layer3Type = 0;
    packet->Layout.Layer3HeaderLength = 0;

    packet->Layout.Layer4Type = 0;
    packet->Layout.Layer4HeaderLength = 0;

    fragmentRing->BeginIndex = NetRingIncrementIndex(
        fragmentRing,
        fragmentIndex
    );

    packetRing->BeginIndex = NetRingIncrementIndex(
        packetRing,
        packetIndex
    );

    fragmentRing->NextIndex = fragmentRing->BeginIndex;
    packetRing->NextIndex = packetRing->BeginIndex;

    return TRUE;
}
static USHORT
AppleNcmRead16(
    _In_reads_(2) const UCHAR* Buffer
)
{
    return (USHORT)(
        (USHORT)Buffer[0] |
        ((USHORT)Buffer[1] << 8)
        );
}


static NTSTATUS
AppleDecodeRxBlock(
    _In_ PAPPLE_NET_QUEUE_CONTEXT Context,
    _In_reads_bytes_(Length) const UCHAR* Buffer,
    _In_ ULONG Length
)
{
    ULONG blockLength;
    ULONG ndpOffset;
    ULONG ndpLength;
    ULONG tableEnd;
    ULONG previousEnd;

    ULONG offsets[APPLE_NCM_MAX_DATAGRAMS];
    ULONG lengths[APPLE_NCM_MAX_DATAGRAMS];

    ULONG frameCount = 0;
    BOOLEAN terminated = FALSE;

    // Apple USB control message, not Ethernet data.
    if (Length == 4 &&
        Buffer[0] == 0x00 &&
        Buffer[1] == 0x01) {

        return STATUS_SUCCESS;
    }

    if (Length < 12 ||
        Length > APPLE_RX_BUFFER_SIZE) {

        return STATUS_DEVICE_DATA_ERROR;
    }

    // NCMH signature.
    if (Buffer[0] != 0x4E ||
        Buffer[1] != 0x43 ||
        Buffer[2] != 0x4D ||
        Buffer[3] != 0x48) {

        return STATUS_DEVICE_DATA_ERROR;
    }

    if (AppleNcmRead16(Buffer + 4) != 12) {
        return STATUS_DEVICE_DATA_ERROR;
    }

    blockLength = AppleNcmRead16(Buffer + 8);
    ndpOffset = AppleNcmRead16(Buffer + 10);

    if (blockLength < 12 ||
        blockLength > Length ||
        ndpOffset < 12 ||
        ndpOffset > blockLength ||
        blockLength - ndpOffset < 8) {

        return STATUS_DEVICE_DATA_ERROR;
    }

    // NCM0 signature.
    if (Buffer[ndpOffset] != 0x4E ||
        Buffer[ndpOffset + 1] != 0x43 ||
        Buffer[ndpOffset + 2] != 0x4D ||
        Buffer[ndpOffset + 3] != 0x30) {

        return STATUS_DEVICE_DATA_ERROR;
    }

    ndpLength = AppleNcmRead16(
        Buffer + ndpOffset + 4
    );

    if (ndpLength < 12 ||
        ndpLength > 96 ||
        (ndpLength - 8) % 4 != 0 ||
        ndpLength > blockLength - ndpOffset) {

        return STATUS_DEVICE_DATA_ERROR;
    }

    // Initial implementation supports one NDP table.
    if (AppleNcmRead16(
        Buffer + ndpOffset + 6
    ) != 0) {

        return STATUS_NOT_SUPPORTED;
    }

    tableEnd = ndpOffset + ndpLength;
    previousEnd = tableEnd;

    // First pass: validate all datagrams.
    for (ULONG entry = ndpOffset + 8;
        entry + 4 <= tableEnd;
        entry += 4) {

        ULONG frameOffset;
        ULONG frameLength;

        frameOffset = AppleNcmRead16(
            Buffer + entry
        );

        frameLength = AppleNcmRead16(
            Buffer + entry + 2
        );

        if (frameOffset == 0 && frameLength == 0) {

            terminated = TRUE;
            break;
        }

        if (frameCount >= APPLE_NCM_MAX_DATAGRAMS ||
            frameOffset < previousEnd ||
            frameOffset >= blockLength ||
            frameLength < APPLE_ETHERNET_HEADER_SIZE ||
            frameLength > APPLE_ETHERNET_MAX_FRAME ||
            frameLength > blockLength - frameOffset) {

            return STATUS_DEVICE_DATA_ERROR;
        }

        offsets[frameCount] = frameOffset;
        lengths[frameCount] = frameLength;

        previousEnd = frameOffset + frameLength;

        frameCount++;
    }

    if (!terminated) {
        return STATUS_DEVICE_DATA_ERROR;
    }

    // Second pass: deliver validated Ethernet frames.
    for (ULONG i = 0; i < frameCount; i++) {

        if (AppleIndicateRxFrame(
            Context,
            Buffer + offsets[i],
            lengths[i]
        )) {

            Context->RxPacketsReceived++;
        }
        else {

            Context->RxPacketsDropped++;
        }
    }

    return STATUS_SUCCESS;
}
EVT_WDF_REQUEST_COMPLETION_ROUTINE AppleRxUsbCompletion;

VOID
AppleRxUsbCompletion(
    _In_ WDFREQUEST Request,
    _In_ WDFIOTARGET Target,
    _In_ PWDF_REQUEST_COMPLETION_PARAMS Params,
    _In_ WDFCONTEXT CompletionContext
)
{
    NETPACKETQUEUE queue;
    PAPPLE_NET_QUEUE_CONTEXT context;

    NTSTATUS status;
    size_t bytes = 0;

    UNREFERENCED_PARAMETER(Target);

    queue = (NETPACKETQUEUE)CompletionContext;
    context = AppleNetQueueGetContext(queue);

    status = Params->IoStatus.Status;

    if (NT_SUCCESS(status)) {

        if (Params->Parameters.Usb.Completion != NULL) {

            bytes = Params->Parameters.Usb.Completion
                ->Parameters.PipeRead.Length;
        }
        else {

            status = STATUS_DEVICE_DATA_ERROR;
        }
    }

    if (bytes > APPLE_RX_BUFFER_SIZE) {

        bytes = 0;
        status = STATUS_DEVICE_DATA_ERROR;
    }

    AcquireSRWLockExclusive(&context->RxLock);

    context->RxBytes = (ULONG)bytes;
    context->RxCompletionStatus = status;

    context->RxReadPending = FALSE;
    context->RxCompleted = TRUE;

    if (context->NotificationEnabled &&
        !context->RxCanceling) {

        context->NotificationEnabled = FALSE;

        NetRxQueueNotifyMoreReceivedPacketsAvailable(
            queue
        );
    }

    ReleaseSRWLockExclusive(&context->RxLock);

    WdfObjectDelete(Request);
    WdfObjectDereference(queue);
}


static NTSTATUS
AppleSubmitRxRead(
    _In_ NETPACKETQUEUE Queue
)
{
    PAPPLE_NET_QUEUE_CONTEXT context;

    WDFUSBPIPE pipe;
    WDFIOTARGET target;
    WDFREQUEST request;

    NTSTATUS status;

    context = AppleNetQueueGetContext(Queue);

    pipe = context->DeviceContext->BulkInPipe;

    if (pipe == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    target = WdfUsbTargetPipeGetIoTarget(pipe);

    status = WdfRequestCreate(
        WDF_NO_OBJECT_ATTRIBUTES,
        target,
        &request
    );

    if (!NT_SUCCESS(status)) {
        return status;
    }

    status = WdfUsbTargetPipeFormatRequestForRead(
        pipe,
        request,
        context->RxMemory,
        NULL
    );

    if (!NT_SUCCESS(status)) {

        WdfObjectDelete(request);
        return status;
    }

    WdfRequestSetCompletionRoutine(
        request,
        AppleRxUsbCompletion,
        Queue
    );

    WdfObjectReference(Queue);

    AcquireSRWLockExclusive(&context->RxLock);

    context->RxReadPending = TRUE;
    context->RxCompleted = FALSE;

    ReleaseSRWLockExclusive(&context->RxLock);

    if (!WdfRequestSend(request, target, NULL)) {

        status = WdfRequestGetStatus(request);

        AcquireSRWLockExclusive(&context->RxLock);

        context->RxReadPending = FALSE;

        ReleaseSRWLockExclusive(&context->RxLock);

        WdfObjectDelete(request);
        WdfObjectDereference(Queue);

        return status;
    }

    return STATUS_SUCCESS;
}
VOID
AppleEvtRxAdvance(
    _In_ NETPACKETQUEUE PacketQueue
)
{
    PAPPLE_NET_QUEUE_CONTEXT context;

    BOOLEAN completed;
    ULONG bytes;
    NTSTATUS status;

    context = AppleNetQueueGetContext(PacketQueue);

    AcquireSRWLockExclusive(&context->RxLock);

    if (context->RxCanceling ||
        context->RxFaulted ||
        context->RxReadPending) {

        ReleaseSRWLockExclusive(&context->RxLock);
        return;
    }

    completed = context->RxCompleted;
    bytes = context->RxBytes;
    status = context->RxCompletionStatus;

    context->RxCompleted = FALSE;

    ReleaseSRWLockExclusive(&context->RxLock);

    if (completed) {

        if (!NT_SUCCESS(status)) {

            context->RxFaulted = TRUE;
            return;
        }

        if (bytes != 0) {

            status = AppleDecodeRxBlock(
                context,
                context->RxBuffer,
                bytes
            );

            if (!NT_SUCCESS(status)) {

                context->RxMalformedBlocks++;
            }
        }
    }

    status = AppleSubmitRxRead(PacketQueue);

    if (!NT_SUCCESS(status)) {

        context->RxFaulted = TRUE;
    }
}


VOID
AppleEvtQueueNotification(
    _In_ NETPACKETQUEUE PacketQueue,
    _In_ BOOLEAN NotificationEnabled
)
{
    PAPPLE_NET_QUEUE_CONTEXT context;

    context = AppleNetQueueGetContext(PacketQueue);

    context->NotificationEnabled = NotificationEnabled;
}


VOID
AppleEvtQueueCancel(
    _In_ NETPACKETQUEUE PacketQueue
)
{
    UNREFERENCED_PARAMETER(PacketQueue);

    // Queue cancellation will be implemented before deployment.
}

EVT_PACKET_QUEUE_START AppleEvtTxStart;
EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED AppleEvtTxNotification;
EVT_PACKET_QUEUE_CANCEL AppleEvtTxCancel;

VOID
AppleEvtTxStart(
    _In_ NETPACKETQUEUE PacketQueue
)
{
    PAPPLE_NET_QUEUE_CONTEXT context;

    context = AppleNetQueueGetContext(PacketQueue);

    AcquireSRWLockExclusive(&context->TxLock);

    context->TxCanceling = FALSE;
    context->NotificationEnabled = FALSE;

    ReleaseSRWLockExclusive(&context->TxLock);
}


VOID
AppleEvtTxNotification(
    _In_ NETPACKETQUEUE PacketQueue,
    _In_ BOOLEAN NotificationEnabled
)
{
    PAPPLE_NET_QUEUE_CONTEXT context;

    context = AppleNetQueueGetContext(PacketQueue);

    AcquireSRWLockExclusive(&context->TxLock);

    context->NotificationEnabled = NotificationEnabled;

    if (NotificationEnabled && context->TxCompleted) {

        context->NotificationEnabled = FALSE;

        NetTxQueueNotifyMoreCompletedPacketsAvailable(
            PacketQueue
        );
    }

    ReleaseSRWLockExclusive(&context->TxLock);
}


VOID
AppleEvtTxCancel(
    _In_ NETPACKETQUEUE PacketQueue
)
{
    PAPPLE_NET_QUEUE_CONTEXT context;
    WDFREQUEST request;

    context = AppleNetQueueGetContext(PacketQueue);

    AcquireSRWLockExclusive(&context->TxLock);

    context->TxCanceling = TRUE;

    request = context->TxRequest;

    if (request != NULL) {
        WdfObjectReference(request);
    }

    ReleaseSRWLockExclusive(&context->TxLock);

    if (request != NULL) {

        WdfRequestCancelSentRequest(request);

        WdfObjectDereference(request);
    }
}
NTSTATUS
AppleEvtCreateTxQueue(
    _In_ NETADAPTER Adapter,
    _Inout_ NETTXQUEUE_INIT* TxQueueInit
)
{
    NET_PACKET_QUEUE_CONFIG config;
    WDF_OBJECT_ATTRIBUTES attributes;
    NETPACKETQUEUE queue;
    NET_EXTENSION_QUERY query;

    PAPPLE_NET_QUEUE_CONTEXT context;

    NTSTATUS status;

    NET_PACKET_QUEUE_CONFIG_INIT(
        &config,
        AppleEvtTxAdvance,
        AppleEvtTxNotification,
        AppleEvtTxCancel
    );

    config.EvtStart = AppleEvtTxStart;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(
        &attributes,
        APPLE_NET_QUEUE_CONTEXT
    );

    status = NetTxQueueCreate(
        TxQueueInit,
        &attributes,
        &config,
        &queue
    );

    if (!NT_SUCCESS(status)) {
        return status;
    }

    context = AppleNetQueueGetContext(queue);
    InitializeSRWLock(&context->TxLock);

    context->TxRequest = NULL;
    context->TxCompleted = FALSE;
    context->TxCanceling = FALSE;

    context->TxSubmittedLength = 0;
    context->TxCompletionStatus = STATUS_SUCCESS;

    context->TxPacketsSent = 0;
    context->TxPacketsFailed = 0;

    context->DeviceContext =
        AppleAdapterGetContext(Adapter)->DeviceContext;

    context->Rings = NetTxQueueGetRingCollection(queue);

    context->NotificationEnabled = FALSE;

    NET_EXTENSION_QUERY_INIT(
        &query,
        NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME,
        NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1,
        NetExtensionTypeFragment
    );

    NetTxQueueGetExtension(
        queue,
        &query,
        &context->VirtualAddressExtension
    );

    if (!context->VirtualAddressExtension.Enabled) {
        return STATUS_NOT_SUPPORTED;
    }

    return STATUS_SUCCESS;
}

EVT_PACKET_QUEUE_START AppleEvtRxStart;
EVT_PACKET_QUEUE_SET_NOTIFICATION_ENABLED AppleEvtRxNotification;
EVT_PACKET_QUEUE_CANCEL AppleEvtRxCancel;


VOID
AppleEvtRxStart(
    _In_ NETPACKETQUEUE PacketQueue
)
{
    PAPPLE_NET_QUEUE_CONTEXT context;
    WDFUSBPIPE pipe;
    NTSTATUS status;

    context = AppleNetQueueGetContext(PacketQueue);

    AcquireSRWLockExclusive(&context->RxLock);

    context->RxCanceling = FALSE;
    context->RxFaulted = context->RxReadPending;
    context->RxCompleted = FALSE;
    context->NotificationEnabled = FALSE;

    ReleaseSRWLockExclusive(&context->RxLock);

    pipe = context->DeviceContext->BulkInPipe;

    if (pipe == NULL) {

        context->RxFaulted = TRUE;
        return;
    }

    status = WdfIoTargetStart(
        WdfUsbTargetPipeGetIoTarget(pipe)
    );

    if (!NT_SUCCESS(status)) {

        context->RxFaulted = TRUE;
    }
}


VOID
AppleEvtRxNotification(
    _In_ NETPACKETQUEUE PacketQueue,
    _In_ BOOLEAN NotificationEnabled
)
{
    PAPPLE_NET_QUEUE_CONTEXT context;

    context = AppleNetQueueGetContext(PacketQueue);

    AcquireSRWLockExclusive(&context->RxLock);

    context->NotificationEnabled = NotificationEnabled;

    if (NotificationEnabled &&
        context->RxCompleted &&
        !context->RxCanceling) {

        context->NotificationEnabled = FALSE;

        NetRxQueueNotifyMoreReceivedPacketsAvailable(
            PacketQueue
        );
    }

    ReleaseSRWLockExclusive(&context->RxLock);
}


VOID
AppleEvtRxCancel(
    _In_ NETPACKETQUEUE PacketQueue
)
{
    PAPPLE_NET_QUEUE_CONTEXT context;

    NET_RING* packetRing;
    NET_RING* fragmentRing;

    WDFUSBPIPE pipe;

    context = AppleNetQueueGetContext(PacketQueue);

    AcquireSRWLockExclusive(&context->RxLock);

    context->RxCanceling = TRUE;
    context->NotificationEnabled = FALSE;

    ReleaseSRWLockExclusive(&context->RxLock);

    pipe = context->DeviceContext->BulkInPipe;

    if (pipe != NULL) {

        WdfIoTargetStop(
            WdfUsbTargetPipeGetIoTarget(pipe),
            WdfIoTargetCancelSentIo
        );
    }

    packetRing =
        context->Rings->Rings[NetRingTypePacket];

    fragmentRing =
        context->Rings->Rings[NetRingTypeFragment];

    while (packetRing->BeginIndex != packetRing->EndIndex) {

        NET_PACKET* packet;

        packet = NetRingGetPacketAtIndex(
            packetRing,
            packetRing->BeginIndex
        );

        packet->Ignore = 1;

        packetRing->BeginIndex = NetRingIncrementIndex(
            packetRing,
            packetRing->BeginIndex
        );
    }

    fragmentRing->BeginIndex = fragmentRing->EndIndex;

    packetRing->NextIndex = packetRing->BeginIndex;
    fragmentRing->NextIndex = fragmentRing->BeginIndex;
}
NTSTATUS
AppleEvtCreateRxQueue(
    _In_ NETADAPTER Adapter,
    _Inout_ NETRXQUEUE_INIT* RxQueueInit
)
{
    NET_PACKET_QUEUE_CONFIG config;
    WDF_OBJECT_ATTRIBUTES attributes;
    NETPACKETQUEUE queue;
    NET_EXTENSION_QUERY query;

    PAPPLE_NET_QUEUE_CONTEXT context;

    NTSTATUS status;

    NET_PACKET_QUEUE_CONFIG_INIT(
        &config,
        AppleEvtRxAdvance,
        AppleEvtRxNotification,
        AppleEvtRxCancel
    );

    config.EvtStart = AppleEvtRxStart;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(
        &attributes,
        APPLE_NET_QUEUE_CONTEXT
    );

    status = NetRxQueueCreate(
        RxQueueInit,
        &attributes,
        &config,
        &queue
    );

    if (!NT_SUCCESS(status)) {
        return status;
    }

    context = AppleNetQueueGetContext(queue);

    context->DeviceContext =
        AppleAdapterGetContext(Adapter)->DeviceContext;

    context->Rings = NetRxQueueGetRingCollection(queue);

    context->NotificationEnabled = FALSE;
    InitializeSRWLock(&context->RxLock);

    context->RxReadPending = FALSE;
    context->RxCompleted = FALSE;
    context->RxCanceling = FALSE;
    context->RxFaulted = FALSE;

    context->RxBytes = 0;
    context->RxCompletionStatus = STATUS_SUCCESS;

    context->RxPacketsReceived = 0;
    context->RxPacketsDropped = 0;
    context->RxMalformedBlocks = 0;

    WDF_OBJECT_ATTRIBUTES_INIT(&attributes);

    attributes.ParentObject = queue;

    status = WdfMemoryCreate(
        &attributes,
        NonPagedPoolNx,
        0,
        APPLE_RX_BUFFER_SIZE,
        &context->RxMemory,
        (PVOID*)&context->RxBuffer
    );

    if (!NT_SUCCESS(status)) {
        return status;
    }

    NET_EXTENSION_QUERY_INIT(
        &query,
        NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_NAME,
        NET_FRAGMENT_EXTENSION_VIRTUAL_ADDRESS_VERSION_1,
        NetExtensionTypeFragment
    );

    NetRxQueueGetExtension(
        queue,
        &query,
        &context->VirtualAddressExtension
    );

    if (!context->VirtualAddressExtension.Enabled) {
        return STATUS_NOT_SUPPORTED;
    }

    return STATUS_SUCCESS;
}