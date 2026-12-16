#pragma once

#include "PeripheralTypes.h"
#include "SonyProtocolSession.h"

#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace sony::protocol {

// MDR v2 Table 2 peripheral (multipoint) commands. Every frame in this class
// travels on DataType::DataMdrNo2 (0x0E); never use Table 1 for these opcodes.
class ProtocolV2Table2 {
public:
    explicit ProtocolV2Table2(SonyProtocolSession& session);

    // Sends CONNECT_GET_SUPPORT_FUNCTION (06 00) on Table 2 and parses
    // CONNECT_RET_SUPPORT_FUNCTION (07 00). Returns false on timeout or a
    // malformed reply and leaves capabilities unsupported.
    bool initialize(std::chrono::milliseconds timeout = std::chrono::milliseconds(1500));

    [[nodiscard]] const Table2Capabilities& capabilities() const noexcept;
    [[nodiscard]] bool supportsDeviceManagement() const noexcept;
    [[nodiscard]] bool supportsSourceSwitch() const noexcept;

    // 36 <listInquiredType> -> 37 <listInquiredType>
    PeripheralList getPeripheralList();

    // 3C <t> 01/00 <mac17> -> 3D <t> 01/00 <action> <rawResult> <mac17>.
    // In-progress results are awaited until a terminal result or timeout.
    PeripheralActionResult connectDevice(const std::string& address);
    PeripheralActionResult disconnectDevice(const std::string& address);

    // 3C 01 <mac17> -> 3D 01 <SourceSwitchResult> <mac17>. Non-success
    // results and address mismatches throw.
    SourceSwitchResult switchPlayback(const std::string& address);

    // Public, bounds-checked decoders used by tests and notification parsing.
    [[nodiscard]] static std::optional<PeripheralList> decodePeripheralList(
        std::span<const uint8_t> payload);
    [[nodiscard]] static std::optional<PeripheralActionResult> decodePeripheralActionResult(
        std::span<const uint8_t> payload);
    [[nodiscard]] static std::optional<SourceSwitchResult> decodeSourceSwitchResult(
        std::span<const uint8_t> payload);
    [[nodiscard]] static std::optional<std::vector<Table2Function>> decodeSupportFunctions(
        std::span<const uint8_t> payload);
    [[nodiscard]] static Table2Capabilities capabilitiesFromFunctions(
        const std::vector<Table2Function>& functions, bool supported = true);

    // Validates AA:BB:CC:DD:EE:FF (17 ASCII chars) and returns uppercase.
    // Throws std::invalid_argument for a malformed address.
    [[nodiscard]] static std::string normalizeAddress(const std::string& address);

private:
    [[nodiscard]] PeripheralActionResult _setConnection(
        const std::string& address, PeripheralAction action);

    SonyProtocolSession& _session;
    Table2Capabilities _capabilities;
};

} // namespace sony::protocol
