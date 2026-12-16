#include "sony/protocol/ProtocolV2Table2.h"
#include "sony/protocol/SonyError.h"

#include <cctype>
#include <stdexcept>
#include <utility>

namespace sony::protocol {

namespace {

constexpr uint8_t kCommandGetSupportFunction = 0x06;
constexpr uint8_t kCommandRetSupportFunction = 0x07;
constexpr uint8_t kCommandSetExtendedParam = 0x3C;
constexpr uint8_t kCommandNotifyExtendedParam = 0x3D;

constexpr uint8_t kFunctionPairingClassicBt = 0x30;
constexpr uint8_t kFunctionSourceSwitch = 0x31;
constexpr uint8_t kFunctionPairingWithCodClassicBt = 0x32;
constexpr uint8_t kFunctionPairingWithCodClassicLe = 0x33;
constexpr uint8_t kFunctionMusicHandover = 0x34;

constexpr uint8_t kInquiredPairingClassicBt = 0x00;
constexpr uint8_t kInquiredSourceSwitch = 0x01;
constexpr uint8_t kInquiredPairingWithCod = 0x02;
constexpr uint32_t kUnknownClassOfDevice = 0xFFFFFF;

constexpr size_t kAddressLength = 17;

std::optional<std::string> decodeAddress(const uint8_t* data, size_t size) {
    if (data == nullptr || size != kAddressLength) {
        return std::nullopt;
    }
    try {
        return ProtocolV2Table2::normalizeAddress(
            std::string(reinterpret_cast<const char*>(data), size));
    } catch (const std::invalid_argument&) {
        return std::nullopt;
    }
}

std::string actionVerb(PeripheralAction action) {
    switch (action) {
        case PeripheralAction::Connect: return "connecting";
        case PeripheralAction::Disconnect: return "disconnecting";
        case PeripheralAction::Unpair: return "unpairing";
    }
    return "changing";
}

std::string sourceSwitchFailureMessage(SourceSwitchResult result) {
    switch (result) {
        case SourceSwitchResult::Success:
            return {};
        case SourceSwitchResult::Failed:
            return "Headphones refused to switch audio playback";
        case SourceSwitchResult::FailedCalling:
            return "Cannot switch audio playback during a call";
        case SourceSwitchResult::FailedA2dpNotConnected:
            return "The target device is not connected for audio playback";
        case SourceSwitchResult::FailedVoiceAssistantPriority:
            return "A voice assistant currently has audio priority";
    }
    return "Headphones refused to switch audio playback";
}

} // namespace

ProtocolV2Table2::ProtocolV2Table2(SonyProtocolSession& session)
    : _session(session) {}

const Table2Capabilities& ProtocolV2Table2::capabilities() const noexcept {
    return _capabilities;
}

bool ProtocolV2Table2::supportsDeviceManagement() const noexcept {
    return _capabilities.supported && _capabilities.pairedDeviceManagement;
}

bool ProtocolV2Table2::supportsSourceSwitch() const noexcept {
    return _capabilities.supported && _capabilities.sourceSwitch;
}

std::string ProtocolV2Table2::normalizeAddress(const std::string& address) {
    if (address.size() != kAddressLength) {
        throw std::invalid_argument(
            "Bluetooth address must be 17 characters in AA:BB:CC:DD:EE:FF format");
    }
    std::string normalized = address;
    for (size_t i = 0; i < normalized.size(); ++i) {
        const auto c = static_cast<unsigned char>(normalized[i]);
        if (i % 3 == 2) {
            if (c != ':') {
                throw std::invalid_argument("Invalid Bluetooth address: expected ':' separators");
            }
        } else {
            if (!std::isxdigit(c)) {
                throw std::invalid_argument("Invalid Bluetooth address: expected hexadecimal digits");
            }
            normalized[i] = static_cast<char>(std::toupper(c));
        }
    }
    return normalized;
}

bool ProtocolV2Table2::initialize(std::chrono::milliseconds timeout) {
    _capabilities = Table2Capabilities{};
    try {
        const SonyFrame response = _session.sendAndAwaitResponse(
            SonyFrame{ .type = DataType::DataMdrNo2,
                       .payload = { kCommandGetSupportFunction, 0x00 } },
            DataType::DataMdrNo2,
            kCommandRetSupportFunction,
            0x00,
            timeout);
        const auto functions = decodeSupportFunctions(response.payload);
        if (!functions.has_value()) {
            return false;
        }
        _capabilities = capabilitiesFromFunctions(*functions, true);
        return true;
    } catch (const SonyException&) {
        _capabilities = Table2Capabilities{};
        return false;
    }
}

std::optional<std::vector<Table2Function>> ProtocolV2Table2::decodeSupportFunctions(
    std::span<const uint8_t> payload) {
    if (payload.size() < 3 ||
        payload[0] != kCommandRetSupportFunction ||
        payload[1] != 0x00) {
        return std::nullopt;
    }
    const size_t count = payload[2];
    if (payload.size() != 3 + count * 2) {
        return std::nullopt;
    }
    std::vector<Table2Function> functions;
    functions.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        functions.push_back(Table2Function{
            .function = payload[3 + i * 2],
            .priority = payload[4 + i * 2],
        });
    }
    return functions;
}

Table2Capabilities ProtocolV2Table2::capabilitiesFromFunctions(
    const std::vector<Table2Function>& functions, bool supported) {
    Table2Capabilities capabilities;
    capabilities.supported = supported;
    capabilities.functions = functions;

    bool pairingClassicBt = false;
    bool pairingWithCod = false;
    for (const auto& fn : functions) {
        switch (fn.function) {
            case kFunctionPairingClassicBt:
                pairingClassicBt = true;
                break;
            case kFunctionSourceSwitch:
                capabilities.sourceSwitch = true;
                break;
            case kFunctionPairingWithCodClassicBt:
            case kFunctionPairingWithCodClassicLe:
                pairingWithCod = true;
                break;
            case kFunctionMusicHandover:
                capabilities.musicHandover = true;
                break;
            default:
                break;
        }
    }

    capabilities.pairedDeviceManagement = pairingClassicBt || pairingWithCod;
    capabilities.withClassOfDevice = pairingWithCod;
    if (pairingWithCod) {
        capabilities.listInquiredType = kInquiredPairingWithCod;
    } else if (pairingClassicBt) {
        capabilities.listInquiredType = kInquiredPairingClassicBt;
    } else {
        capabilities.listInquiredType = 0;
    }
    return capabilities;
}

std::optional<PeripheralList> ProtocolV2Table2::decodePeripheralList(
    std::span<const uint8_t> payload) {
    if (payload.size() < 4) {
        return std::nullopt;
    }
    if (payload[0] != 0x37 && payload[0] != 0x39) {
        return std::nullopt;
    }
    const uint8_t inquiredType = payload[1];
    if (inquiredType != kInquiredPairingClassicBt &&
        inquiredType != kInquiredPairingWithCod) {
        return std::nullopt;
    }

    PeripheralList list;
    list.inquiredType = inquiredType;
    const size_t count = payload[2];
    size_t offset = 3;
    list.devices.reserve(count);

    for (size_t i = 0; i < count; ++i) {
        if (offset + kAddressLength > payload.size()) {
            return std::nullopt;
        }
        auto address = decodeAddress(payload.data() + offset, kAddressLength);
        if (!address.has_value()) {
            return std::nullopt;
        }
        offset += kAddressLength;

        if (offset >= payload.size()) {
            return std::nullopt;
        }
        PeripheralDevice device;
        device.address = std::move(*address);
        device.slot = payload[offset++];

        if (inquiredType == kInquiredPairingWithCod) {
            if (offset + 3 > payload.size()) {
                return std::nullopt;
            }
            const uint32_t classOfDevice =
                (static_cast<uint32_t>(payload[offset]) << 16) |
                (static_cast<uint32_t>(payload[offset + 1]) << 8) |
                static_cast<uint32_t>(payload[offset + 2]);
            offset += 3;
            device.classOfDevice = classOfDevice;
            device.hasClassOfDevice = classOfDevice != kUnknownClassOfDevice;
        }

        if (offset >= payload.size()) {
            return std::nullopt;
        }
        const size_t nameLength = payload[offset++];
        if (nameLength > payload.size() - offset) {
            return std::nullopt;
        }
        if (nameLength > 0) {
            device.name.assign(
                reinterpret_cast<const char*>(payload.data() + offset), nameLength);
        }
        offset += nameLength;
        list.devices.push_back(std::move(device));
    }

    if (offset + 1 != payload.size()) {
        return std::nullopt;
    }
    list.playbackRightSlot = payload[offset];
    return list;
}

std::optional<PeripheralActionResult> ProtocolV2Table2::decodePeripheralActionResult(
    std::span<const uint8_t> payload) {
    if (payload.size() != 21) {
        return std::nullopt;
    }
    if (payload[0] != kCommandNotifyExtendedParam) {
        return std::nullopt;
    }
    const uint8_t inquiredType = payload[1];
    if (inquiredType != kInquiredPairingClassicBt &&
        inquiredType != kInquiredPairingWithCod) {
        return std::nullopt;
    }
    if (payload[2] > static_cast<uint8_t>(PeripheralAction::Unpair)) {
        return std::nullopt;
    }
    const uint8_t rawResult = payload[3];
    const uint8_t outcome = rawResult & 0x0F;
    if (outcome > static_cast<uint8_t>(PeripheralOutcome::Busy)) {
        return std::nullopt;
    }
    if ((rawResult >> 4) != payload[2]) {
        return std::nullopt;
    }
    auto address = decodeAddress(payload.data() + 4, kAddressLength);
    if (!address.has_value()) {
        return std::nullopt;
    }

    PeripheralActionResult result;
    result.inquiredType = inquiredType;
    result.action = static_cast<PeripheralAction>(payload[2]);
    result.rawResult = rawResult;
    result.outcome = static_cast<PeripheralOutcome>(outcome);
    result.address = std::move(*address);
    return result;
}

std::optional<SourceSwitchResult> ProtocolV2Table2::decodeSourceSwitchResult(
    std::span<const uint8_t> payload) {
    if (payload.size() != 20) {
        return std::nullopt;
    }
    if (payload[0] != kCommandNotifyExtendedParam ||
        payload[1] != kInquiredSourceSwitch) {
        return std::nullopt;
    }
    if (payload[2] > static_cast<uint8_t>(SourceSwitchResult::FailedVoiceAssistantPriority)) {
        return std::nullopt;
    }
    auto address = decodeAddress(payload.data() + 3, kAddressLength);
    if (!address.has_value()) {
        return std::nullopt;
    }
    return static_cast<SourceSwitchResult>(payload[2]);
}

PeripheralList ProtocolV2Table2::getPeripheralList() {
    if (!supportsDeviceManagement()) {
        throw SonyException(SonyErrorCode::Unsupported,
                            "Peripheral device management is not supported by this device");
    }
    const uint8_t inquiredType = _capabilities.listInquiredType;
    if (inquiredType != kInquiredPairingClassicBt &&
        inquiredType != kInquiredPairingWithCod) {
        throw SonyException(SonyErrorCode::Unsupported,
                            "Peripheral device management is not supported by this device");
    }

    const SonyFrame response = _session.sendAndAwaitMatchingFrame(
        SonyFrame{ .type = DataType::DataMdrNo2,
                   .payload = { 0x36, inquiredType } },
        [inquiredType](const SonyFrame& frame) {
            return frame.type == DataType::DataMdrNo2 &&
                   frame.payload.size() >= 2 &&
                   frame.payload[0] == 0x37 &&
                   frame.payload[1] == inquiredType;
        },
        std::chrono::milliseconds(2000),
        /*consumeBuffered=*/false);

    auto list = decodePeripheralList(response.payload);
    if (!list.has_value() || list->inquiredType != inquiredType) {
        throw SonyException(SonyErrorCode::InvalidResponse,
                            "Malformed peripheral device list response");
    }
    return *list;
}

PeripheralActionResult ProtocolV2Table2::connectDevice(const std::string& address) {
    return _setConnection(address, PeripheralAction::Connect);
}

PeripheralActionResult ProtocolV2Table2::disconnectDevice(const std::string& address) {
    return _setConnection(address, PeripheralAction::Disconnect);
}

PeripheralActionResult ProtocolV2Table2::_setConnection(
    const std::string& address, PeripheralAction action) {
    if (!supportsDeviceManagement()) {
        throw SonyException(SonyErrorCode::Unsupported,
                            "Peripheral device management is not supported by this device");
    }
    const std::string normalizedAddress = normalizeAddress(address);
    const uint8_t inquiredType = _capabilities.listInquiredType;
    std::vector<uint8_t> payload = {
        kCommandSetExtendedParam,
        inquiredType,
        static_cast<uint8_t>(action),
    };
    payload.insert(payload.end(), normalizedAddress.begin(), normalizedAddress.end());

    // One request/response exchange. A finished or "in progress" answer both
    // mean the request was accepted; the headset reports the resulting state
    // asynchronously in its device-list notification (0x39), which callers
    // that need completion wait for. Waiting here for another 0x3D stalls for
    // the full deadline on headsets that only push the list.
    // Never consume stale 0x3D frames buffered before this request (e.g. a
    // delayed Disconnect/Success from the previous step), and skip late
    // incoming 0x3D notifications that belong to a different action.
    const SonyFrame response = _session.sendAndAwaitMatchingFrame(
        SonyFrame{ .type = DataType::DataMdrNo2, .payload = std::move(payload) },
        [inquiredType, action](const SonyFrame& frame) {
            if (frame.type != DataType::DataMdrNo2 ||
                frame.payload.size() < 2 ||
                frame.payload[0] != kCommandNotifyExtendedParam ||
                frame.payload[1] != inquiredType) {
                return false;
            }
            const auto decoded = decodePeripheralActionResult(frame.payload);
            if (decoded.has_value() && decoded->action != action) {
                return false;
            }
            return true;
        },
        std::chrono::milliseconds(15000),
        /*consumeBuffered=*/false);

    const auto result = decodePeripheralActionResult(response.payload);
    if (!result.has_value() ||
        result->inquiredType != inquiredType ||
        result->action != action) {
        throw SonyException(SonyErrorCode::InvalidResponse,
                            "Malformed peripheral action response");
    }
    if (result->address != normalizedAddress) {
        throw SonyException(SonyErrorCode::InvalidResponse,
                            "Peripheral action response address mismatch");
    }
    if (result->outcome == PeripheralOutcome::Success ||
        result->outcome == PeripheralOutcome::InProgress) {
        return *result;
    }
    const std::string verb = actionVerb(action);
    if (result->outcome == PeripheralOutcome::Busy) {
        throw SonyException(SonyErrorCode::InvalidResponse,
                            "Headphones are busy while " + verb + " the device");
    }
    throw SonyException(SonyErrorCode::InvalidResponse,
                        "Headphones reported an error while " + verb + " the device");
}

SourceSwitchResult ProtocolV2Table2::switchPlayback(const std::string& address) {
    if (!supportsSourceSwitch()) {
        throw SonyException(SonyErrorCode::Unsupported,
                            "Peripheral source switching is not supported by this device");
    }
    const std::string normalizedAddress = normalizeAddress(address);
    std::vector<uint8_t> payload = {
        kCommandSetExtendedParam,
        kInquiredSourceSwitch,
    };
    payload.insert(payload.end(), normalizedAddress.begin(), normalizedAddress.end());

    const SonyFrame response = _session.sendAndAwaitMatchingFrame(
        SonyFrame{ .type = DataType::DataMdrNo2, .payload = std::move(payload) },
        [](const SonyFrame& frame) {
            return frame.type == DataType::DataMdrNo2 &&
                   frame.payload.size() >= 2 &&
                   frame.payload[0] == kCommandNotifyExtendedParam &&
                   frame.payload[1] == kInquiredSourceSwitch;
        },
        std::chrono::milliseconds(10000),
        /*consumeBuffered=*/false);

    const auto result = decodeSourceSwitchResult(response.payload);
    if (!result.has_value()) {
        throw SonyException(SonyErrorCode::InvalidResponse,
                            "Malformed source switch response");
    }
    const auto responseAddress =
        decodeAddress(response.payload.data() + 3, kAddressLength);
    if (!responseAddress.has_value() || *responseAddress != normalizedAddress) {
        throw SonyException(SonyErrorCode::InvalidResponse,
                            "Source switch response address mismatch");
    }
    if (*result != SourceSwitchResult::Success) {
        throw SonyException(SonyErrorCode::InvalidResponse,
                            sourceSwitchFailureMessage(*result));
    }
    return *result;
}

} // namespace sony::protocol
