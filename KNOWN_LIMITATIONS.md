# Known Limitations

## Intermittent USB enumeration delays

Repeated rapid disconnection and reconnection of Apple devices
may cause delayed USB device removal or detection.

Observed behavior:
- Windows may temporarily retain disconnected device nodes.
- USB detection may take several minutes to recover.
- A Plug and Play device rescan may assist recovery.

Investigations identified UMDF timeout reports involving
AppleUsbFilter.dll and a failed USB restart operation initiated
by spacedesk. The underlying root cause remains unconfirmed.

## Apple Mobile Device Service

Stopping Apple's Mobile Device Service may cause:
- Repeated iOS trust authorization prompts.
- Failure to automatically initialize Personal Hotspot.
- A requirement to toggle Personal Hotspot manually.

Keep Apple Mobile Device Service running during normal operation.

## Current support

- Windows ARM64
- iPhone 16 Pro: IPv4 and IPv6 validated
- iPad Air 5: IPv4 and IPv6 validated
- Automatic USB configuration discovery
- Interactive configuration with registry backup safeguards
- Automatic hotspot carrier detection

Broader device compatibility and long-term reliability remain
under development.

AppleUSB-ARM64 is currently experimental alpha software.
