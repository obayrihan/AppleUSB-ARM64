# AppleUSB-ARM64

Native Apple USB tethering driver for Windows on ARM64.

AppleUSB-ARM64 is an independent, experimental Windows network driver that enables compatible Apple mobile devices to expose their USB Personal Hotspot connection as a native Windows Ethernet adapter. It is written in C using the User-Mode Driver Framework (UMDF 2) and NetAdapterCx, with an Apple USB data transport and NCM-style Ethernet framing.

**Status: Alpha — working proof of concept, under active development.**

> This driver is not affiliated with or endorsed by Apple or Microsoft. It is not production-ready or WHQL-certified. Use a dedicated test system and keep a separate network connection available.

## Motivation

Apple USB tethering can be problematic on Windows on ARM, including systems where existing Apple USB network drivers fail to start or establish a usable network connection. This project explores a native ARM64 implementation that integrates directly with the Windows networking stack instead of relying on x64 driver emulation.

## Overall Project Progress

| Component | Progress |
|---|---|
| USB transport | ![100%](https://geps.dev/progress/100?barColor=22A559) |
| Windows network adapter | ![100%](https://geps.dev/progress/100?barColor=22A559) |
| iPhone and iPad compatibility | ![100%](https://geps.dev/progress/100?barColor=22A559) |
| Dynamic configuration | ![85%](https://geps.dev/progress/85?barColor=4285F4) |
| Plug-and-play automation | ![30%](https://geps.dev/progress/30?barColor=4285F4) |
| Reliability and compatibility testing | ![60%](https://geps.dev/progress/60?barColor=4285F4) |
| Installer and distribution | ![5%](https://geps.dev/progress/5?barColor=4285F4) |


## Current functionality

| Feature | Status |
| --- | --- |
| Native ARM64 UMDF driver | Implemented |
| Compatible Apple USB interface detection | Validated |
| USB bulk transfer and bidirectional Ethernet traffic | Validated |
| Native Windows Ethernet adapter via NetAdapterCx | Validated |
| Ethernet receive filtering and TCP/IP binding | Validated |
| IPv4 DHCP and gateway/internet connectivity | Observed working |
| IPv6 address assignment and default gateway | Observed working |
| USB disconnect and reconnection | Observed working; recovery needs improvement |
| Sustained throughput, sleep/resume, and fault recovery | Under validation |
| Production driver signing and broad device compatibility | Not yet established |

These results are from development testing, not an exhaustive compatibility test. End-to-end IPv6 internet reachability has not been independently documented here.

### Development test environment

- Windows on ARM64 (ASUS Vivobook S 15 with Snapdragon X Elite).
- Apple mobile device connected via USB with Personal Hotspot enabled.
- Windows recognized the experimental adapter as `Apple USB Ethernet (ARM64 Experimental)`.
- DHCP assigned an IPv4 address on the hotspot's `172.20.10.0/28` network.
- The hotspot gateway and a public IPv4 endpoint responded to connectivity probes.
- The driver advertised a 480 Mbps link rate; this is **not** a measured internet or USB throughput benchmark.

Short connectivity interruptions occurred while the adapter still showed as connected. Diagnosing these interruptions and validating reliable recovery are current development priorities.


The driver identifies a compatible Apple USB interface, initializes the USB data path, obtains its MAC address, and exposes a Windows network adapter. It handles Ethernet frame transmission and reception through NetAdapterCx queues and applies the Windows receive-filter configuration. Standard IP configuration and routing are handled by the Windows networking stack.

## Repository layout

```text
AppleUSB-ARM64/
├── AppleUSB-ARM64.slnx
└── AppleUsbEthernet/
    ├── AppleUsbEthernet.vcxproj   # WDK project configuration
    ├── AppleUsbEthernet.inf       # Driver package and device matching
    ├── Driver.c / Driver.h        # UMDF entry points
    ├── Device.c / Device.h        # USB setup, adapter state and filtering
    ├── NetQueues.c                # Ethernet TX/RX and NCM framing
    ├── Queue.c / Queue.h         # Framework I/O queue callbacks
    ├── Public.h                  # Device interface definitions
    └── Trace.h                   # WPP tracing configuration
```

## Building from source

### Requirements

- Windows ARM64 test system; the current INF targets ARM64 on Windows build 26100 or newer.
- Visual Studio with C++ development, ARM64 build tools, WDK integration, and support for `.slnx` solutions.
- Windows SDK/WDK selected by the current project: `10.0.28000.0`.
- UMDF 2.33 and NetAdapterCx 2.5 build configuration, as specified by the project.
- A compatible Apple mobile device, USB data cable, and Personal Hotspot capability.

The build settings describe the development toolchain, not a guarantee of runtime compatibility with every supported Windows release.

### Build

Clone the project:

```powershell
git clone https://github.com/obayrihan/AppleUSB-ARM64.git
cd AppleUSB-ARM64
```

Open `AppleUSB-ARM64.slnx` in Visual Studio, select **Debug | ARM64** or **Release | ARM64**, and build the solution.

Alternatively, from a Visual Studio Developer PowerShell:

```powershell
msbuild .\AppleUsbEthernet\AppleUsbEthernet.vcxproj /t:Build /p:Configuration=Debug /p:Platform=ARM64
```

Locate the resulting driver package containing the INF, UMDF DLL, and catalog. Exact output paths depend on your WDK and build configuration.

## Experimental installation

There is no production-signed installer at this stage. These steps are intended for driver developers using a correctly signed test package on a prepared Windows test system.

1. Build the ARM64 driver package and arrange appropriate driver signing using the WDK.
2. Connect the Apple device, unlock it, enable Personal Hotspot, and accept any legitimate trust prompt.
3. Open an administrator PowerShell in the directory containing the complete signed driver package.
4. Stage and install the package:

   ```powershell
   pnputil /add-driver .\AppleUsbEthernet.inf /install
   ```

5. Check Device Manager for the experimental Apple USB Ethernet adapter. Reconnect the device if necessary.

If a different driver is already bound to the interface, Windows may select that driver instead. Review the device and driver ranking in Device Manager; do not remove unrelated Apple USB or mobile-device drivers.

### Verify network connectivity

```powershell
Get-NetAdapter |
    Where-Object InterfaceDescription -Like '*Apple USB Ethernet*' |
    Format-Table Name, Status, LinkSpeed, InterfaceDescription

Get-NetIPConfiguration -InterfaceAlias "Ethernet 2"
Get-NetAdapterStatistics -Name "Ethernet 2"
```

Replace `Ethernet 2` with the actual adapter name. Once DHCP succeeds, verify the local gateway and a public endpoint:

```powershell
ping 172.20.10.1
ping 1.1.1.1
```

Use a dedicated test machine or verify the selected route/source address to ensure connectivity probes are actually using the USB adapter rather than Wi-Fi, VPN, or another interface. The hotspot gateway address may differ between devices.

### Troubleshooting and rollback

- If the adapter receives a `169.254.x.x` address, DHCP has not completed; inspect USB transport, Ethernet filtering, and DHCP traffic.
- If Wi-Fi and USB tethering use the same subnet, inspect stale addresses and competing routes before changing any network configuration.
- If the interface is connected but packets stop flowing, collect WPP traces and adapter statistics before reconnecting.
- To remove the experimental driver, identify its specific published INF name using `pnputil /enum-drivers`, then use `pnputil /delete-driver oemXX.inf /uninstall` with the verified name. Rebind the original driver if required.

Do not disable permanent Windows security protections to install an unsigned driver.

## Roadmap

- [x] Validate Apple USB transport on ARM64.
- [x] Establish bidirectional Ethernet frames and DHCP exchange.
- [x] Integrate the Windows NetAdapterCx networking stack.
- [x] Restore TCP/IP binding and implement Ethernet receive filtering.
- [x] Demonstrate IPv4 connectivity and IPv6 configuration.
- [ ] Investigate intermittent packet loss and connected-but-unresponsive states.
- [ ] Improve USB error handling, cancellation, and recovery.
- [ ] Validate repeated unplug/replug and hotspot toggle cycles.
- [ ] Validate sleep/resume and device power transitions.
- [ ] Measure sustained upload/download throughput, latency, CPU usage, and long-duration stability.
- [ ] Test additional Apple device models and Windows ARM64 builds.
- [ ] Establish a reproducible build, signing, release, and installation workflow.

## Contributing

Issues and technical feedback are welcome. When reporting a problem, include:

- Windows build, ARM64 hardware, and Apple device model/OS version.
- Driver commit or release identifier.
- Reproduction steps and whether other network interfaces were active.
- Adapter state, IP configuration, relevant event logs, and sanitized WPP traces.

Remove personal information, device serial numbers, public IP addresses, and any credentials or signing keys before publishing logs.

## License and disclaimer

A repository license has not yet been added. Public availability alone does not grant permission to redistribute or modify this project; contact the repository owner regarding licensing.

Apple, iPhone, iPad, Windows, and other product names belong to their respective owners. This is an independent research and development project and is provided without an assurance of stability, compatibility, or fitness for production use.
