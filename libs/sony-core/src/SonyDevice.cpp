#include "sony/core/SonyDevice.h"
#include "sony/protocol/DeviceProfileRegistry.h"
#include "sony/protocol/ProtocolV1.h"
#include "sony/protocol/ProtocolV2.h"
#include "sony/transport/Logger.h"
#include "sony/transport/PlatformTransport.h"

#include <cctype>
#include <chrono>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace sony::core {

namespace {

// Bounded waits used around Table 2 actions. The protocol itself already waits
// for the terminal 0x3D result; these only cover list read-back and the brief
// race between a fresh CONNECT and the first source-switch attempt.
constexpr int kListFetchAttempts = 3;
constexpr int kReplacePollAttempts = 6;
constexpr auto kListFetchDelay = std::chrono::milliseconds(300);
constexpr auto kReplacePollDelay = std::chrono::milliseconds(300);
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
        _state = {}; _refreshStep = 0;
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
        protocol::DeviceStateSnapshot updated;
        protocol::PeripheralList list;
        {
            std::lock_guard lock(_stateMutex);
            if (!_dispatcher.parseNotification(frame, _state)) return;
            _markSuccess("peripherals");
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
    const auto result = _protocol->connectPeripheral(address);
    if (result.outcome != protocol::PeripheralOutcome::Success) {
        throw SonyException(SonyErrorCode::InvalidResponse,
                            "Headphones reported an error while connecting the device");
    }
    _storePeripheralList(_fetchPeripheralList(kListFetchAttempts));
}

void SonyDevice::disconnectPeripheral(const std::string& address) {
    _ensurePeripheralManagement();
    if (isLocalAdapter(address)) {
        throw std::invalid_argument(
            "Refusing to disconnect this PC \xE2\x80\x94 it would drop the app's control link");
    }
    const auto result = _protocol->disconnectPeripheral(address);
    if (result.outcome != protocol::PeripheralOutcome::Success) {
        throw SonyException(SonyErrorCode::InvalidResponse,
                            "Headphones reported an error while disconnecting the device");
    }
    _storePeripheralList(_fetchPeripheralList(kListFetchAttempts));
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

    unsigned connected = 0;
    for (const auto& device : list.devices) {
        if (device.slot != 0) ++connected;
    }

    if (connected >= 2) {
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

        const auto disconnected = _protocol->disconnectPeripheral(replaceMac);
        if (disconnected.outcome != protocol::PeripheralOutcome::Success) {
            throw SonyException(SonyErrorCode::InvalidResponse,
                                "Headphones reported an error while disconnecting the device");
        }

        // Bounded poll until the list drops the evicted device. The disconnect
        // result was terminal, so a list that is merely slow to update after
        // all attempts does not abort the switch; a list that cannot be read at
        // all does (the last read error is rethrown).
        for (int attempt = 0; attempt < kReplacePollAttempts; ++attempt) {
            bool refreshed = false;
            try {
                list = _protocol->getPeripheralDevices();
                _storePeripheralList(list);
                refreshed = true;
            } catch (const SonyException& ex) {
                if (ex.code() == SonyErrorCode::Disconnected ||
                    ex.code() == SonyErrorCode::Unsupported ||
                    attempt + 1 == kReplacePollAttempts) {
                    throw;
                }
            }
            if (refreshed) {
                const auto* still = findPeripheral(list, replaceMac);
                if (!still || still->slot == 0) break;
            }
            if (attempt + 1 < kReplacePollAttempts) {
                std::this_thread::sleep_for(kReplacePollDelay);
            }
        }
    }

    const auto connectedResult = _protocol->connectPeripheral(targetMac);
    if (connectedResult.outcome != protocol::PeripheralOutcome::Success) {
        throw SonyException(SonyErrorCode::InvalidResponse,
                            "Headphones reported an error while connecting the device");
    }
    list = _fetchPeripheralList(kListFetchAttempts);
    _storePeripheralList(list);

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
        updated = std::make_shared<const protocol::DeviceState>(_state);
    }
    _dispatcher.dispatch(protocol::PeripheralListChanged{list});
    _dispatcher.dispatch(protocol::DeviceStateChanged{std::move(updated)});
}

void SonyDevice::_switchPlaybackWithRetry(const std::string& address) {
    for (int attempt = 1;; ++attempt) {
        try {
            const auto result = _protocol->switchPeripheralPlayback(address);
            if (result != protocol::SourceSwitchResult::Success) {
                throw SonyException(SonyErrorCode::InvalidResponse,
                                    "Headphones refused to switch audio playback");
            }
            const auto list = _fetchPeripheralList(kListFetchAttempts);
            _storePeripheralList(list);
            const auto* device = findPeripheral(list, address);
            if (device && device->slot != 0 && list.playbackRightSlot == device->slot) return;
            // The headset accepted the request but the list read-back does not
            // (yet) name the target as the playback owner; allow one retry.
            if (attempt >= 2) {
                throw SonyException(SonyErrorCode::InvalidResponse,
                                    "Headphones did not confirm the audio playback switch");
            }
        } catch (const SonyException& ex) {
            // An A2DP-not-connected result or a mismatched 0x3D read-back is
            // reported as InvalidResponse and can race the audio link that the
            // preceding CONNECT just brought up; retry once, then rethrow.
            if (attempt >= 2 || ex.code() != SonyErrorCode::InvalidResponse) throw;
            Logger::debug(LogCategory::Device,
                          "switchPeripheralPlayback retrying after: " + std::string(ex.what()));
        }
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
