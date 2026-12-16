#include <catch2/catch_test_macros.hpp>

#include "sony/protocol/DeviceEventDispatcher.h"
#include "sony/protocol/FrameCodec.h"
#include "sony/protocol/ProtocolV1.h"
#include "sony/protocol/ProtocolV2.h"
#include "sony/protocol/ProtocolV2Table2.h"
#include "sony/protocol/SonyError.h"
#include "sony/transport/FakeTransport.h"
#include "ReplyingFakeTransport.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace sony;
using namespace sony::protocol;
using namespace sony::transport;
using sony::test::ReplyingFakeTransport;

namespace {

constexpr const char* kMacA = "AA:BB:CC:DD:EE:FF";
constexpr const char* kMacB = "11:22:33:44:55:66";
constexpr const char* kMacC = "00:11:22:33:44:55";

SonyFrame ackFrame(uint8_t sequence = 0) {
    return SonyFrame{ .type = DataType::Ack, .sequence = sequence, .payload = {} };
}

SonyFrame dataFrame(DataType type, uint8_t sequence, std::vector<uint8_t> payload) {
    return SonyFrame{ .type = type, .sequence = sequence, .payload = std::move(payload) };
}

SonyFrame t1Frame(uint8_t sequence, std::vector<uint8_t> payload) {
    return dataFrame(DataType::DataMdr, sequence, std::move(payload));
}

SonyFrame t2Frame(uint8_t sequence, std::vector<uint8_t> payload) {
    return dataFrame(DataType::DataMdrNo2, sequence, std::move(payload));
}

void appendMac(std::vector<uint8_t>& out, const char* mac) {
    const std::string value{mac};
    out.insert(out.end(), value.begin(), value.end());
}

struct DeviceSpec {
    const char* address;
    uint8_t slot;
    uint32_t classOfDevice;
    const char* name;
};

std::vector<uint8_t> makeListPayload(
    uint8_t command,
    uint8_t inquiredType,
    const std::vector<DeviceSpec>& devices,
    uint8_t playbackRightSlot) {
    std::vector<uint8_t> payload{ command, inquiredType, static_cast<uint8_t>(devices.size()) };
    for (const auto& device : devices) {
        appendMac(payload, device.address);
        payload.push_back(device.slot);
        if (inquiredType == 0x02) {
            payload.push_back(static_cast<uint8_t>((device.classOfDevice >> 16) & 0xFF));
            payload.push_back(static_cast<uint8_t>((device.classOfDevice >> 8) & 0xFF));
            payload.push_back(static_cast<uint8_t>(device.classOfDevice & 0xFF));
        }
        const std::string name{device.name};
        payload.push_back(static_cast<uint8_t>(name.size()));
        payload.insert(payload.end(), name.begin(), name.end());
    }
    payload.push_back(playbackRightSlot);
    return payload;
}

std::vector<uint8_t> makeActionPayload(
    uint8_t inquiredType,
    uint8_t action,
    uint8_t rawResult,
    const char* mac = kMacA) {
    std::vector<uint8_t> payload{ 0x3D, inquiredType, action, rawResult };
    appendMac(payload, mac);
    return payload;
}

std::vector<uint8_t> makeSourceSwitchPayload(uint8_t result, const char* mac = kMacA) {
    std::vector<uint8_t> payload{ 0x3D, 0x01, result };
    appendMac(payload, mac);
    return payload;
}

std::vector<uint8_t> makeSupportFunctionsPayload(
    const std::vector<Table2Function>& functions) {
    std::vector<uint8_t> payload{ 0x07, 0x00, static_cast<uint8_t>(functions.size()) };
    for (const auto& function : functions) {
        payload.push_back(function.function);
        payload.push_back(function.priority);
    }
    return payload;
}

std::vector<std::vector<uint8_t>> dataPayloadsOfType(const FakeTransport& fake, DataType type) {
    std::vector<std::vector<uint8_t>> payloads;
    for (const auto& raw : fake.sentFrames()) {
        const auto frame = FrameCodec::decode(raw);
        if (frame.type == type) {
            payloads.push_back(frame.payload);
        }
    }
    return payloads;
}

struct Table2Fixture {
    ReplyingFakeTransport fake;
    SonyProtocolSession session;
    ProtocolV2Table2 table2;

    Table2Fixture()
        : session(&fake), table2(session) {
        session.connect(kMacA);
    }

    void initializeWith(const std::vector<Table2Function>& functions) {
        fake.queueReply({
            ackFrame(0),
            t2Frame(1, makeSupportFunctionsPayload(functions)),
        });
        REQUIRE(table2.initialize(std::chrono::milliseconds(500)));
    }
};

} // namespace

TEST_CASE("ProtocolV2Table2: decodes a list with Class of Device", "[protocol][table2]") {
    const auto payload = makeListPayload(
        0x37,
        0x02,
        {
            { kMacA, 1, 0x2E410C, "Work PC" },
            { kMacB, 0, 0xFFFFFF, "" },
            { kMacC, 2, 0x2E5A0C, "Pixel 9" },
        },
        0x01);

    const auto list = ProtocolV2Table2::decodePeripheralList(payload);
    REQUIRE(list.has_value());
    REQUIRE(list->inquiredType == 0x02);
    REQUIRE(list->playbackRightSlot == 0x01);
    REQUIRE(list->devices.size() == 3);

    CHECK(list->devices[0].address == kMacA);
    CHECK(list->devices[0].name == "Work PC");
    CHECK(list->devices[0].slot == 1);
    CHECK(list->devices[0].hasClassOfDevice);
    CHECK(list->devices[0].classOfDevice == 0x2E410C);

    CHECK(list->devices[1].address == kMacB);
    CHECK(list->devices[1].name.empty());
    CHECK(list->devices[1].slot == 0);
    CHECK_FALSE(list->devices[1].hasClassOfDevice);
    CHECK(list->devices[1].classOfDevice == 0xFFFFFF);

    CHECK(list->devices[2].address == kMacC);
    CHECK(list->devices[2].name == "Pixel 9");
    CHECK(list->devices[2].slot == 2);
    CHECK(list->devices[2].hasClassOfDevice);
    CHECK(list->devices[2].classOfDevice == 0x2E5A0C);
}

TEST_CASE("ProtocolV2Table2: decodes type 0x00 lists without Class of Device", "[protocol][table2]") {
    const auto payload = makeListPayload(
        0x39,
        0x00,
        {
            { kMacA, 1, 0xFFFFFF, "Phone" },
            { kMacB, 0, 0xFFFFFF, "" },
        },
        0x00);

    const auto list = ProtocolV2Table2::decodePeripheralList(payload);
    REQUIRE(list.has_value());
    CHECK(list->inquiredType == 0x00);
    CHECK(list->playbackRightSlot == 0x00);
    REQUIRE(list->devices.size() == 2);
    CHECK(list->devices[0].address == kMacA);
    CHECK(list->devices[0].slot == 1);
    CHECK_FALSE(list->devices[0].hasClassOfDevice);
    CHECK(list->devices[0].classOfDevice == 0xFFFFFF);
    CHECK(list->devices[0].name == "Phone");
    CHECK(list->devices[1].slot == 0);
    CHECK(list->devices[1].name.empty());
}

TEST_CASE("ProtocolV2Table2: accepts zero and more than two saved devices", "[protocol][table2]") {
    SECTION("zero devices still carries the playback slot byte") {
        const auto list = ProtocolV2Table2::decodePeripheralList(
            std::vector<uint8_t>{ 0x37, 0x00, 0x00, 0x00 });
        REQUIRE(list.has_value());
        CHECK(list->devices.empty());
        CHECK(list->playbackRightSlot == 0x00);
    }

    SECTION("five saved devices in list order") {
        const std::vector<DeviceSpec> specs = {
            { kMacA, 1, 0x2E410C, "One" },
            { kMacB, 2, 0x2E5A0C, "Two" },
            { kMacC, 0, 0xFFFFFF, "Three" },
            { "01:02:03:04:05:06", 0, 0xFFFFFF, "" },
            { "0A:0B:0C:0D:0E:0F", 0, 0xFFFFFF, "Five" },
        };
        const auto list = ProtocolV2Table2::decodePeripheralList(
            makeListPayload(0x37, 0x02, specs, 0x02));
        REQUIRE(list.has_value());
        REQUIRE(list->devices.size() == 5);
        CHECK(list->devices[4].address == "0A:0B:0C:0D:0E:0F");
        CHECK(list->devices[4].name == "Five");
        CHECK(list->playbackRightSlot == 0x02);
    }
}

TEST_CASE("ProtocolV2Table2: normalizes valid addresses and rejects malformed list bytes", "[protocol][table2]") {
    const auto lowerCase = makeListPayload(
        0x37, 0x02, { { "aa:bb:cc:dd:ee:ff", 1, 0x2E410C, "Lower" } }, 0x01);
    const auto list = ProtocolV2Table2::decodePeripheralList(lowerCase);
    REQUIRE(list.has_value());
    CHECK(list->devices[0].address == kMacA);

    const auto valid = makeListPayload(
        0x37, 0x02, { { kMacA, 1, 0x2E410C, "PC" } }, 0x01);

    SECTION("rejects short or extra payloads") {
        CHECK_FALSE(ProtocolV2Table2::decodePeripheralList(
            std::vector<uint8_t>{}).has_value());
        CHECK_FALSE(ProtocolV2Table2::decodePeripheralList(
            std::vector<uint8_t>{ 0x37, 0x02, 0x00 }).has_value());
        auto truncated = valid;
        truncated.pop_back();
        CHECK_FALSE(ProtocolV2Table2::decodePeripheralList(truncated).has_value());
        auto extra = valid;
        extra.push_back(0x00);
        CHECK_FALSE(ProtocolV2Table2::decodePeripheralList(extra).has_value());
    }

    SECTION("rejects a truncated device record") {
        auto truncated = valid;
        truncated.resize(10);
        CHECK_FALSE(ProtocolV2Table2::decodePeripheralList(truncated).has_value());
    }

    SECTION("rejects a name longer than the remaining payload") {
        auto bad = valid;
        // Type 0x02 layout: cmd, type, count, mac(17), slot, cod(3), nameLen ...
        bad[3 + 17 + 1 + 3] = 0x7F;
        CHECK_FALSE(ProtocolV2Table2::decodePeripheralList(bad).has_value());
    }

    SECTION("rejects missing Class of Device bytes") {
        const auto noCod = makeListPayload(
            0x37, 0x00, { { kMacA, 1, 0x2E410C, "PC" } }, 0x01);
        auto forged = noCod;
        forged[1] = 0x02;
        CHECK_FALSE(ProtocolV2Table2::decodePeripheralList(forged).has_value());
    }

    SECTION("rejects wrong command and inquired type") {
        auto wrongCommand = valid;
        wrongCommand[0] = 0x36;
        CHECK_FALSE(ProtocolV2Table2::decodePeripheralList(wrongCommand).has_value());
        auto wrongType = valid;
        wrongType[1] = 0x01;
        CHECK_FALSE(ProtocolV2Table2::decodePeripheralList(wrongType).has_value());
    }

    SECTION("rejects an invalid MAC in the record") {
        auto badMac = valid;
        badMac[3] = 'Z';
        CHECK_FALSE(ProtocolV2Table2::decodePeripheralList(badMac).has_value());
    }
}

TEST_CASE("ProtocolV2Table2: decodes peripheral action results", "[protocol][table2]") {
    SECTION("connect success") {
        const auto result = ProtocolV2Table2::decodePeripheralActionResult(
            makeActionPayload(0x02, 0x01, 0x10));
        REQUIRE(result.has_value());
        CHECK(result->inquiredType == 0x02);
        CHECK(result->action == PeripheralAction::Connect);
        CHECK(result->rawResult == 0x10);
        CHECK(result->outcome == PeripheralOutcome::Success);
        CHECK(result->address == kMacA);
    }

    SECTION("in progress, busy and error outcomes") {
        const auto inProgress = ProtocolV2Table2::decodePeripheralActionResult(
            makeActionPayload(0x02, 0x01, 0x12));
        REQUIRE(inProgress.has_value());
        CHECK(inProgress->outcome == PeripheralOutcome::InProgress);

        const auto busy = ProtocolV2Table2::decodePeripheralActionResult(
            makeActionPayload(0x02, 0x00, 0x03));
        REQUIRE(busy.has_value());
        CHECK(busy->action == PeripheralAction::Disconnect);
        CHECK(busy->outcome == PeripheralOutcome::Busy);

        const auto error = ProtocolV2Table2::decodePeripheralActionResult(
            makeActionPayload(0x00, 0x02, 0x21));
        REQUIRE(error.has_value());
        CHECK(error->inquiredType == 0x00);
        CHECK(error->action == PeripheralAction::Unpair);
        CHECK(error->outcome == PeripheralOutcome::Error);
    }

    SECTION("rejects malformed action results") {
        auto wrongHighNibble = makeActionPayload(0x02, 0x01, 0x21);
        CHECK_FALSE(ProtocolV2Table2::decodePeripheralActionResult(wrongHighNibble).has_value());

        auto invalidOutcome = makeActionPayload(0x02, 0x01, 0x14);
        CHECK_FALSE(ProtocolV2Table2::decodePeripheralActionResult(invalidOutcome).has_value());

        auto invalidAction = makeActionPayload(0x02, 0x03, 0x30);
        CHECK_FALSE(ProtocolV2Table2::decodePeripheralActionResult(invalidAction).has_value());

        auto invalidType = makeActionPayload(0x01, 0x01, 0x10);
        CHECK_FALSE(ProtocolV2Table2::decodePeripheralActionResult(invalidType).has_value());

        auto sourceSwitchShape = makeActionPayload(0x01, 0x00, 0x00);
        CHECK_FALSE(ProtocolV2Table2::decodePeripheralActionResult(sourceSwitchShape).has_value());

        auto wrongSize = makeActionPayload(0x02, 0x01, 0x10);
        wrongSize.pop_back();
        CHECK_FALSE(ProtocolV2Table2::decodePeripheralActionResult(wrongSize).has_value());

        auto badMac = makeActionPayload(0x02, 0x01, 0x10);
        badMac[4] = 'G';
        CHECK_FALSE(ProtocolV2Table2::decodePeripheralActionResult(badMac).has_value());
    }
}

TEST_CASE("ProtocolV2Table2: decodes source switch results", "[protocol][table2]") {
    CHECK(ProtocolV2Table2::decodeSourceSwitchResult(
              makeSourceSwitchPayload(0x00)) == SourceSwitchResult::Success);
    CHECK(ProtocolV2Table2::decodeSourceSwitchResult(
              makeSourceSwitchPayload(0x01)) == SourceSwitchResult::Failed);
    CHECK(ProtocolV2Table2::decodeSourceSwitchResult(
              makeSourceSwitchPayload(0x02)) == SourceSwitchResult::FailedCalling);
    CHECK(ProtocolV2Table2::decodeSourceSwitchResult(
              makeSourceSwitchPayload(0x03)) == SourceSwitchResult::FailedA2dpNotConnected);
    CHECK(ProtocolV2Table2::decodeSourceSwitchResult(
              makeSourceSwitchPayload(0x04)) == SourceSwitchResult::FailedVoiceAssistantPriority);

    CHECK_FALSE(ProtocolV2Table2::decodeSourceSwitchResult(
                    makeSourceSwitchPayload(0x05)).has_value());
    auto wrongSubtype = makeSourceSwitchPayload(0x00);
    wrongSubtype[1] = 0x02;
    CHECK_FALSE(ProtocolV2Table2::decodeSourceSwitchResult(wrongSubtype).has_value());
    auto wrongSize = makeSourceSwitchPayload(0x00);
    wrongSize.pop_back();
    CHECK_FALSE(ProtocolV2Table2::decodeSourceSwitchResult(wrongSize).has_value());
    auto correct = makeSourceSwitchPayload(0x00);
    correct.pop_back();
    correct.insert(correct.end(), {'0', '0'});
    CHECK_FALSE(ProtocolV2Table2::decodeSourceSwitchResult(correct).has_value());
}

TEST_CASE("ProtocolV2Table2: decodes Table 2 support function lists", "[protocol][table2]") {
    const auto functions = ProtocolV2Table2::decodeSupportFunctions(
        std::vector<uint8_t>{ 0x07, 0x00, 0x03, 0x30, 0x05, 0x31, 0x01, 0x32, 0x02 });
    REQUIRE(functions.has_value());
    REQUIRE(functions->size() == 3);
    CHECK((*functions)[0].function == 0x30);
    CHECK((*functions)[0].priority == 0x05);
    CHECK((*functions)[1].function == 0x31);
    CHECK((*functions)[1].priority == 0x01);
    CHECK((*functions)[2].function == 0x32);
    CHECK((*functions)[2].priority == 0x02);

    const auto empty = ProtocolV2Table2::decodeSupportFunctions(
        std::vector<uint8_t>{ 0x07, 0x00, 0x00 });
    REQUIRE(empty.has_value());
    CHECK(empty->empty());

    CHECK_FALSE(ProtocolV2Table2::decodeSupportFunctions(
                    std::vector<uint8_t>{ 0x06, 0x00, 0x00 }).has_value());
    CHECK_FALSE(ProtocolV2Table2::decodeSupportFunctions(
                    std::vector<uint8_t>{ 0x07, 0x01, 0x00 }).has_value());
    CHECK_FALSE(ProtocolV2Table2::decodeSupportFunctions(
                    std::vector<uint8_t>{ 0x07, 0x00, 0x01, 0x30 }).has_value());
    CHECK_FALSE(ProtocolV2Table2::decodeSupportFunctions(
                    std::vector<uint8_t>{ 0x07, 0x00, 0x01, 0x30, 0x01, 0x31, 0x02 }).has_value());
}

TEST_CASE("ProtocolV2Table2: derives capabilities and list type from functions", "[protocol][table2]") {
    const auto empty = ProtocolV2Table2::capabilitiesFromFunctions({});
    CHECK(empty.supported);
    CHECK_FALSE(empty.pairedDeviceManagement);
    CHECK_FALSE(empty.withClassOfDevice);
    CHECK_FALSE(empty.sourceSwitch);
    CHECK_FALSE(empty.musicHandover);
    CHECK(empty.listInquiredType == 0x00);

    const auto classic = ProtocolV2Table2::capabilitiesFromFunctions({ { 0x30, 0x01 } });
    CHECK(classic.pairedDeviceManagement);
    CHECK_FALSE(classic.withClassOfDevice);
    CHECK(classic.listInquiredType == 0x00);

    const auto withCod = ProtocolV2Table2::capabilitiesFromFunctions({ { 0x32, 0x02 } });
    CHECK(withCod.pairedDeviceManagement);
    CHECK(withCod.withClassOfDevice);
    CHECK(withCod.listInquiredType == 0x02);

    const auto withCodLe = ProtocolV2Table2::capabilitiesFromFunctions({ { 0x33, 0x02 } });
    CHECK(withCodLe.pairedDeviceManagement);
    CHECK(withCodLe.withClassOfDevice);
    CHECK(withCodLe.listInquiredType == 0x02);

    const auto both = ProtocolV2Table2::capabilitiesFromFunctions({ { 0x30, 0x01 }, { 0x32, 0x02 } });
    CHECK(both.pairedDeviceManagement);
    CHECK(both.withClassOfDevice);
    CHECK(both.listInquiredType == 0x02);

    const auto extras = ProtocolV2Table2::capabilitiesFromFunctions(
        { { 0x31, 0x01 }, { 0x34, 0x04 }, { 0x99, 0x05 } });
    CHECK_FALSE(extras.pairedDeviceManagement);
    CHECK(extras.sourceSwitch);
    CHECK(extras.musicHandover);
    CHECK(extras.functions.size() == 3);
}

TEST_CASE("ProtocolV2Table2: requests the negotiated list type and parses the reply", "[protocol][table2]") {
    Table2Fixture fixture;
    fixture.initializeWith({ { 0x31, 0x01 }, { 0x32, 0x02 } });

    fixture.fake.queueReply({
        ackFrame(0),
        t2Frame(0, makeListPayload(
            0x37, 0x02, { { kMacA, 1, 0x2E410C, "Work PC" }, { kMacB, 0, 0xFFFFFF, "" } }, 0x01)),
    });

    const auto list = fixture.table2.getPeripheralList();
    REQUIRE(list.devices.size() == 2);
    CHECK(list.devices[0].name == "Work PC");
    CHECK(list.devices[1].address == kMacB);
    CHECK(list.playbackRightSlot == 0x01);

    const auto sent = dataPayloadsOfType(fixture.fake, DataType::DataMdrNo2);
    REQUIRE(sent.size() == 2);
    CHECK(sent[0] == std::vector<uint8_t>{ 0x06, 0x00 });
    CHECK(sent[1] == std::vector<uint8_t>{ 0x36, 0x02 });
}

TEST_CASE("ProtocolV2Table2: uses type 0x00 when only classic pairing is advertised", "[protocol][table2]") {
    Table2Fixture fixture;
    fixture.initializeWith({ { 0x30, 0x01 } });

    fixture.fake.queueReply({
        ackFrame(0),
        t2Frame(0, makeListPayload(
            0x37, 0x00, { { kMacC, 1, 0xFFFFFF, "Phone" } }, 0x01)),
    });

    const auto list = fixture.table2.getPeripheralList();
    REQUIRE(list.devices.size() == 1);
    CHECK(list.inquiredType == 0x00);
    CHECK(list.devices[0].address == kMacC);
    CHECK(list.devices[0].name == "Phone");

    const auto sent = dataPayloadsOfType(fixture.fake, DataType::DataMdrNo2);
    REQUIRE(sent.size() == 2);
    CHECK(sent[1] == std::vector<uint8_t>{ 0x36, 0x00 });
}

TEST_CASE("ProtocolV2Table2: rejects unsupported or malformed initialization", "[protocol][table2]") {
    SECTION("timeout leaves the helper unsupported") {
        ReplyingFakeTransport fake;
        SonyProtocolSession session(&fake);
        session.connect(kMacA);
        ProtocolV2Table2 table2(session);
        CHECK_FALSE(table2.initialize(std::chrono::milliseconds(10)));
        CHECK_FALSE(table2.capabilities().supported);
        CHECK_FALSE(table2.supportsDeviceManagement());
        CHECK_THROWS_AS(table2.getPeripheralList(), SonyException);
    }

    SECTION("malformed support-function reply leaves the helper unsupported") {
        ReplyingFakeTransport fake;
        SonyProtocolSession session(&fake);
        session.connect(kMacA);
        ProtocolV2Table2 table2(session);
        fake.queueReply({
            ackFrame(0),
            t2Frame(1, { 0x07, 0x00, 0x01 }),
        });
        CHECK_FALSE(table2.initialize(std::chrono::milliseconds(500)));
        CHECK_FALSE(table2.capabilities().supported);
    }

    SECTION("advertised source switch without device management") {
        Table2Fixture fixture;
        fixture.initializeWith({ { 0x31, 0x01 } });
        CHECK(fixture.table2.supportsSourceSwitch());
        CHECK_FALSE(fixture.table2.supportsDeviceManagement());
        CHECK_THROWS_AS(fixture.table2.getPeripheralList(), SonyException);
    }
}

TEST_CASE("ProtocolV2Table2: accepts an in-progress connect result without a terminal action frame",
          "[protocol][table2]") {
    Table2Fixture fixture;
    fixture.initializeWith({ { 0x31, 0x01 }, { 0x32, 0x02 } });

    // The headset may follow this with only a device-list notification (0x39)
    // when the connection finishes; no second 0x3D is guaranteed.
    fixture.fake.queueReply({
        ackFrame(0),
        t2Frame(0, makeActionPayload(0x02, 0x01, 0x12)),
    });

    const auto result = fixture.table2.connectDevice("aa:bb:cc:dd:ee:ff");
    CHECK(result.rawResult == 0x12);
    CHECK(result.outcome == PeripheralOutcome::InProgress);
    CHECK(result.action == PeripheralAction::Connect);
    CHECK(result.inquiredType == 0x02);
    CHECK(result.address == kMacA);

    const auto sent = dataPayloadsOfType(fixture.fake, DataType::DataMdrNo2);
    REQUIRE(sent.size() == 2);
    std::vector<uint8_t> expected{ 0x3C, 0x02, 0x01 };
    appendMac(expected, kMacA);
    CHECK(sent[1] == expected);
}

TEST_CASE("ProtocolV2Table2: disconnects and validates terminal outcomes", "[protocol][table2]") {
    SECTION("disconnect success") {
        Table2Fixture fixture;
        fixture.initializeWith({ { 0x32, 0x02 } });
        fixture.fake.queueReply({
            ackFrame(0),
            t2Frame(0, makeActionPayload(0x02, 0x00, 0x00, kMacB)),
        });

        const auto result = fixture.table2.disconnectDevice(kMacB);
        CHECK(result.action == PeripheralAction::Disconnect);
        CHECK(result.outcome == PeripheralOutcome::Success);

        const auto sent = dataPayloadsOfType(fixture.fake, DataType::DataMdrNo2);
        REQUIRE(sent.size() == 2);
        std::vector<uint8_t> expected{ 0x3C, 0x02, 0x00 };
        appendMac(expected, kMacB);
        CHECK(sent[1] == expected);
    }

    SECTION("terminal error throws") {
        Table2Fixture fixture;
        fixture.initializeWith({ { 0x32, 0x02 } });
        fixture.fake.queueReply({
            ackFrame(0),
            t2Frame(0, makeActionPayload(0x02, 0x01, 0x11)),
        });
        try {
            fixture.table2.connectDevice(kMacA);
            FAIL("Expected a peripheral action error");
        } catch (const SonyException& ex) {
            CHECK(ex.code() == SonyErrorCode::InvalidResponse);
            CHECK(std::string(ex.what()).find("error") != std::string::npos);
        }
    }

    SECTION("busy throws") {
        Table2Fixture fixture;
        fixture.initializeWith({ { 0x32, 0x02 } });
        fixture.fake.queueReply({
            ackFrame(0),
            t2Frame(0, makeActionPayload(0x02, 0x01, 0x13)),
        });
        try {
            fixture.table2.connectDevice(kMacA);
            FAIL("Expected a peripheral busy error");
        } catch (const SonyException& ex) {
            CHECK(ex.code() == SonyErrorCode::InvalidResponse);
            CHECK(std::string(ex.what()).find("busy") != std::string::npos);
        }
    }

    SECTION("address mismatch throws") {
        Table2Fixture fixture;
        fixture.initializeWith({ { 0x32, 0x02 } });
        fixture.fake.queueReply({
            ackFrame(0),
            t2Frame(0, makeActionPayload(0x02, 0x01, 0x10, kMacB)),
        });
        CHECK_THROWS_AS(fixture.table2.connectDevice(kMacA), SonyException);
    }

    SECTION("malformed result throws") {
        Table2Fixture fixture;
        fixture.initializeWith({ { 0x32, 0x02 } });
        fixture.fake.queueReply({
            ackFrame(0),
            t2Frame(0, std::vector<uint8_t>{ 0x3D, 0x02, 0x01 }),
        });
        CHECK_THROWS_AS(fixture.table2.connectDevice(kMacA), SonyException);
    }

    SECTION("invalid caller address throws before sending") {
        Table2Fixture fixture;
        fixture.initializeWith({ { 0x32, 0x02 } });
        CHECK_THROWS_AS(fixture.table2.connectDevice("not-a-mac"), std::invalid_argument);
        CHECK(fixture.table2.capabilities().pairedDeviceManagement);
    }
}

TEST_CASE("ProtocolV2Table2: switches playback and rejects failures", "[protocol][table2]") {
    Table2Fixture fixture;
    fixture.initializeWith({ { 0x31, 0x01 }, { 0x32, 0x02 } });

    SECTION("success sends 3C 01 MAC and parses 3D 01 00 MAC") {
        fixture.fake.queueReply({
            ackFrame(0),
            t2Frame(0, makeSourceSwitchPayload(0x00, kMacA)),
        });
        CHECK(fixture.table2.switchPlayback("aa:bb:cc:dd:ee:ff") ==
              SourceSwitchResult::Success);
        const auto sent = dataPayloadsOfType(fixture.fake, DataType::DataMdrNo2);
        REQUIRE(sent.size() == 2);
        std::vector<uint8_t> expected{ 0x3C, 0x01 };
        appendMac(expected, kMacA);
        CHECK(sent[1] == expected);
    }

    SECTION("non-success result throws") {
        fixture.fake.queueReply({
            ackFrame(0),
            t2Frame(0, makeSourceSwitchPayload(0x03)),
        });
        try {
            fixture.table2.switchPlayback(kMacA);
            FAIL("Expected source switch failure");
        } catch (const SonyException& ex) {
            CHECK(ex.code() == SonyErrorCode::InvalidResponse);
            CHECK(std::string(ex.what()).find("not connected") != std::string::npos);
        }
    }

    SECTION("address mismatch throws") {
        fixture.fake.queueReply({
            ackFrame(0),
            t2Frame(0, makeSourceSwitchPayload(0x00, kMacB)),
        });
        CHECK_THROWS_AS(fixture.table2.switchPlayback(kMacA), SonyException);
    }
}

TEST_CASE("ProtocolV2Table2: rejects source switch when not advertised", "[protocol][table2]") {
    Table2Fixture fixture;
    fixture.initializeWith({ { 0x32, 0x02 } });
    CHECK_FALSE(fixture.table2.supportsSourceSwitch());
    CHECK_THROWS_AS(fixture.table2.switchPlayback(kMacA), SonyException);
}

TEST_CASE("SonyProtocolSession: accepts and ACKs DataMdrNo2 responses", "[protocol][session][table2]") {
    ReplyingFakeTransport fake;
    SonyProtocolSession session(&fake);
    session.connect(kMacA);

    fake.queueReply({
        ackFrame(0),
        t2Frame(1, { 0x37, 0x02, 0x00, 0x00 }),
    });

    const SonyFrame result = session.sendAndAwaitResponse(
        SonyFrame{ .type = DataType::DataMdrNo2, .payload = { 0x36, 0x02 } },
        DataType::DataMdrNo2,
        0x37,
        0x02,
        std::chrono::milliseconds(500));
    CHECK(result.type == DataType::DataMdrNo2);
    CHECK(result.payload == std::vector<uint8_t>{ 0x37, 0x02, 0x00, 0x00 });

    const auto sentFrames = fake.sentFrames();
    REQUIRE(sentFrames.size() == 2);
    const auto request = FrameCodec::decode(sentFrames[0]);
    CHECK(request.type == DataType::DataMdrNo2);
    CHECK(request.payload == std::vector<uint8_t>{ 0x36, 0x02 });
    CHECK(request.sequence == 0);
    const auto ack = FrameCodec::decode(sentFrames[1]);
    CHECK(ack.type == DataType::Ack);
    CHECK(ack.sequence == 0); // 1 - incoming seq(1)
}

TEST_CASE("SonyProtocolSession: dispatches DataMdrNo2 notifications and ACKs them", "[protocol][session][table2]") {
    FakeTransport fake;
    SonyProtocolSession session(&fake);
    session.connect(kMacA);

    std::mutex mutex;
    std::condition_variable cv;
    std::vector<SonyFrame> notifications;
    session.onNotification([&](const SonyFrame& frame) {
        std::lock_guard lock(mutex);
        notifications.push_back(frame);
        cv.notify_all();
    });

    const auto payload = makeListPayload(
        0x39, 0x02, { { kMacA, 1, 0x2E410C, "Work PC" } }, 0x01);
    fake.queueIncoming(FrameCodec::encode(t2Frame(1, payload)));

    {
        std::unique_lock lock(mutex);
        REQUIRE(cv.wait_for(lock, std::chrono::milliseconds(1000), [&] {
            return !notifications.empty();
        }));
    }
    REQUIRE(notifications.size() == 1);
    CHECK(notifications[0].type == DataType::DataMdrNo2);
    CHECK(notifications[0].payload == payload);

    REQUIRE(fake.sentCount() == 1);
    const auto ack = FrameCodec::decode(fake.sentFrames().front());
    CHECK(ack.type == DataType::Ack);
    CHECK(ack.sequence == 0);
}

TEST_CASE("SonyProtocolSession: awaitFrame consumes buffered frames and lets non-matching frames notify", "[protocol][session][table2]") {
    FakeTransport fake;
    SonyProtocolSession session(&fake);
    session.connect(kMacA);

    std::mutex mutex;
    std::condition_variable cv;
    std::vector<SonyFrame> notifications;
    session.onNotification([&](const SonyFrame& frame) {
        std::lock_guard lock(mutex);
        notifications.push_back(frame);
        cv.notify_all();
    });

    std::atomic<bool> finished{false};
    bool waitOk = false;
    SonyFrame awaited;
    std::thread waiter([&] {
        try {
            awaited = session.awaitFrame(
                DataType::DataMdrNo2, 0x3D, 0x01, std::chrono::milliseconds(1000));
            waitOk = true;
        } catch (...) {
        }
        finished.store(true);
    });

    const auto nonMatching = t2Frame(1, { 0x39, 0x02, 0x00, 0x00 });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    fake.queueIncoming(FrameCodec::encode(nonMatching));
    {
        std::unique_lock lock(mutex);
        REQUIRE(cv.wait_for(lock, std::chrono::milliseconds(1000), [&] {
            return !notifications.empty();
        }));
    }
    CHECK_FALSE(finished.load());

    const auto matching = t2Frame(
        0, makeSourceSwitchPayload(0x00, kMacA));
    fake.queueIncoming(FrameCodec::encode(matching));
    waiter.join();

    REQUIRE(waitOk);
    CHECK(awaited.type == DataType::DataMdrNo2);
    CHECK(awaited.payload == matching.payload);
    {
        std::lock_guard lock(mutex);
        bool sawNonMatching = false;
        for (const auto& notification : notifications) {
            if (notification.payload == nonMatching.payload) {
                sawNonMatching = true;
                break;
            }
        }
        CHECK(sawNonMatching);
    }
}

TEST_CASE("SonyProtocolSession: response matching is type-aware for colliding 0x37 opcodes", "[protocol][session][table2]") {
    SECTION("Table 1 request skips a Table 2 0x37 frame") {
        ReplyingFakeTransport fake;
        SonyProtocolSession session(&fake);
        session.connect(kMacA);

        fake.queueReply({
            ackFrame(0),
            t2Frame(1, { 0x37, 0x00, 0x00, 0x00 }),   // Table 2 decoy, same opcode/subtype
            t1Frame(0, { 0x37, 0x00, 0xAA }),          // Table 1 response
        });

        const SonyFrame response = session.sendAndAwaitResponse(
            SonyFrame{ .type = DataType::DataMdr, .payload = { 0x37, 0x00 } },
            0x37,
            0x00,
            std::chrono::milliseconds(500));
        CHECK(response.type == DataType::DataMdr);
        CHECK(response.payload == std::vector<uint8_t>{ 0x37, 0x00, 0xAA });
    }

    SECTION("Table 2 request skips a Table 1 0x37 frame") {
        ReplyingFakeTransport fake;
        SonyProtocolSession session(&fake);
        session.connect(kMacA);

        fake.queueReply({
            ackFrame(0),
            t1Frame(1, { 0x37, 0x02, 0xBB }),          // Table 1 decoy, same opcode/subtype
            t2Frame(0, { 0x37, 0x02, 0x00, 0x00 }),    // Table 2 response
        });

        const SonyFrame response = session.sendAndAwaitResponse(
            SonyFrame{ .type = DataType::DataMdrNo2, .payload = { 0x36, 0x02 } },
            DataType::DataMdrNo2,
            0x37,
            0x02,
            std::chrono::milliseconds(500));
        CHECK(response.type == DataType::DataMdrNo2);
        CHECK(response.payload == std::vector<uint8_t>{ 0x37, 0x02, 0x00, 0x00 });
    }
}

TEST_CASE("ProtocolV2: initDevice reads Table 2 flag and populates capabilities", "[protocol][v2][table2]") {
    ReplyingFakeTransport fake;
    SonyProtocolSession session(&fake);
    session.connect(kMacA);

    fake.queueReply({
        ackFrame(0),
        t1Frame(1, { 0x01, 0x00, 0x03, 0x00, 0x20, 0x02, 0x00, 0x00 }),
    });
    fake.queueReply({
        ackFrame(1),
        t2Frame(0, makeSupportFunctionsPayload({ { 0x31, 0x01 }, { 0x32, 0x02 } })),
    });
    fake.queueReply({
        ackFrame(0),
        t2Frame(1, makeListPayload(
            0x37, 0x02, { { kMacA, 1, 0x2E410C, "Work PC" } }, 0x01)),
    });

    ProtocolV2 v2(session);
    v2.initDevice();

    CHECK(v2.table2Supported());
    const auto caps = v2.table2Capabilities();
    CHECK(caps.supported);
    CHECK(caps.pairedDeviceManagement);
    CHECK(caps.withClassOfDevice);
    CHECK(caps.sourceSwitch);
    CHECK(caps.listInquiredType == 0x02);

    const auto list = v2.getPeripheralDevices();
    REQUIRE(list.devices.size() == 1);
    CHECK(list.devices[0].address == kMacA);
    CHECK(list.playbackRightSlot == 0x01);

    const auto t1Sent = dataPayloadsOfType(fake, DataType::DataMdr);
    REQUIRE(t1Sent.size() == 1);
    CHECK(t1Sent[0] == std::vector<uint8_t>{ 0x00, 0x00 });
    const auto t2Sent = dataPayloadsOfType(fake, DataType::DataMdrNo2);
    REQUIRE(t2Sent.size() == 2);
    CHECK(t2Sent[0] == std::vector<uint8_t>{ 0x06, 0x00 });
    CHECK(t2Sent[1] == std::vector<uint8_t>{ 0x36, 0x02 });
}

TEST_CASE("ProtocolV2: initDevice leaves Table 2 off when disabled or malformed", "[protocol][v2][table2]") {
    SECTION("Table 2 disabled by protocol-info byte 7 = 0x01") {
        ReplyingFakeTransport fake;
        SonyProtocolSession session(&fake);
        session.connect(kMacA);
        fake.queueReply({
            ackFrame(0),
            t1Frame(1, { 0x01, 0x00, 0x03, 0x00, 0x20, 0x02, 0x00, 0x01 }),
        });

        ProtocolV2 v2(session);
        v2.initDevice();
        CHECK_FALSE(v2.table2Supported());
        CHECK_FALSE(v2.table2Capabilities().supported);
        CHECK_THROWS_AS(v2.getPeripheralDevices(), SonyException);
        CHECK(dataPayloadsOfType(fake, DataType::DataMdrNo2).empty());
    }

    SECTION("malformed protocol info fails closed") {
        ReplyingFakeTransport fake;
        SonyProtocolSession session(&fake);
        session.connect(kMacA);
        fake.queueReply({
            ackFrame(0),
            t1Frame(1, { 0x01, 0x00 }),
        });

        ProtocolV2 v2(session);
        REQUIRE_NOTHROW(v2.initDevice());
        CHECK_FALSE(v2.table2Supported());
        CHECK_FALSE(v2.table2Capabilities().supported);
        CHECK(dataPayloadsOfType(fake, DataType::DataMdrNo2).empty());
    }

    SECTION("Table 2 enabled but support-function reply malformed") {
        ReplyingFakeTransport fake;
        SonyProtocolSession session(&fake);
        session.connect(kMacA);
        fake.queueReply({
            ackFrame(0),
            t1Frame(1, { 0x01, 0x00, 0x03, 0x00, 0x20, 0x02, 0x00, 0x00 }),
        });
        fake.queueReply({
            ackFrame(0),
            t2Frame(1, { 0x07, 0x00, 0x01 }),
        });

        ProtocolV2 v2(session);
        REQUIRE_NOTHROW(v2.initDevice());
        CHECK(v2.table2Supported());
        CHECK_FALSE(v2.table2Capabilities().supported);
        CHECK_THROWS_AS(v2.getPeripheralDevices(), SonyException);
        CHECK_THROWS_AS(v2.switchPeripheralPlayback(kMacA), SonyException);
    }
}

TEST_CASE("ProtocolV1: inherits Unsupported Table 2 defaults", "[protocol][v1][table2]") {
    FakeTransport fake;
    SonyProtocolSession session(&fake);
    session.connect(kMacA);

    ProtocolV1 v1(session);
    CHECK_FALSE(v1.table2Supported());
    CHECK_FALSE(v1.table2Capabilities().supported);
    CHECK_THROWS_AS(v1.getPeripheralDevices(), SonyException);
    CHECK_THROWS_AS(v1.connectPeripheral(kMacA), SonyException);
    CHECK_THROWS_AS(v1.disconnectPeripheral(kMacA), SonyException);
    CHECK_THROWS_AS(v1.switchPeripheralPlayback(kMacA), SonyException);
    CHECK(fake.sentCount() == 0);

    try {
        v1.getPeripheralDevices();
        FAIL("Expected Unsupported");
    } catch (const SonyException& ex) {
        CHECK(ex.code() == SonyErrorCode::Unsupported);
    }
}

TEST_CASE("DeviceEventDispatcher: parses Table 2 list notifications into state without dispatching", "[events][table2]") {
    DeviceEventDispatcher dispatcher;
    DeviceState state;

    int peripheralEvents = 0;
    dispatcher.onPeripheralListChanged([&](const PeripheralListChanged&) {
        ++peripheralEvents;
    });

    const auto payload = makeListPayload(
        0x39, 0x02, { { kMacA, 1, 0x2E410C, "Work PC" }, { kMacB, 0, 0xFFFFFF, "" } }, 0x01);
    const SonyFrame frame{ .type = DataType::DataMdrNo2, .sequence = 1, .payload = payload };

    CHECK(dispatcher.parseNotification(frame, state));
    CHECK(state.peripheralListLoaded);
    REQUIRE(state.peripherals.size() == 2);
    CHECK(state.peripherals[0].address == kMacA);
    CHECK(state.peripherals[0].slot == 1);
    CHECK(state.peripherals[0].name == "Work PC");
    CHECK(state.peripherals[1].address == kMacB);
    CHECK(state.peripherals[1].slot == 0);
    CHECK(state.playbackRightSlot == 0x01);
    CHECK(peripheralEvents == 0);

    // Results are consumed synchronously by await paths, not as notifications.
    const SonyFrame resultFrame{
        .type = DataType::DataMdrNo2,
        .sequence = 0,
        .payload = makeActionPayload(0x02, 0x01, 0x10),
    };
    CHECK_FALSE(dispatcher.parseNotification(resultFrame, state));
}

TEST_CASE("DeviceEventDispatcher: manual PeripheralListChanged dispatch reaches listeners", "[events][table2]") {
    DeviceEventDispatcher dispatcher;
    PeripheralList received;
    int calls = 0;
    auto subscription = dispatcher.onPeripheralListChanged([&](const PeripheralListChanged& event) {
        ++calls;
        received = event.list;
    });

    PeripheralList list;
    list.playbackRightSlot = 1;
    list.inquiredType = 0x02;
    list.devices.push_back(PeripheralDevice{ .address = kMacA, .name = "Work PC", .slot = 1 });
    dispatcher.dispatch(PeripheralListChanged{ list });
    CHECK(calls == 1);
    CHECK(received.playbackRightSlot == 1);
    REQUIRE(received.devices.size() == 1);
    CHECK(received.devices[0].address == kMacA);

    dispatcher.removeListener(subscription);
    dispatcher.dispatch(PeripheralListChanged{ list });
    CHECK(calls == 1);
}

TEST_CASE("ProtocolV2Table2: ignores stale buffered and late out-of-order 0x3D / 0x37 frames",
          "[protocol][table2]") {
    SECTION("stale buffered Disconnect/Success does not poison subsequent Connect") {
        Table2Fixture fixture;
        fixture.initializeWith({ { 0x31, 0x01 }, { 0x32, 0x02 } });

        // Disconnect returns InProgress AND headset also appends a terminal
        // Disconnect/Success which lands in _unmatchedFrames.
        fixture.fake.queueReply({
            ackFrame(0),
            t2Frame(0, makeActionPayload(0x02, 0x00, 0x02, kMacB)),
            t2Frame(1, makeActionPayload(0x02, 0x00, 0x00, kMacB)),
        });
        const auto disc = fixture.table2.disconnectDevice(kMacB);
        CHECK(disc.outcome == PeripheralOutcome::InProgress);

        // Give the reader thread a moment to buffer the trailing Disconnect/Success.
        std::this_thread::sleep_for(std::chrono::milliseconds(50));

        // Subsequent Connect must ignore the buffered Disconnect/Success and wait
        // for its own Connect reply.
        fixture.fake.queueReply({
            ackFrame(1),
            t2Frame(0, makeActionPayload(0x02, 0x01, 0x10, kMacA)),
        });
        const auto conn = fixture.table2.connectDevice(kMacA);
        CHECK(conn.action == PeripheralAction::Connect);
        CHECK(conn.outcome == PeripheralOutcome::Success);
        CHECK(conn.address == kMacA);
    }

    SECTION("late Disconnect/Success arriving during Connect is skipped") {
        Table2Fixture fixture;
        fixture.initializeWith({ { 0x31, 0x01 }, { 0x32, 0x02 } });

        // Reply to Connect begins with a late Disconnect/Success for kMacB,
        // followed by the actual Connect/InProgress for kMacA.
        fixture.fake.queueReply({
            ackFrame(0),
            t2Frame(0, makeActionPayload(0x02, 0x00, 0x00, kMacB)),
            t2Frame(1, makeActionPayload(0x02, 0x01, 0x12, kMacA)),
        });
        const auto conn = fixture.table2.connectDevice(kMacA);
        CHECK(conn.action == PeripheralAction::Connect);
        CHECK(conn.outcome == PeripheralOutcome::InProgress);
        CHECK(conn.address == kMacA);
    }

    SECTION("stale buffered 0x37 does not satisfy a new getPeripheralList") {
        Table2Fixture fixture;
        fixture.initializeWith({ { 0x32, 0x02 } });

        // First GET returns two 0x37 frames; the second stays buffered.
        const auto stalePayload = makeListPayload(0x37, 0x02, { { kMacA, 1, 0x240414, "Old" } }, 1);
        const auto freshPayload = makeListPayload(0x37, 0x02, { { kMacB, 2, 0x240414, "Fresh" } }, 2);
        fixture.fake.queueReply({
            ackFrame(0),
            t2Frame(0, stalePayload),
            t2Frame(1, stalePayload),
        });
        const auto first = fixture.table2.getPeripheralList();
        REQUIRE(first.devices.size() == 1);
        CHECK(first.devices[0].name == "Old");

        std::this_thread::sleep_for(std::chrono::milliseconds(50));

        fixture.fake.queueReply({
            ackFrame(1),
            t2Frame(0, freshPayload),
        });
        const auto second = fixture.table2.getPeripheralList();
        REQUIRE(second.devices.size() == 1);
        CHECK(second.devices[0].name == "Fresh");
    }
}

TEST_CASE("SonyProtocolSession: interleaved DataMdr and DataMdrNo2 sharing one 1-bit sequence are not dropped",
          "[protocol][session][table2]") {
    ReplyingFakeTransport fake;
    SonyProtocolSession session(&fake);
    session.connect(kMacA);

    // Headset uses a single alternating 1-bit sequence across 0x0C and 0x0E:
    //   1. Table 1 (0x0C) seq=0 -> handshake / battery
    //   2. Table 2 (0x0E) seq=1 -> peripheral list (0x37)
    //   3. Table 1 (0x0C) seq=0 -> noise control (0x67)
    // Per-type duplicate tracking wrongly dropped frame #3 as a duplicate of #1.
    fake.queueReply({
        ackFrame(0),
        SonyFrame{ .type = DataType::DataMdr, .sequence = 0, .payload = { 0x23, 0x00, 0x54, 0x00 } },
    });
    const SonyFrame bat = session.sendAndAwaitResponse(
        SonyFrame{ .type = DataType::DataMdr, .payload = { 0x22, 0x00 } },
        DataType::DataMdr,
        0x23,
        0x00,
        std::chrono::milliseconds(500));
    REQUIRE(bat.payload.size() == 4);
    CHECK(bat.payload[2] == 0x54);

    fake.queueReply({
        ackFrame(1),
        t2Frame(1, { 0x37, 0x02, 0x00, 0x00 }),
    });
    const SonyFrame list = session.sendAndAwaitResponse(
        SonyFrame{ .type = DataType::DataMdrNo2, .payload = { 0x36, 0x02 } },
        DataType::DataMdrNo2,
        0x37,
        0x02,
        std::chrono::milliseconds(500));
    REQUIRE(list.payload.size() == 4);
    CHECK(list.payload[0] == 0x37);

    fake.queueReply({
        ackFrame(0),
        SonyFrame{ .type = DataType::DataMdr, .sequence = 0, .payload = { 0x67, 0x17, 0x01, 0x01, 0x00, 0x00, 0x0a } },
    });
    const SonyFrame nc = session.sendAndAwaitResponse(
        SonyFrame{ .type = DataType::DataMdr, .payload = { 0x66, 0x17 } },
        DataType::DataMdr,
        0x67,
        0x17,
        std::chrono::milliseconds(500));
    REQUIRE(nc.payload.size() == 7);
    CHECK(nc.payload[0] == 0x67);
}
