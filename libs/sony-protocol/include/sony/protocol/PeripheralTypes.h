#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace sony::protocol {

// One remembered pairing reported by the headset's Table 2 peripheral list.
// `slot` is the multipoint connection slot (0 = paired but not connected,
// 1..maxConnected while connected), never an index into a device array.
struct PeripheralDevice {
    std::string address;
    std::string name;
    uint8_t slot{0};
    uint32_t classOfDevice{0xFFFFFF};
    bool hasClassOfDevice{false};
};

struct PeripheralList {
    std::vector<PeripheralDevice> devices;
    uint8_t playbackRightSlot{0};
    uint8_t inquiredType{0};
};

enum class PeripheralAction : uint8_t {
    Disconnect = 0x00,
    Connect = 0x01,
    Unpair = 0x02
};

enum class PeripheralOutcome : uint8_t {
    Success = 0,
    Error = 1,
    InProgress = 2,
    Busy = 3
};

struct PeripheralActionResult {
    uint8_t inquiredType{0};
    PeripheralAction action{PeripheralAction::Connect};
    uint8_t rawResult{0};
    PeripheralOutcome outcome{PeripheralOutcome::Error};
    std::string address;
};

enum class SourceSwitchResult : uint8_t {
    Success = 0,
    Failed = 1,
    FailedCalling = 2,
    FailedA2dpNotConnected = 3,
    FailedVoiceAssistantPriority = 4
};

struct Table2Function {
    uint8_t function{0};
    uint8_t priority{0};
};

// Table 2 device-management capabilities derived from the FunctionType list
// returned by CONNECT_RET_SUPPORT_FUNCTION on DATA_MDR_NO2. This is a list of
// (FunctionType, priority) pairs; it is not a bitmask.
struct Table2Capabilities {
    bool supported{false};
    bool pairedDeviceManagement{false};
    bool withClassOfDevice{false};
    bool sourceSwitch{false};
    bool musicHandover{false};
    uint8_t listInquiredType{0};
    std::vector<Table2Function> functions;
};

} // namespace sony::protocol
