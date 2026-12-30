/*++

Module Name:

    public.h

Abstract:

    This module contains the common declarations shared by driver
    and user applications.

Environment:

    driver and application

--*/

//
// Define an Interface Guid so that apps can find the device and talk to it.
//

DEFINE_GUID (GUID_DEVINTERFACE_AppleUsbEthernet,
    0x3439c3c8,0xd6cc,0x4dfe,0x91,0x8f,0x05,0xfa,0xdb,0x4f,0xde,0x3a);
// {3439c3c8-d6cc-4dfe-918f-05fadb4fde3a}
