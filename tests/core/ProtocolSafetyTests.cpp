// Regression tests for the V1/V2 generation boundary at the *service* layer.
//
// ProtocolV1Tests already proves that ProtocolV1 never emits opcode 0x22, which
// means POWER OFF on first-generation devices and BATTERY on second-generation
// ones. That test passes even when the wrong protocol object is chosen, because
// it starts from a ProtocolV1 instance. The bug these tests cover is one layer
// up: a V1 device being handed a V2 session in the first place.
#include <catch2/catch_test_macros.hpp>

#include "sony/core/DeviceService.h"
#include "sony/core/SonyDevice.h"
#include "sony/protocol/FrameCodec.h"
#include "sony/transport/FakeTransport.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

using namespace sony;
using namespace sony::core;
using namespace sony::protocol;
using namespace sony::transport;

namespace {

constexpr uint8_t kPowerOffOnV1 = 0x22;

// Records every opcode written to the wire so a test can assert on what was
// actually transmitted rather than on which code path was taken.
class OpcodeRecordingTransport : public FakeTransport {
public:
    size_t send(std::span<const std::byte> data) override {
        size_t res = FakeTransport::send(data);
        if (!data.empty()) {
            std::vector<uint8_t> bytes(data.size());
            std::transform(data.begin(), data.end(), bytes.begin(),
                           [](std::byte b) { return static_cast<uint8_t>(b); });
            try {
                auto frame = FrameCodec::decode(bytes);
                if (frame.type == DataType::DataMdr && !frame.payload.empty()) {
                    opcodes.push_back(frame.payload[0]);
                }
            } catch (...) {
                // Partial or malformed frames are not interesting here.
            }
        }
        return res;
    }

    [[nodiscard]] bool sent(uint8_t opcode) const {
        return std::find(opcodes.begin(), opcodes.end(), opcode) != opcodes.end();
    }

    std::vector<uint8_t> opcodes;
};

std::shared_ptr<OpcodeRecordingTransport> makeTransport() {
    return std::make_shared<OpcodeRecordingTransport>();
}

// Answers the Table 1 exchange of a V1 or V2 device so a safety test stays
// fast, and records every Table 2 (DataMdrNo2) frame written. Table 2 queries
// are answered too, purely so a regression that wrongly emits one fails on the
// recorded frames instead of stalling inside a protocol timeout.
class SafetyProbeTransport : public FakeTransport {
public:
    enum class Handshake { Table2Enabled, Table2Disabled, SourceSwitchOnly };
    explicit SafetyProbeTransport(Handshake handshake) : _handshake(handshake) {}

    [[nodiscard]] std::vector<std::vector<uint8_t>> table2Requests() const {
        std::lock_guard lock(_probeMutex);
        return _table2Payloads;
    }

    size_t send(std::span<const std::byte> data) override {
        const size_t res = FakeTransport::send(data);
        std::vector<uint8_t> bytes(data.size());
        std::transform(data.begin(), data.end(), bytes.begin(),
                       [](std::byte b) { return static_cast<uint8_t>(b); });
        SonyFrame frame;
        try {
            frame = FrameCodec::decode(bytes);
        } catch (...) {
            return res;
        }
        if (frame.type != DataType::DataMdr && frame.type != DataType::DataMdrNo2) {
            return res; // host ACKs are not requests
        }
        {
            std::lock_guard lock(_probeMutex);
            if (frame.type == DataType::DataMdrNo2) _table2Payloads.push_back(frame.payload);
        }
        queueIncoming(FrameCodec::encode(SonyFrame{
            .type = DataType::Ack,
            .sequence = static_cast<uint8_t>(1 - (frame.sequence & 1)),
            .payload = {}}));
        _replyTo(frame);
        return res;
    }

private:
    static SonyFrame _data(DataType type, std::vector<uint8_t> payload) {
        return SonyFrame{.type = type, .sequence = 0, .payload = std::move(payload)};
    }

    void _queueData(SonyFrame frame) {
        std::lock_guard lock(_probeMutex);
        auto& next = _nextSequence[frame.type == DataType::DataMdrNo2 ? 1 : 0];
        frame.sequence = static_cast<uint8_t>(next++);
        queueIncoming(FrameCodec::encode(frame));
    }

    void _replyTo(const SonyFrame& frame) {
        const auto& p = frame.payload;
        if (p.empty()) return;
        if (frame.type == DataType::DataMdrNo2) {
            if (p.size() >= 2 && p[0] == 0x06) {
                std::vector<uint8_t> support{0x07, 0x00, 0x03, 0x30, 0x00, 0x32, 0x00, 0x34, 0x00};
                if (_handshake == Handshake::SourceSwitchOnly) {
                    support = {0x07, 0x00, 0x01, 0x31, 0x00};
                }
                _queueData(_data(DataType::DataMdrNo2, std::move(support)));
            } else if (p.size() >= 2 && p[0] == 0x36) {
                const uint8_t type = p[1];
                std::vector<uint8_t> reply{0x37, type, 0x01};
                const std::string mac = "AA:BB:CC:DD:EE:01";
                reply.insert(reply.end(), mac.begin(), mac.end());
                reply.push_back(0x00); // paired, not connected
                if (type == 0x02) {
                    reply.push_back(0xFF);
                    reply.push_back(0xFF);
                    reply.push_back(0xFF);
                }
                reply.push_back(0x00); // empty name
                reply.push_back(0x00); // no playback right slot
                _queueData(_data(DataType::DataMdrNo2, std::move(reply)));
            }
            return; // 3C actions are left unanswered: tests expect none to be sent
        }
        if (p[0] == 0x00 && p.size() >= 2 && p[1] == 0x00) {
            const uint8_t enable = _handshake == Handshake::Table2Disabled ? 0x01 : 0x00;
            _queueData(_data(DataType::DataMdr, {0x01, 0x00, 0x03, 0x00, 0x20, 0x02, 0x00, enable}));
        } else if (p[0] == 0x66) {
            if (p.size() >= 2 && p[1] == 0x02) {
                _queueData(_data(DataType::DataMdr, {0x67, 0x02, 0x01, 0x01, 0x00, 0x01, 0x00, 0x0a}));
            } else {
                const uint8_t layout = p.size() >= 2 ? p[1] : 0x17;
                _queueData(_data(DataType::DataMdr, {0x67, layout, 0x01, 0x01, 0x00, 0x00, 0x00}));
            }
        } else if (p[0] == 0x22 && p.size() >= 2) {
            _queueData(_data(DataType::DataMdr, {0x23, p[1], 0x55, 0x00}));
        } else if (p[0] == 0x10 && p.size() >= 2) {
            _queueData(_data(DataType::DataMdr, {0x11, p[1], 0x55, 0x00}));
        } else if (p[0] == 0x56 && p.size() >= 2) {
            _queueData(_data(DataType::DataMdr,
                             {0x57, p[1], 0x00, 0x06, 0x0a, 0x0a, 0x0a, 0x0a, 0x0a, 0x0a}));
        } else if (p[0] == 0xe6) {
            _queueData(_data(DataType::DataMdr, {0xe7, 0x01, 0x00}));
        }
    }

    Handshake _handshake;
    mutable std::mutex _probeMutex;
    std::vector<std::vector<uint8_t>> _table2Payloads;
    unsigned _nextSequence[2]{0, 0};
};

const auto expectUnsupported = [](auto&& call) {
    bool threw = false;
    SonyErrorCode code = SonyErrorCode::Timeout;
    try {
        call();
    } catch (const SonyException& ex) {
        threw = true;
        code = ex.code();
    }
    CHECK(threw);
    CHECK(code == SonyErrorCode::Unsupported);
};

} // namespace

TEST_CASE("Connecting a V1 device by name never sends the power-off opcode",
          "[core][protocol][v1][regression]") {
    auto transport = makeTransport();
    DeviceService service(transport, nullptr);

    service.connect(DeviceAddress("11:22:33:44:55:66"), "WH-1000XM3");

    REQUIRE(service.activeDevice() != nullptr);
    CHECK(service.activeDevice()->protocolVersion() == SonyProtocolVersion::V1);
    CHECK_FALSE(transport->sent(kPowerOffOnV1));
}

TEST_CASE("Connecting without a device name never sends the power-off opcode",
          "[core][protocol][v1][regression]") {
    // sonyd -d <address> used to label any address "WH-1000XM5", which selected
    // the V2 command set and switched legacy headphones off on connect. With no
    // name the profile must fall back to V1, not to V2.
    auto transport = makeTransport();
    DeviceService service(transport, nullptr);

    service.connect(DeviceAddress("11:22:33:44:55:66"));

    REQUIRE(service.activeDevice() != nullptr);
    CHECK(service.activeDevice()->protocolVersion() == SonyProtocolVersion::V1);
    CHECK_FALSE(transport->sent(kPowerOffOnV1));
}

TEST_CASE("An unrecognised device name is treated as V1",
          "[core][protocol][v1][regression]") {
    auto transport = makeTransport();
    DeviceService service(transport, nullptr);

    service.connect(DeviceAddress("11:22:33:44:55:66"), "Some Unknown Headset");

    REQUIRE(service.activeDevice() != nullptr);
    CHECK(service.activeDevice()->protocolVersion() == SonyProtocolVersion::V1);
    CHECK_FALSE(transport->sent(kPowerOffOnV1));
}

TEST_CASE("A V2 generation does not carry over to a later V1 connection",
          "[core][protocol][v1][regression]") {
    // The device object is reused across connects. Resolving the generation only
    // when a name was supplied left the previous device's V2 version in place.
    auto transport = makeTransport();
    DeviceService service(transport, nullptr);

    service.connect(DeviceAddress("11:22:33:44:55:66"), "WH-1000XM5");
    REQUIRE(service.activeDevice()->protocolVersion() == SonyProtocolVersion::V2);

    transport->opcodes.clear();
    service.connect(DeviceAddress("AA:BB:CC:DD:EE:FF"), "MDR-1000X");

    CHECK(service.activeDevice()->protocolVersion() == SonyProtocolVersion::V1);
    CHECK_FALSE(transport->sent(kPowerOffOnV1));
}

TEST_CASE("A known V2 device still selects the V2 command set",
          "[core][protocol][v2]") {
    // The safe default must not silently downgrade devices that do support V2.
    auto transport = makeTransport();
    DeviceService service(transport, nullptr);

    service.connect(DeviceAddress("11:22:33:44:55:66"), "WH-1000XM5");

    REQUIRE(service.activeDevice() != nullptr);
    CHECK(service.activeDevice()->protocolVersion() == SonyProtocolVersion::V2);
}

TEST_CASE("A V1 device never receives a Table 2 frame even when the API is called",
          "[core][protocol][v1][table2][regression]") {
    for (const char* name : {"WH-1000XM3", "WH-1000XM4", "Some Unknown Headset"}) {
        auto transport = std::make_shared<SafetyProbeTransport>(
            SafetyProbeTransport::Handshake::Table2Enabled);
        SonyDevice dev(transport, SonyProtocolVersion::V1);
        dev.connect(DeviceAddress("11:22:33:44:55:66"), name);

        REQUIRE(dev.isConnected());
        CHECK(dev.protocolVersion() == SonyProtocolVersion::V1);
        CHECK_FALSE(dev.capabilities().table2);
        CHECK_FALSE(dev.capabilities().peripheralManagement);
        CHECK_FALSE(dev.capabilities().sourceSwitch);
        CHECK(dev.snapshot()->features.at("peripherals").availability == "unsupported");
        CHECK_FALSE(dev.snapshot()->peripheralListLoaded);
        CHECK(transport->table2Requests().empty());

        // No Table 2 method may fall through to the protocol on this generation.
        expectUnsupported([&] { dev.connectPeripheral("AA:BB:CC:DD:EE:01"); });
        expectUnsupported([&] { dev.disconnectPeripheral("AA:BB:CC:DD:EE:01"); });
        expectUnsupported([&] { dev.switchPeripheralPlayback("AA:BB:CC:DD:EE:01"); });
        expectUnsupported([&] { dev.switchToPeripheral("AA:BB:CC:DD:EE:01"); });
        dev.refreshPeripheralDevices();
        CHECK(transport->table2Requests().empty());
        dev.disconnect();
    }
}

TEST_CASE("A V2 device whose handshake disables Table 2 never receives a Table 2 frame",
          "[core][protocol][v2][table2][regression]") {
    auto transport = std::make_shared<SafetyProbeTransport>(
        SafetyProbeTransport::Handshake::Table2Disabled);
    SonyDevice dev(transport, SonyProtocolVersion::V1);
    dev.connect(DeviceAddress("11:22:33:44:55:66"), "WH-1000XM5");

    REQUIRE(dev.isConnected());
    CHECK(dev.protocolVersion() == SonyProtocolVersion::V2);
    CHECK_FALSE(dev.capabilities().table2);
    CHECK_FALSE(dev.capabilities().peripheralManagement);
    CHECK_FALSE(dev.capabilities().sourceSwitch);
    CHECK(dev.snapshot()->features.at("peripherals").availability == "unsupported");
    CHECK_FALSE(dev.snapshot()->peripheralListLoaded);
    // Not even the 0x06 support-function query is sent when Table 2 is off.
    CHECK(transport->table2Requests().empty());

    expectUnsupported([&] { dev.connectPeripheral("AA:BB:CC:DD:EE:01"); });
    expectUnsupported([&] { dev.switchPeripheralPlayback("AA:BB:CC:DD:EE:01"); });
    expectUnsupported([&] { dev.switchToPeripheral("AA:BB:CC:DD:EE:01"); });
    dev.refreshPeripheralDevices();
    CHECK(transport->table2Requests().empty());
    dev.disconnect();
}

TEST_CASE("A V2 device advertising only source switch never gets device-management frames",
          "[core][protocol][v2][table2][regression]") {
    auto transport = std::make_shared<SafetyProbeTransport>(
        SafetyProbeTransport::Handshake::SourceSwitchOnly);
    SonyDevice dev(transport, SonyProtocolVersion::V1);
    dev.connect(DeviceAddress("11:22:33:44:55:66"), "WH-1000XM5");

    REQUIRE(dev.isConnected());
    CHECK(dev.capabilities().table2);
    CHECK(dev.capabilities().sourceSwitch);
    CHECK_FALSE(dev.capabilities().peripheralManagement);
    CHECK(dev.snapshot()->features.at("peripherals").availability == "unsupported");
    CHECK_FALSE(dev.snapshot()->peripheralListLoaded);

    // Only the Table 2 support-function exchange happened; there was no
    // connect-time list GET (0x36) or device action (0x3C).
    const auto requests = transport->table2Requests();
    REQUIRE(requests.size() == 1);
    CHECK(requests[0] == std::vector<uint8_t>{0x06, 0x00});

    expectUnsupported([&] { dev.connectPeripheral("AA:BB:CC:DD:EE:01"); });
    expectUnsupported([&] { dev.disconnectPeripheral("AA:BB:CC:DD:EE:01"); });
    expectUnsupported([&] { dev.switchToPeripheral("AA:BB:CC:DD:EE:01"); });
    dev.refreshPeripheralDevices();
    CHECK(transport->table2Requests().size() == 1);
    dev.disconnect();
}
