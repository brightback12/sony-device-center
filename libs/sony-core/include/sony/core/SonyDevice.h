#pragma once

#include "sony/protocol/DeviceProfile.h"
#include "sony/protocol/DeviceState.h"
#include "sony/protocol/DeviceEventDispatcher.h"
#include "sony/protocol/IProtocol.h"
#include "sony/protocol/SonyProtocolSession.h"
#include "sony/transport/ITransport.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace sony::core {

using protocol::SonyProtocolVersion;

class SonyDevice {
public:
    explicit SonyDevice(
        std::shared_ptr<transport::ITransport> transport,
        SonyProtocolVersion version = SonyProtocolVersion::V1);
    ~SonyDevice();

    SonyDevice(const SonyDevice&) = delete;
    SonyDevice& operator=(const SonyDevice&) = delete;

    void connect(const transport::DeviceAddress& address, std::string_view deviceName = "");
    void disconnect() noexcept;

    [[nodiscard]] bool isConnected() const noexcept;
    [[nodiscard]] SonyProtocolVersion protocolVersion() const noexcept;
    [[nodiscard]] const std::string& name() const noexcept;

    [[nodiscard]] const protocol::DeviceProfile& profile() const noexcept;
    [[nodiscard]] const protocol::DeviceCapabilities& capabilities() const noexcept;

    [[nodiscard]] protocol::DeviceState state() const;
    [[nodiscard]] protocol::DeviceStateSnapshot snapshot() const;

    [[nodiscard]] protocol::DeviceEventDispatcher& events() noexcept;

    // Refresh state from device
    void refreshAll();
    void refreshBattery();
    void refreshNoiseControl();
    void refreshEqualizer();
    void refreshDsee();
    void refreshSettingsStep();

    // Headphone-remembered paired devices (MDR v2 Table 2, multipoint slots).
    // refreshPeripheralDevices() records failures on the "peripherals" feature
    // instead of throwing; the action methods throw on failure.
    void refreshPeripheralDevices();
    void connectPeripheral(const std::string& address);
    void disconnectPeripheral(const std::string& address);
    void switchPeripheralPlayback(const std::string& address);
    // Connect `targetAddress` (or switch playback to it when already connected).
    // When both multipoint slots are occupied, `replaceAddress` selects the
    // connected device to disconnect first; an empty value auto-picks only when
    // exactly one occupant can be dropped.
    void switchToPeripheral(const std::string& targetAddress, const std::string& replaceAddress = {});

    // Control operations
    void setNoiseControl(const protocol::NoiseControlState& nc);
    void setAnc(bool enabled);
    void setAmbient(int level, bool focusOnVoice = false);
    void setEqualizerPreset(int preset);
    void setEqualizerCustom(int clearBass, const std::vector<int>& bands);
    void setDsee(bool enabled);
    void setAutoPowerOff(int index);
    void setSpeakToChat(bool enabled);
    void setAdaptiveVolume(bool enabled);

private:
    unsigned _refreshStep{0};
    void _markSuccess(const std::string& feature);
    void _markError(const std::string& feature, const SonyException& ex);
    void _setupSession();
    void _onNotification(const protocol::SonyFrame& frame);

    void _ensurePeripheralManagement() const;
    void _ensureSourceSwitch() const;
    // Blocking Table 2 list read with bounded retries; callers must not hold
    // _stateMutex. Throws the last SonyException when every attempt fails.
    protocol::PeripheralList _fetchPeripheralList(int attempts);
    // One GET for the action flow that tolerates a transient timeout (the
    // headset can be busy while links are coming up or going down); returns
    // false when the read failed but the connection is still usable.
    bool _refreshPeripheralListBestEffort();
    // Blocks until the stored list satisfies `done`, waking on headset 0x39
    // pushes and falling back to a periodic GET while the headset is silent.
    // Returns false when `timeout` expires first. Throws Disconnected or
    // Unsupported from the protocol.
    struct ExpectedPeripheralAction {
        protocol::PeripheralAction action;
        std::string address;
        std::uint64_t baselineRevision{0};
    };
    bool _waitForPeripheralList(
        const std::function<bool(const protocol::PeripheralList&)>& done,
        std::chrono::milliseconds timeout,
        std::optional<ExpectedPeripheralAction> expectedAction = std::nullopt);
    // Snapshot of the stored Table 2 list, safe to call from the action thread.
    protocol::PeripheralList _peripheralListSnapshot() const;
    // Stores a fetched list and dispatches PeripheralListChanged and
    // DeviceStateChanged. Never holds _stateMutex across protocol calls.
    void _storePeripheralList(const protocol::PeripheralList& list);
    // Source-switch with one bounded retry for a transient A2DP race, then a
    // list read-back; throws the final failure.
    void _switchPlaybackWithRetry(const std::string& address);

    std::shared_ptr<transport::ITransport> _transport;
    SonyProtocolVersion _version;
    std::string _name;

    std::unique_ptr<protocol::SonyProtocolSession> _session;
    std::unique_ptr<protocol::IProtocol> _protocol;

    protocol::DeviceProfile _profile;
    protocol::DeviceCapabilities _capabilities;

    mutable std::recursive_mutex _stateMutex;
    protocol::DeviceState _state;
    // Inquired type of the last Table 2 list (0x00/0x02), used to rebuild
    // PeripheralListChanged from notifications. Guarded by _stateMutex.
    uint8_t _peripheralInquiredType{0};
    // Bumped on every stored list (GET response or 0x39 push); wakes
    // _waitForPeripheralList so it can react to the headset's own updates
    // without polling immediately. Guarded by _stateMutex.
    std::uint64_t _peripheralRevision{0};
    // Latest unsolicited Table 2 0x3D action notification, so waiters can fail
    // fast if an in-progress Connect/Disconnect later terminates with Error/Busy.
    // Guarded by _stateMutex.
    std::optional<protocol::PeripheralActionResult> _lastPeripheralAction;
    std::uint64_t _peripheralActionRevision{0};
    std::condition_variable_any _peripheralCv;
    protocol::DeviceEventDispatcher _dispatcher;
};

} // namespace sony::core
