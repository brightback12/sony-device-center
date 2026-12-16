#pragma once

#include "sony/transport/ITransport.h"
#include "sony/transport/IDeviceDiscovery.h"
#include <memory>
#include <string>

namespace sony::transport {

/// Creates the native Bluetooth transport for the current operating system
/// (Linux BlueZ/RFCOMM, Windows WinSock RFCOMM, macOS IOBluetooth),
/// or falls back to FakeTransport if platform Bluetooth is unavailable.
std::unique_ptr<ITransport> createPlatformTransport();

/// Creates the native Bluetooth device discovery service for the current OS.
/// It lists paired and connected devices, and SonyDeviceDiscovery keeps only
/// the devices with a Sony address prefix or a Sony name.
std::unique_ptr<IDeviceDiscovery> createPlatformDiscovery();

/// Returns this computer's local Bluetooth adapter address in uppercase
/// AA:BB:CC:DD:EE:FF form, or an empty string when it cannot be determined
/// (unsupported platform, no radio, or query failure). Used to label the
/// "This PC" row in the headphone's paired-device list and to refuse
/// disconnecting the link the application is controlling.
std::string localAdapterAddress();

} // namespace sony::transport
