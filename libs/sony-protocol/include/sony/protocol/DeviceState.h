#pragma once

#include "PeripheralTypes.h"
#include "SemanticTypes.h"
#include <memory>
#include <map>
#include <chrono>

namespace sony::protocol {

struct FeatureStatus {
    std::string availability{"unknown"};
    int64_t lastSuccessMs{0};
    std::string error;
};
inline int64_t stateTimestamp() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}
struct DeviceState {
    std::map<std::string, FeatureStatus> features;
    BatteryState battery;
    NoiseControlState noiseControl;
    EqualizerState equalizer;

    bool dsee{false};

    std::string firmware;
    std::string codec;

    int autoPowerOff{0};
    bool speakToChat{false};
    bool adaptiveVolume{false};

    // Headphone-remembered pairings from Table 2 PERI_GET_PARAM / notifications.
    std::vector<PeripheralDevice> peripherals;
    uint8_t playbackRightSlot{0};
    bool peripheralListLoaded{false};
};

using DeviceStateSnapshot = std::shared_ptr<const DeviceState>;

} // namespace sony::protocol
