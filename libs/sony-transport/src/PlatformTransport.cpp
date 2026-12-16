#include "sony/transport/PlatformTransport.h"
#include "sony/transport/BluetoothConnectorTransport.h"
#include "sony/transport/FakeTransport.h"
#include "sony/transport/SonyDeviceFilter.h"

#include <memory>
#include <string>
#include <vector>

#if defined(SONY_HAS_LINUX_BLUETOOTH)
#include "LinuxBluetoothConnector.h"
#include "DBusHelper.h"

namespace sony::transport {

namespace {

class LinuxPlatformDiscovery : public IDeviceDiscovery {
public:
    std::vector<DiscoveredDevice> discover() override {
        std::vector<DiscoveredDevice> result;
        try {
            LinuxBluetoothConnector connector;
            for (const auto& d : connector.getConnectedDevices()) {
                result.push_back(DiscoveredDevice{
                    .name = d.name,
                    .address = DeviceAddress(d.mac),
                    .paired = d.paired, .connected = d.connected
                });
            }
        } catch (...) {}
        return result;
    }
};

} // namespace

std::unique_ptr<ITransport> createPlatformTransport() {
    return std::make_unique<BluetoothConnectorTransport>(std::make_unique<LinuxBluetoothConnector>());
}

std::unique_ptr<IDeviceDiscovery> createPlatformDiscovery() {
    return std::make_unique<SonyDeviceDiscovery>(std::make_unique<LinuxPlatformDiscovery>());
}

} // namespace sony::transport

#elif defined(SONY_HAS_WINDOWS_BLUETOOTH)
#include "WindowsBluetoothConnector.h"
// WindowsBluetoothConnector.h already pulls in winsock2/BluetoothAPIs; this
// declares the radio-enumeration and info calls used below.
#include <bluetoothapis.h>

namespace sony::transport {

namespace {

// BLUETOOTH_ADDRESS is a union: rgBytes is little-endian, so the familiar
// AA:BB:CC:DD:EE:FF form reads rgBytes backwards (the same order
// MACBytesToString() uses for device addresses).
std::string formatRadioAddress(const BLUETOOTH_ADDRESS& address) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string result;
    result.reserve(17);
    for (int i = 5; i >= 0; --i) {
        result.push_back(kHex[(address.rgBytes[i] >> 4) & 0x0f]);
        result.push_back(kHex[address.rgBytes[i] & 0x0f]);
        if (i != 0) result.push_back(':');
    }
    return result;
}

// Enumerates local radios and returns the first readable address. Never
// throws; any failure yields an empty string.
std::string queryLocalAdapterAddress() noexcept {
    HANDLE radio = nullptr;
    try {
        BLUETOOTH_FIND_RADIO_PARAMS params{};
        params.dwSize = sizeof(params);
        const HBLUETOOTH_RADIO_FIND find = BluetoothFindFirstRadio(&params, &radio);
        if (!find) return {};
        std::string result;
        do {
            if (radio) {
                BLUETOOTH_RADIO_INFO info{};
                info.dwSize = sizeof(info);
                const DWORD status = BluetoothGetRadioInfo(radio, &info);
                CloseHandle(radio);
                radio = nullptr;
                if (status == ERROR_SUCCESS) {
                    result = formatRadioAddress(info.address);
                    break;
                }
            }
        } while (BluetoothFindNextRadio(find, &radio));
        BluetoothFindRadioClose(find);
        return result;
    } catch (...) {
        if (radio) CloseHandle(radio);
        return {};
    }
}

} // namespace

std::unique_ptr<ITransport> createPlatformTransport() {
    return std::make_unique<BluetoothConnectorTransport>(std::make_unique<WindowsBluetoothConnector>());
}

std::unique_ptr<IDeviceDiscovery> createPlatformDiscovery() {
    return std::make_unique<SonyDeviceDiscovery>(
        std::make_unique<BluetoothConnectorDiscovery>(std::make_unique<WindowsBluetoothConnector>()));
}

} // namespace sony::transport

#elif defined(SONY_HAS_MACOS_BLUETOOTH)
#include "MacOSBluetoothConnector.h"

namespace sony::transport {

std::unique_ptr<ITransport> createPlatformTransport() {
    return std::make_unique<BluetoothConnectorTransport>(std::make_unique<MacOSBluetoothConnector>());
}

std::unique_ptr<IDeviceDiscovery> createPlatformDiscovery() {
    return std::make_unique<SonyDeviceDiscovery>(
        std::make_unique<BluetoothConnectorDiscovery>(std::make_unique<MacOSBluetoothConnector>()));
}

} // namespace sony::transport

#else

namespace sony::transport {

std::unique_ptr<ITransport> createPlatformTransport() {
    return std::make_unique<FakeTransport>();
}

std::unique_ptr<IDeviceDiscovery> createPlatformDiscovery() {
    return std::make_unique<FakeDeviceDiscovery>();
}

} // namespace sony::transport

#endif

namespace sony::transport {

std::string localAdapterAddress() {
#if defined(SONY_HAS_WINDOWS_BLUETOOTH)
    // The local radio address does not change while the process runs; a
    // function-local static also makes the first query thread-safe.
    static const std::string address = queryLocalAdapterAddress();
    return address;
#else
    // No verified implementation for the other platforms yet; callers treat
    // an empty address as "This PC cannot be identified".
    return {};
#endif
}

} // namespace sony::transport
