#pragma once

#include "PeripheralTypes.h"
#include "SemanticTypes.h"
#include "SonyError.h"
#include <string>
#include <vector>

namespace sony::protocol {

enum class ProtocolGeneration {
    V1,
    V2
};

class IProtocol {
public:
    virtual ~IProtocol() = default;

    [[nodiscard]] virtual ProtocolGeneration generation() const noexcept = 0;

    virtual void initDevice() = 0;

    virtual BatteryState getBattery() = 0;

    virtual NoiseControlState getNoiseControl() = 0;
    virtual void setNoiseControl(const NoiseControlState& state) = 0;

    virtual EqualizerState getEqualizer() = 0;
    virtual void setEqualizerPreset(int preset) = 0;
    // bands.size() is 5 for legacy devices, 10 for tenBandEqualizer devices
    // (clearBass is ignored by implementations in the latter case).
    virtual void setEqualizerCustom(int clearBass, const std::vector<int>& bands) = 0;

    virtual bool getDsee() = 0;
    virtual void setDsee(bool enabled) = 0;

    virtual std::string getFirmwareVersion() = 0;
    virtual std::string getCodec() = 0;

    virtual int getAutoPowerOff() = 0;
    virtual void setAutoPowerOff(int index) = 0;

    virtual bool getSpeakToChat() = 0;
    virtual void setSpeakToChat(bool enabled) = 0;

    virtual bool getAdaptiveVolume() = 0;
    virtual void setAdaptiveVolume(bool enabled) = 0;

    // MDR v2 Table 2 peripheral (multipoint) device management. V1 devices and
    // V2 devices without the advertised Table 2 functions keep these defaults.
    [[nodiscard]] virtual bool table2Supported() const noexcept { return false; }
    [[nodiscard]] virtual Table2Capabilities table2Capabilities() const { return {}; }

    virtual PeripheralList getPeripheralDevices() {
        throw SonyException(SonyErrorCode::Unsupported,
                            "Peripheral device management is not supported by this device");
    }
    virtual PeripheralActionResult connectPeripheral(const std::string& /*address*/) {
        throw SonyException(SonyErrorCode::Unsupported,
                            "Peripheral device management is not supported by this device");
    }
    virtual PeripheralActionResult disconnectPeripheral(const std::string& /*address*/) {
        throw SonyException(SonyErrorCode::Unsupported,
                            "Peripheral device management is not supported by this device");
    }
    virtual SourceSwitchResult switchPeripheralPlayback(const std::string& /*address*/) {
        throw SonyException(SonyErrorCode::Unsupported,
                            "Peripheral source switching is not supported by this device");
    }
};

} // namespace sony::protocol
