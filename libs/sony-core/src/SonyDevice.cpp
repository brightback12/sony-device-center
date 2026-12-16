#include "sony/core/SonyDevice.h"
#include "sony/protocol/DeviceProfileRegistry.h"
#include "sony/protocol/ProtocolV1.h"
#include "sony/protocol/ProtocolV2.h"
#include "sony/protocol/ProtocolV2Table2.h"
#include "sony/transport/Logger.h"
#include "sony/transport/PlatformTransport.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace sony::core {

namespace {

// Bounded waits used around Table 2 actions. The protocol itself already waits
// for the terminal 0x3D result; these cover the headset's own state machine
// after an action (slot teardown, new ACL, A2DP readiness).
constexpr int kListFetchAttempts = 3;
constexpr auto kListFetchDelay = std::chrono::milliseconds(300);
// A full-slot replacement must never issue CONNECT while the old device still
// occupies its slot: the firmware would then pick a victim itself, and it can
// choose this computer (which also drops the control link). Give the ACL
// teardown several seconds, driven by 0x39 pushes with a polling fallback.
constexpr auto kSlotReleaseTimeout = std::chrono::seconds(10);
constexpr auto kConnectConfirmTimeout = std::chrono::seconds(10);
constexpr auto kPlaybackConfirmTimeout = std::chrono::seconds(4);
constexpr auto kPeripheralPollInterval = std::chrono::milliseconds(400);
constexpr auto kSourceSwitchRetryDelay = std::chrono::milliseconds(500);

std::string upper(std::string_view text) {
    std::string result(text);
    for (char& c : result)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return result;
}

bool sameAddress(std::string_view a, std::string_view b) {
    return a.size() == b.size() && upper(a) == upper(b);
}

const protocol::PeripheralDevice* findPeripheral(
    const protocol::PeripheralList& list, std::string_view address) {
    for (const auto& device : list.devices) {
        if (sameAddress(device.address, address)) return &device;
    }
    return nullptr;
}

bool isLocalAdapter(std::string_view address) {
    const std::string local = transport::localAdapterAddress();
    return !local.empty() && sameAddress(local, address);
}

unsigned connectedSlots(const protocol::PeripheralList& list) {
    unsigned count = 0;
    for (const auto& device : list.devices) {
        if (device.slot != 0) ++count;
    }
    return count;
}

std::string peripheralLabel(const protocol::PeripheralList& list, std::string_view address) {
    if (const auto* device = findPeripheral(list, address);
        device && !device->name.empty()) {
        return device->name;
    }
    return std::string(address);
}

// Accepted includes in-progress: the headset reports the resulting connection
// state through its next device-list notification (or a list GET).
bool actionAccepted(const protocol::PeripheralActionResult& result) {
    return result.outcome == protocol::PeripheralOutcome::Success ||
           result.outcome == protocol::PeripheralOutcome::InProgress;
}

} // namespace

SonyDevice::SonyDevice(
    std::shared_ptr<transport::ITransport> transport,
    SonyProtocolVersion version)
    : _transport(std::move(transport)), _version(version) {
    auto defaultProf = protocol::DeviceProfileRegistry::getProfile(protocol::SonyModel::Unknown);
    _profile = defaultProf.value_or(protocol::DeviceProfile{});
    _capabilities = _profile.capabilities;
    _name = std::string(to_string(_profile.model));
}

SonyDevice::~SonyDevice() {
    disconnect();
}

void SonyDevice::connect(const transport::DeviceAddress& address, std::string_view deviceName) {
    if (!_transport) {
        throw SonyException(SonyErrorCode::TransportFailure, "No transport configured");
    }

    if (isConnected()) {
        disconnect();
    }

    // Resolve the generation on every connect, including when no name is
    // supplied. An unknown name yields the V1 fallback profile, which is the
    // safe direction: opcode 0x22 requests the battery on V2 but means POWER
    // OFF on V1, so a V1 device driven as V2 switches itself off. Carrying a
    // stale V2 version over from a previously connected device would do the
    // same, which is why this no longer runs only for a non-empty name.
    _profile = protocol::DeviceProfileRegistry::getProfileForDevice(deviceName);
    _capabilities = _profile.capabilities;
    _version = _profile.protocol;
    _name = deviceName.empty() ? std::string(to_string(_profile.model))
                               : std::string(deviceName);

    // Tear the previous session down *before* opening the new connection.
    // ~SonyProtocolSession disconnects the transport, and assigning over the
    // unique_ptr in _setupSession() destroys the old session only after the new
    // one exists — which would drop the link that was just established. This is
    // what makes reconnecting, or switching to a second device, work at all.
    _protocol.reset();
    _session.reset();

    {
        std::lock_guard lock(_stateMutex);
        _state = {}; _refreshStep = 0; _lastPeripheralAction.reset();
        const auto& c = _capabilities;
        for (const auto& [name, supported] : std::initializer_list<std::pair<std::string, bool>>{
            {"battery",c.battery},{"noiseControl",c.noiseCancelling || c.ambientSound},
            {"equalizer",c.equalizer},{"dsee",c.dsee},{"codec",c.codecInfo},{"firmware",c.firmwareInfo},
            {"speakToChat",c.speakToChat},{"adaptiveVolume",c.adaptiveVolume},{"autoPowerOff",c.autoPowerOff}})
            _state.features[name].availability = supported ? "unknown" : "unsupported";
    }
    _transport->connect(address);
    _setupSession();

    if (_protocol) {
        try {
            _protocol->initDevice();
        } catch (const SonyException& ex) {
            Logger::warn(LogCategory::Device, "Device init handshake failed: " + std::string(ex.what()));
        }
        // Table 2 support is what the headset reports in the handshake, not
        // static profile data, so it is resolved on every connection.
        protocol::Table2Capabilities table2{};
        try {
            table2 = _protocol->table2Capabilities();
        } catch (const SonyException& ex) {
            Logger::debug(LogCategory::Device, "table2Capabilities error: " + std::string(ex.what()));
        }
        _capabilities.table2 = table2.supported;
        _capabilities.peripheralManagement = table2.pairedDeviceManagement;
        _capabilities.sourceSwitch = table2.sourceSwitch;
        {
            std::lock_guard lock(_stateMutex);
            _peripheralInquiredType = table2.listInquiredType;
            auto& peripheralStatus = _state.features["peripherals"];
            peripheralStatus.availability =
                _capabilities.peripheralManagement ? "unknown" : "unsupported";
            peripheralStatus.error.clear();
        }
    }

    refreshAll();

    // Read the headphone's remembered devices once per connection. A timeout
    // only leaves the "peripherals" feature in error/stale; it never fails the
    // connection itself.
    if (_capabilities.peripheralManagement) {
        refreshPeripheralDevices();
    }

    _dispatcher.dispatch(protocol::ConnectionChanged{
        .connected = true,
        .deviceAddress = address.str()
    });
}

void SonyDevice::disconnect() noexcept {
    if (_session) {
        _session->disconnect();
    }
    if (_transport && _transport->isConnected()) {
        _transport->disconnect();
    }
    {
        std::lock_guard lock(_stateMutex);
        for (auto& [name, status] : _state.features)
            if (status.availability == "valid") status.availability = "stale";
        // Wake peripheral waiters under _stateMutex so no disconnect wakeup is lost.
        _peripheralCv.notify_all();
    }
    _dispatcher.dispatch(protocol::ConnectionChanged{
        .connected = false,
        .deviceAddress = ""
    });
}

bool SonyDevice::isConnected() const noexcept {
    return _session && _session->isConnected();
}

SonyProtocolVersion SonyDevice::protocolVersion() const noexcept {
    return _version;
}

const std::string& SonyDevice::name() const noexcept {
    return _name;
}

const protocol::DeviceProfile& SonyDevice::profile() const noexcept {
    return _profile;
}

const protocol::DeviceCapabilities& SonyDevice::capabilities() const noexcept {
    return _capabilities;
}

protocol::DeviceState SonyDevice::state() const {
    std::lock_guard lock(_stateMutex);
    return _state;
}

protocol::DeviceStateSnapshot SonyDevice::snapshot() const {
    std::lock_guard lock(_stateMutex);
    return std::make_shared<const protocol::DeviceState>(_state);
}

protocol::DeviceEventDispatcher& SonyDevice::events() noexcept {
    return _dispatcher;
}

void SonyDevice::_setupSession() {
    _session = std::make_unique<protocol::SonyProtocolSession>(_transport.get());
    if (_version == SonyProtocolVersion::V1) {
        _protocol = std::make_unique<protocol::ProtocolV1>(*_session);
    } else {
        _protocol = std::make_unique<protocol::ProtocolV2>(*_session, _capabilities.tenBandEqualizer,
                                                           _capabilities.noiseControlLayout,
            _profile.model == protocol::SonyModel::WF1000XM4);
    }

    _session->onNotification([this](const protocol::SonyFrame& frame) {
        _onNotification(frame);
    });

    _session->start();
}

void SonyDevice::_onNotification(const protocol::SonyFrame& frame) {
    // Table 2 pushes (0x39 list updates) are handled separately: their state
    // mutation is followed by PeripheralListChanged as well as the generic
    // DeviceStateChanged event, and they must never be classified as Table 1
    // battery/noise-control/equalizer features.
    if (frame.type == protocol::DataType::DataMdrNo2) {
        if (auto actionResult = protocol::ProtocolV2Table2::decodePeripheralActionResult(frame.payload)) {
            std::lock_guard lock(_stateMutex);
            _lastPeripheralAction = std::move(*actionResult);
            ++_peripheralActionRevision;
            _peripheralCv.notify_all();
            return;
        }
        protocol::DeviceStateSnapshot updated;
        protocol::PeripheralList list;
        {
            std::lock_guard lock(_stateMutex);
            if (!_dispatcher.parseNotification(frame, _state)) return;
            _markSuccess("peripherals");
            ++_peripheralRevision;
            _peripheralCv.notify_all();
            list.devices = _state.peripherals;
            list.playbackRightSlot = _state.playbackRightSlot;
            list.inquiredType = _peripheralInquiredType;
            updated = std::make_shared<const protocol::DeviceState>(_state);
        }
        _dispatcher.dispatch(protocol::PeripheralListChanged{std::move(list)});
        _dispatcher.dispatch(protocol::DeviceStateChanged{std::move(updated)});
        return;
    }

    protocol::DeviceStateSnapshot updated;
    std::string feature;
    {
        std::lock_guard lock(_stateMutex);
        if (!_dispatcher.parseNotificationPayload(frame.payload, _state, false)) return;
        const auto opcode = frame.payload[0];
        feature = (opcode == 0x23 || opcode == 0x25) ? "battery" :
            (opcode == 0x67 || opcode == 0x69) ? "noiseControl" : "equalizer";
        _markSuccess(feature);
        updated = std::make_shared<const protocol::DeviceState>(_state);
    }
    if (feature == "battery") _dispatcher.dispatch(protocol::BatteryChanged{updated->battery});
    if (feature == "noiseControl") _dispatcher.dispatch(protocol::NoiseControlChanged{updated->noiseControl});
    if (feature == "equalizer") _dispatcher.dispatch(protocol::EqualizerChanged{updated->equalizer});
    _dispatcher.dispatch(protocol::DeviceStateChanged{updated});
}

void SonyDevice::refreshAll() {
    refreshBattery();
    refreshNoiseControl();
    refreshEqualizer();
    refreshDsee();
}

void SonyDevice::refreshBattery() {
    if (!_protocol) return;
    if (!_capabilities.battery) return;
    try {
        auto bat = _protocol->getBattery();
        if (!bat.main && !bat.left && !bat.right && !bat.caseBattery)
            throw SonyException(SonyErrorCode::InvalidResponse, "No battery reading received");
        {
            std::lock_guard lock(_stateMutex);
            _state.battery = bat;
        _markSuccess("battery");
        }
        _dispatcher.dispatch(protocol::BatteryChanged{bat});
        _dispatcher.dispatch(protocol::DeviceStateChanged{snapshot()});
    } catch (const SonyException& ex) {
        _markError("battery", ex);
        Logger::debug(LogCategory::Device, "refreshBattery error: " + std::string(ex.what()));
    }
}

void SonyDevice::refreshNoiseControl() {
    if (!_protocol) return;
    if (!_capabilities.noiseCancelling && !_capabilities.ambientSound) return;
    try {
        auto nc = _protocol->getNoiseControl();
        {
            std::lock_guard lock(_stateMutex);
            _state.noiseControl = nc;
        _markSuccess("noiseControl");
        }
        _dispatcher.dispatch(protocol::NoiseControlChanged{nc});
        _dispatcher.dispatch(protocol::DeviceStateChanged{snapshot()});
    } catch (const SonyException& ex) {
        _markError("noiseControl", ex);
        Logger::debug(LogCategory::Device, "refreshNoiseControl error: " + std::string(ex.what()));
    }
}

void SonyDevice::refreshEqualizer() {
    if (!_protocol) return;
    if (!_capabilities.equalizer) return;
    try {
        auto eq = _protocol->getEqualizer();
        {
            std::lock_guard lock(_stateMutex);
            _state.equalizer = eq;
        _markSuccess("equalizer");
        }
        _dispatcher.dispatch(protocol::EqualizerChanged{eq});
        _dispatcher.dispatch(protocol::DeviceStateChanged{snapshot()});
    } catch (const SonyException& ex) {
        _markError("equalizer", ex);
        Logger::debug(LogCategory::Device, "refreshEqualizer error: " + std::string(ex.what()));
    }
}

void SonyDevice::refreshDsee() {
    if (!_protocol) return;
    if (!_capabilities.dsee) return;
    try {
        bool dsee = _protocol->getDsee();
        {
            std::lock_guard lock(_stateMutex);
            _state.dsee = dsee;
        _markSuccess("dsee");
        }
        _dispatcher.dispatch(protocol::DeviceStateChanged{snapshot()});
    } catch (const SonyException& ex) {
        _markError("dsee", ex);
        Logger::debug(LogCategory::Device, "refreshDsee error: " + std::string(ex.what()));
    }
}

void SonyDevice::refreshPeripheralDevices() {
    if (!_protocol) return;
    if (!_capabilities.peripheralManagement) return;
    try {
        auto list = _protocol->getPeripheralDevices();
        _storePeripheralList(list);
    } catch (const SonyException& ex) {
        _markError("peripherals", ex);
        Logger::debug(LogCategory::Device, "refreshPeripheralDevices error: " + std::string(ex.what()));
    }
}

void SonyDevice::setNoiseControl(const protocol::NoiseControlState& nc) {
    if (!_protocol) return;
    _protocol->setNoiseControl(nc);
    {
        std::lock_guard lock(_stateMutex);
        _state.noiseControl = nc;
        _markSuccess("noiseControl");
    }
    _dispatcher.dispatch(protocol::NoiseControlChanged{nc});
    _dispatcher.dispatch(protocol::DeviceStateChanged{snapshot()});
}

void SonyDevice::setAnc(bool enabled) {
    protocol::NoiseControlState nc;
    nc.mode = enabled ? protocol::NoiseControlMode::NoiseCancelling : protocol::NoiseControlMode::Off;
    nc.ambientLevel = 0;
    nc.focusOnVoice = false;
    setNoiseControl(nc);
}

void SonyDevice::setAmbient(int level, bool focusOnVoice) {
    protocol::NoiseControlState nc;
    nc.mode = protocol::NoiseControlMode::Ambient;
    nc.ambientLevel = level;
    nc.focusOnVoice = focusOnVoice;
    setNoiseControl(nc);
}

void SonyDevice::setEqualizerPreset(int preset) {
    if (preset < 0 || preset > 255) return;
    if (!_protocol) return;
    _protocol->setEqualizerPreset(preset);
    {
        std::lock_guard lock(_stateMutex);
        _state.equalizer.preset = preset;
        _markSuccess("equalizer");
    }
    _dispatcher.dispatch(protocol::EqualizerChanged{snapshot()->equalizer});
    _dispatcher.dispatch(protocol::DeviceStateChanged{snapshot()});
}

void SonyDevice::setEqualizerCustom(int clearBass, const std::vector<int>& bands) {
    if (!_protocol) return;
    _protocol->setEqualizerCustom(clearBass, bands);
    {
        std::lock_guard lock(_stateMutex);
        _state.equalizer.preset = 0xa0; // MANUAL
        _state.equalizer.clearBass = clearBass;
        _state.equalizer.bands = bands;
        _markSuccess("equalizer");
    }
    _dispatcher.dispatch(protocol::EqualizerChanged{snapshot()->equalizer});
    _dispatcher.dispatch(protocol::DeviceStateChanged{snapshot()});
}

void SonyDevice::setDsee(bool enabled) {
    if (!_protocol) return;
    _protocol->setDsee(enabled);
    {
        std::lock_guard lock(_stateMutex);
        _state.dsee = enabled;
        _markSuccess("dsee");
    }
    _dispatcher.dispatch(protocol::DeviceStateChanged{snapshot()});
}

void SonyDevice::setAutoPowerOff(int index) {
    if (!_protocol) return;
    _protocol->setAutoPowerOff(index);
    {
        std::lock_guard lock(_stateMutex);
        _state.autoPowerOff = index;
        _markSuccess("autoPowerOff");
    }
    _dispatcher.dispatch(protocol::DeviceStateChanged{snapshot()});
}

void SonyDevice::setSpeakToChat(bool enabled) {
    if (!_protocol) return;
    _protocol->setSpeakToChat(enabled);
    {
        std::lock_guard lock(_stateMutex);
        _state.speakToChat = enabled;
        _markSuccess("speakToChat");
    }
    _dispatcher.dispatch(protocol::DeviceStateChanged{snapshot()});
}

void SonyDevice::setAdaptiveVolume(bool enabled) {
    if (!_protocol) return;
    _protocol->setAdaptiveVolume(enabled);
    {
        std::lock_guard lock(_stateMutex);
        _state.adaptiveVolume = enabled;
        _markSuccess("adaptiveVolume");
    }
    _dispatcher.dispatch(protocol::DeviceStateChanged{snapshot()});
}

void SonyDevice::connectPeripheral(const std::string& address) {
    _ensurePeripheralManagement();
    std::uint64_t actionBaseline = 0;
    {
        std::lock_guard lock(_stateMutex);
        actionBaseline = _peripheralActionRevision;
    }
    const auto result = _protocol->connectPeripheral(address);
    if (!actionAccepted(result)) {
        throw SonyException(SonyErrorCode::InvalidResponse,
                            "Headphones reported an error while connecting the device");
    }
    _refreshPeripheralListBestEffort();
    const std::string targetMac = result.address;
    const bool confirmed = _waitForPeripheralList([&](const protocol::PeripheralList& list) {
        const auto* device = findPeripheral(list, targetMac);
        return device && device->slot != 0;
    }, kConnectConfirmTimeout,
    ExpectedPeripheralAction{protocol::PeripheralAction::Connect, targetMac, actionBaseline});
    if (!confirmed) {
        throw SonyException(SonyErrorCode::InvalidResponse,
                            "Headphones did not confirm connecting " + targetMac);
    }
}

void SonyDevice::disconnectPeripheral(const std::string& address) {
    _ensurePeripheralManagement();
    if (isLocalAdapter(address)) {
        throw std::invalid_argument(
            "Refusing to disconnect this PC \xE2\x80\x94 it would drop the app's control link");
    }
    std::uint64_t actionBaseline = 0;
    {
        std::lock_guard lock(_stateMutex);
        actionBaseline = _peripheralActionRevision;
    }
    const auto result = _protocol->disconnectPeripheral(address);
    if (!actionAccepted(result)) {
        throw SonyException(SonyErrorCode::InvalidResponse,
                            "Headphones reported an error while disconnecting the device");
    }
    _refreshPeripheralListBestEffort();
    const std::string targetMac = result.address;
    const bool confirmed = _waitForPeripheralList([&](const protocol::PeripheralList& list) {
        const auto* device = findPeripheral(list, targetMac);
        return !device || device->slot == 0;
    }, kSlotReleaseTimeout,
    ExpectedPeripheralAction{protocol::PeripheralAction::Disconnect, targetMac, actionBaseline});
    if (!confirmed) {
        throw SonyException(SonyErrorCode::InvalidResponse,
                            "Headphones did not confirm disconnecting " + targetMac);
    }
}

void SonyDevice::switchPeripheralPlayback(const std::string& address) {
    _ensureSourceSwitch();
    _switchPlaybackWithRetry(address);
}

void SonyDevice::switchToPeripheral(const std::string& targetAddress, const std::string& replaceAddress) {
    _ensurePeripheralManagement();

    auto list = _fetchPeripheralList(kListFetchAttempts);
    _storePeripheralList(list);

    const auto* target = findPeripheral(list, targetAddress);
    if (!target) {
        throw std::invalid_argument("Device is not in the headphone's paired-device list");
    }
    const std::string targetMac = target->address;

    // Already connected: only ownership of audio playback can change.
    if (target->slot != 0) {
        if (target->slot == list.playbackRightSlot) return;
        if (!_capabilities.sourceSwitch) {
            throw SonyException(SonyErrorCode::Unsupported, "Feature not supported by this device");
        }
        _switchPlaybackWithRetry(targetMac);
        return;
    }

    if (connectedSlots(list) >= 2) {
        std::string replaceMac;
        if (!replaceAddress.empty()) {
            const auto* chosen = findPeripheral(list, replaceAddress);
            if (!chosen || chosen->slot == 0 || sameAddress(chosen->address, targetMac)) {
                throw std::invalid_argument(
                    "Both slots are in use; choose a connected device other than the target to disconnect");
            }
            replaceMac = chosen->address;
        } else {
            // Auto-pick only when exactly one connected device is neither the
            // playback owner nor this PC's own link.
            const protocol::PeripheralDevice* candidate = nullptr;
            for (const auto& device : list.devices) {
                if (device.slot == 0 || device.slot == list.playbackRightSlot) continue;
                if (isLocalAdapter(device.address)) continue;
                if (candidate) {
                    candidate = nullptr; // more than one choice: not deterministic
                    break;
                }
                candidate = &device;
            }
            if (!candidate) {
                throw std::invalid_argument("Both slots are in use; choose which device to disconnect");
            }
            replaceMac = candidate->address;
        }
        if (isLocalAdapter(replaceMac)) {
            throw std::invalid_argument(
                "Refusing to disconnect this PC \xE2\x80\x94 it would drop the app's control link");
        }

        Logger::debug(LogCategory::Device,
                      "Device switcher: disconnecting " + peripheralLabel(list, replaceMac) +
                          " (" + replaceMac + ") to make room for " + targetMac);
        std::uint64_t disconnectBaseline = 0;
        {
            std::lock_guard lock(_stateMutex);
            disconnectBaseline = _peripheralActionRevision;
        }
        const auto disconnected = _protocol->disconnectPeripheral(replaceMac);
        if (!actionAccepted(disconnected)) {
            throw SonyException(SonyErrorCode::InvalidResponse,
                                "Headphones reported an error while disconnecting the device");
        }

        // The DISCONNECT result is terminal for that request, not proof that
        // the link is down. CONNECT must wait for the headset's list to show a
        // free slot; otherwise the firmware picks a victim itself, and it can
        // pick this computer (which also drops the app's control link).
        _refreshPeripheralListBestEffort();
        const auto waitStart = std::chrono::steady_clock::now();
        const bool slotFreed = _waitForPeripheralList(
            [&](const protocol::PeripheralList& current) {
                const auto* old = findPeripheral(current, replaceMac);
                return connectedSlots(current) < 2 && (!old || old->slot == 0);
            },
            kSlotReleaseTimeout,
            ExpectedPeripheralAction{protocol::PeripheralAction::Disconnect, replaceMac, disconnectBaseline});
        if (!slotFreed) {
            throw SonyException(
                SonyErrorCode::InvalidResponse,
                "Headphones did not finish disconnecting " + peripheralLabel(list, replaceMac) +
                    "; both slots are still in use, so no new device was connected");
        }
        Logger::debug(
            LogCategory::Device,
            "Device switcher: slot freed after " +
                std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - waitStart)
                                   .count()) +
                " ms");
    }

    // Never ask the firmware to connect into a full pair.
    list = _peripheralListSnapshot();
    if (connectedSlots(list) >= 2) {
        throw SonyException(SonyErrorCode::InvalidResponse,
                            "Both slots are in use; choose which device to disconnect");
    }

    Logger::debug(LogCategory::Device, "Device switcher: connecting " + targetMac);
    std::uint64_t connectBaseline = 0;
    {
        std::lock_guard lock(_stateMutex);
        connectBaseline = _peripheralActionRevision;
    }
    const auto connectedResult = _protocol->connectPeripheral(targetMac);
    if (!actionAccepted(connectedResult)) {
        throw SonyException(SonyErrorCode::InvalidResponse,
                            "Headphones reported an error while connecting the device");
    }
    _refreshPeripheralListBestEffort();
    const auto connectStart = std::chrono::steady_clock::now();
    const bool targetConnected = _waitForPeripheralList(
        [&](const protocol::PeripheralList& current) {
            const auto* device = findPeripheral(current, targetMac);
            return device && device->slot != 0;
        },
        kConnectConfirmTimeout,
        ExpectedPeripheralAction{protocol::PeripheralAction::Connect, targetMac, connectBaseline});
    if (!targetConnected) {
        throw SonyException(SonyErrorCode::InvalidResponse,
                            "Headphones did not confirm connecting " + targetMac);
    }
    Logger::debug(
        LogCategory::Device,
        "Device switcher: target connected after " +
            std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - connectStart)
                               .count()) +
            " ms");

    list = _peripheralListSnapshot();
    const auto* connectedTarget = findPeripheral(list, targetMac);
    if (_capabilities.sourceSwitch && connectedTarget && connectedTarget->slot != 0 &&
        connectedTarget->slot != list.playbackRightSlot) {
        _switchPlaybackWithRetry(targetMac);
    }
}

void SonyDevice::_ensurePeripheralManagement() const {
    if (!isConnected() || !_protocol) {
        throw SonyException(SonyErrorCode::Disconnected,
                            "Headphones are disconnected; wait for reconnection");
    }
    if (!_capabilities.peripheralManagement) {
        throw SonyException(SonyErrorCode::Unsupported, "Feature not supported by this device");
    }
}

void SonyDevice::_ensureSourceSwitch() const {
    if (!isConnected() || !_protocol) {
        throw SonyException(SonyErrorCode::Disconnected,
                            "Headphones are disconnected; wait for reconnection");
    }
    if (!_capabilities.sourceSwitch) {
        throw SonyException(SonyErrorCode::Unsupported, "Feature not supported by this device");
    }
}

protocol::PeripheralList SonyDevice::_fetchPeripheralList(int attempts) {
    for (int attempt = 1;; ++attempt) {
        try {
            return _protocol->getPeripheralDevices();
        } catch (const SonyException& ex) {
            if (ex.code() == SonyErrorCode::Disconnected ||
                ex.code() == SonyErrorCode::Unsupported ||
                attempt >= attempts) {
                throw;
            }
            std::this_thread::sleep_for(kListFetchDelay);
        }
    }
}

void SonyDevice::_storePeripheralList(const protocol::PeripheralList& list) {
    protocol::DeviceStateSnapshot updated;
    {
        std::lock_guard lock(_stateMutex);
        _state.peripherals = list.devices;
        _state.playbackRightSlot = list.playbackRightSlot;
        _state.peripheralListLoaded = true;
        _peripheralInquiredType = list.inquiredType;
        _markSuccess("peripherals");
        ++_peripheralRevision;
        _peripheralCv.notify_all();
        updated = std::make_shared<const protocol::DeviceState>(_state);
    }
    _dispatcher.dispatch(protocol::PeripheralListChanged{list});
    _dispatcher.dispatch(protocol::DeviceStateChanged{std::move(updated)});
}

protocol::PeripheralList SonyDevice::_peripheralListSnapshot() const {
    protocol::PeripheralList list;
    std::lock_guard lock(_stateMutex);
    list.devices = _state.peripherals;
    list.playbackRightSlot = _state.playbackRightSlot;
    list.inquiredType = _peripheralInquiredType;
    return list;
}

bool SonyDevice::_refreshPeripheralListBestEffort() {
    try {
        _storePeripheralList(_protocol->getPeripheralDevices());
        return true;
    } catch (const SonyException& ex) {
        if (ex.code() == SonyErrorCode::Disconnected ||
            ex.code() == SonyErrorCode::Unsupported) {
            throw;
        }
        _markError("peripherals", ex);
        Logger::debug(LogCategory::Device,
                      "Peripheral list read failed during an action: " + std::string(ex.what()));
        return false;
    }
}

bool SonyDevice::_waitForPeripheralList(
    const std::function<bool(const protocol::PeripheralList&)>& done,
    std::chrono::milliseconds timeout,
    std::optional<ExpectedPeripheralAction> expectedAction) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    auto nextPoll = std::chrono::steady_clock::now() + kPeripheralPollInterval;

    auto checkActionFailure = [&]() {
        if (!expectedAction.has_value()) return;
        std::lock_guard lock(_stateMutex);
        if (_peripheralActionRevision == expectedAction->baselineRevision ||
            !_lastPeripheralAction.has_value()) {
            return;
        }
        const auto& res = *_lastPeripheralAction;
        if (res.action != expectedAction->action ||
            !sameAddress(res.address, expectedAction->address)) {
            return;
        }
        if (res.outcome == protocol::PeripheralOutcome::Busy) {
            const char* verb = res.action == protocol::PeripheralAction::Connect
                ? "connecting" : "disconnecting";
            throw SonyException(SonyErrorCode::InvalidResponse,
                                std::string("Headphones are busy while ") + verb + " the device");
        }
        if (res.outcome == protocol::PeripheralOutcome::Error) {
            const char* verb = res.action == protocol::PeripheralAction::Connect
                ? "connecting" : "disconnecting";
            throw SonyException(SonyErrorCode::InvalidResponse,
                                std::string("Headphones reported an error while ") + verb + " the device");
        }
    };

    for (;;) {
        if (!isConnected() || !_protocol) {
            throw SonyException(SonyErrorCode::Disconnected,
                                "Transport disconnected while waiting for the headset");
        }
        std::uint64_t seen = 0;
        std::uint64_t seenAction = 0;
        bool listLoaded = false;
        {
            std::lock_guard lock(_stateMutex);
            seen = _peripheralRevision;
            seenAction = _peripheralActionRevision;
            listLoaded = _state.peripheralListLoaded;
        }
        if (listLoaded && done(_peripheralListSnapshot())) return true;
        checkActionFailure();

        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) return false;

        if (now >= nextPoll) {
            try {
                _storePeripheralList(_protocol->getPeripheralDevices());
            } catch (const SonyException& ex) {
                if (ex.code() == SonyErrorCode::Disconnected ||
                    ex.code() == SonyErrorCode::Unsupported) {
                    throw;
                }
                _markError("peripherals", ex);
                Logger::debug(LogCategory::Device,
                              "Peripheral list poll failed: " + std::string(ex.what()));
            }
            {
                std::lock_guard lock(_stateMutex);
                listLoaded = _state.peripheralListLoaded;
            }
            if (listLoaded && done(_peripheralListSnapshot())) return true;
            checkActionFailure();
            now = std::chrono::steady_clock::now();
            nextPoll = now + kPeripheralPollInterval;
            if (now >= deadline) return false;
        }

        const auto wakeAt = std::min(deadline, nextPoll);
        std::unique_lock lock(_stateMutex);
        _peripheralCv.wait_until(lock, wakeAt, [this, seen, seenAction] {
            return !isConnected() || _peripheralRevision != seen || _peripheralActionRevision != seenAction;
        });
    }
}

void SonyDevice::_switchPlaybackWithRetry(const std::string& address) {
    for (int attempt = 1;; ++attempt) {
        try {
            const auto result = _protocol->switchPeripheralPlayback(address);
            if (result != protocol::SourceSwitchResult::Success) {
                throw SonyException(SonyErrorCode::InvalidResponse,
                                    "Headphones refused to switch audio playback");
            }
        } catch (const SonyException& ex) {
            // Only retry the transient A2DP-not-connected race that can follow
            // CONNECT; terminal refusals (e.g. active call or voice assistant
            // priority) should surface immediately without retrying.
            const bool isTransientA2dp =
                ex.code() == SonyErrorCode::InvalidResponse &&
                std::string_view(ex.what()).find("not connected for audio playback") !=
                    std::string_view::npos;
            if (attempt >= 2 || !isTransientA2dp) throw;
            Logger::debug(LogCategory::Device,
                          "switchPeripheralPlayback retrying after: " + std::string(ex.what()));
            std::this_thread::sleep_for(kSourceSwitchRetryDelay);
            continue;
        }

        _refreshPeripheralListBestEffort();
        const bool confirmed = _waitForPeripheralList(
            [&](const protocol::PeripheralList& list) {
                const auto* device = findPeripheral(list, address);
                return device && device->slot != 0 && list.playbackRightSlot == device->slot;
            },
            kPlaybackConfirmTimeout);
        if (confirmed) return;

        // The headset accepted the request but its list has not (yet) named
        // the target as the playback owner. Allow one retry; a list that is
        // merely lagging gets time to arrive before the request is repeated.
        const auto list = _peripheralListSnapshot();
        const auto* device = findPeripheral(list, address);
        if (!device || device->slot == 0) {
            throw SonyException(SonyErrorCode::InvalidResponse,
                                "The target device is no longer connected");
        }
        if (attempt >= 2) {
            throw SonyException(SonyErrorCode::InvalidResponse,
                                "Headphones did not confirm the audio playback switch");
        }
        Logger::debug(LogCategory::Device,
                      "switchPeripheralPlayback list read-back did not show the target playing; retrying");
        std::this_thread::sleep_for(kSourceSwitchRetryDelay);
    }
}

void SonyDevice::_markSuccess(const std::string& feature) {
    std::lock_guard lock(_stateMutex);
    _state.features[feature] = {"valid", protocol::stateTimestamp(), {}};
}
void SonyDevice::_markError(const std::string& feature, const SonyException& ex) {
    std::lock_guard lock(_stateMutex);
    auto& status = _state.features[feature];
    status.availability = ex.code() == SonyErrorCode::Unsupported ? "unsupported" : status.lastSuccessMs ? "stale" : "unknown";
    status.error = ex.what();
}
void SonyDevice::refreshSettingsStep() {
    if (!_protocol || !isConnected()) return;
    // Nine steps, each scheduled separately. Optional features are never probed
    // on profiles that don't advertise them.
    const auto step = _refreshStep++ % 9;
    if (step == 0) { refreshNoiseControl(); return; }
    if (step == 1) { refreshEqualizer(); return; }
    if (step == 2) { refreshDsee(); return; }
    if (step == 8) {
        if (_capabilities.peripheralManagement) refreshPeripheralDevices();
        return;
    }
    std::string feature;
    try {
        if (step == 3 && _capabilities.codecInfo) {
            feature = "codec"; auto value = _protocol->getCodec();
            if (value.empty()) throw SonyException(SonyErrorCode::InvalidResponse, "Codec not reported");
            std::lock_guard lock(_stateMutex); _state.codec = value; _markSuccess(feature);
        } else if (step == 4 && _capabilities.firmwareInfo) {
            feature = "firmware"; auto value = _protocol->getFirmwareVersion();
            if (value.empty()) throw SonyException(SonyErrorCode::InvalidResponse, "Firmware not reported");
            std::lock_guard lock(_stateMutex); _state.firmware = value; _markSuccess(feature);
        } else if (step == 5 && _capabilities.speakToChat) {
            feature = "speakToChat"; auto value = _protocol->getSpeakToChat();
            std::lock_guard lock(_stateMutex); _state.speakToChat = value; _markSuccess(feature);
        } else if (step == 6 && _capabilities.adaptiveVolume) {
            feature = "adaptiveVolume"; auto value = _protocol->getAdaptiveVolume();
            std::lock_guard lock(_stateMutex); _state.adaptiveVolume = value; _markSuccess(feature);
        } else if (step == 7 && _capabilities.autoPowerOff) {
            feature = "autoPowerOff"; auto value = _protocol->getAutoPowerOff();
            std::lock_guard lock(_stateMutex); _state.autoPowerOff = value; _markSuccess(feature);
        }
    } catch (const SonyException& ex) { if (!feature.empty()) _markError(feature, ex); }
    _dispatcher.dispatch(protocol::DeviceStateChanged{snapshot()});
}
} // namespace sony::core
