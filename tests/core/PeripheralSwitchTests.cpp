// Table 2 (multipoint) device management through SonyDevice and JsonProtocol.
//
// The transports here answer each outgoing data request from the headset's
// point of view: the ACK and the reply frames become readable only after the
// request was written. Pre-queued replies would race the session reader (see
// tests/protocol/ReplyingFakeTransport.h), so every scripted exchange below
// follows the request/reply order real hardware uses.
#include <catch2/catch_test_macros.hpp>

#include "sony/core/DeviceService.h"
#include "sony/core/JsonProtocol.h"
#include "sony/core/SonyDevice.h"
#include "sony/protocol/FrameCodec.h"
#include "sony/protocol/PeripheralTypes.h"
#include "sony/transport/FakeTransport.h"
#include "sony/transport/SonyError.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <exception>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace sony;
using namespace sony::core;
using namespace sony::protocol;
using namespace sony::transport;

namespace {

constexpr const char* kHeadphones = "WH-1000XM5";
constexpr const char* kPhone = "AA:BB:CC:DD:EE:01";
constexpr const char* kLaptop = "AA:BB:CC:DD:EE:02";
constexpr const char* kTablet = "AA:BB:CC:DD:EE:03";

SonyFrame t1(std::vector<uint8_t> payload) {
    return SonyFrame{.type = DataType::DataMdr, .sequence = 0, .payload = std::move(payload)};
}

SonyFrame t2(std::vector<uint8_t> payload) {
    return SonyFrame{.type = DataType::DataMdrNo2, .sequence = 0, .payload = std::move(payload)};
}

PeripheralDevice device(std::string address, uint8_t slot, std::string name, uint32_t cod = 0xFFFFFF) {
    return PeripheralDevice{
        .address = std::move(address),
        .name = std::move(name),
        .slot = slot,
        .classOfDevice = cod,
        .hasClassOfDevice = cod != 0xFFFFFF};
}

// A FakeTransport that releases one scripted reply group per outgoing data
// request (Table 1 DataMdr or Table 2 DataMdrNo2). Host ACKs for incoming
// device frames are ignored. Reply sequence numbers are assigned fresh per
// data type so the session's duplicate detection never drops a scripted frame.
class ScriptedTransport : public FakeTransport {
public:
    // Queue the data frames that answer the next outgoing data request. The
    // device ACK for that request is prepended automatically. Reply frame
    // sequence numbers are overwritten when the group is released.
    void queueReply(std::vector<SonyFrame> frames) {
        std::lock_guard lock(_replyMutex);
        _replies.push_back(std::move(frames));
    }

    // Deliver an unsolicited device frame with the next sequence number of
    // its data type.
    void pushNotification(std::vector<uint8_t> payload, DataType type = DataType::DataMdrNo2) {
        SonyFrame frame;
        frame.type = type;
        frame.payload = std::move(payload);
        {
            std::lock_guard lock(_sequenceMutex);
            auto& next = _nextSequence[type == DataType::DataMdrNo2 ? 1 : 0];
            frame.sequence = static_cast<uint8_t>(next++);
        }
        queueIncoming(FrameCodec::encode(frame));
    }

    std::vector<std::vector<uint8_t>> payloads(DataType type) const {
        std::lock_guard lock(_requestMutex);
        std::vector<std::vector<uint8_t>> result;
        for (const auto& request : _requests) {
            if (request.type == type) result.push_back(request.payload);
        }
        return result;
    }

    void clearRequests() {
        std::lock_guard lock(_requestMutex);
        _requests.clear();
    }

    size_t send(std::span<const std::byte> data) override {
        const size_t written = FakeTransport::send(data);
        std::vector<uint8_t> bytes;
        bytes.reserve(data.size());
        for (const auto b : data) bytes.push_back(static_cast<uint8_t>(b));
        SonyFrame request;
        try {
            request = FrameCodec::decode(bytes);
        } catch (...) {
            return written;
        }
        if (request.type != DataType::DataMdr && request.type != DataType::DataMdrNo2) {
            return written; // host ACKs are not requests
        }
        {
            std::lock_guard lock(_requestMutex);
            _requests.push_back(request);
        }
        std::vector<SonyFrame> reply;
        {
            std::lock_guard lock(_replyMutex);
            if (_replies.empty()) return written;
            reply = std::move(_replies.front());
            _replies.pop_front();
        }
        std::vector<uint8_t> encoded;
        {
            std::lock_guard lock(_sequenceMutex);
            const auto append = [&encoded](const SonyFrame& frame) {
                const auto out = FrameCodec::encode(frame);
                encoded.insert(encoded.end(), out.begin(), out.end());
            };
            append(SonyFrame{.type = DataType::Ack,
                             .sequence = static_cast<uint8_t>(1 - (request.sequence & 1)),
                             .payload = {}});
            for (auto frame : reply) {
                if (frame.type == DataType::DataMdr || frame.type == DataType::DataMdrNo2) {
                    auto& next = _nextSequence[frame.type == DataType::DataMdrNo2 ? 1 : 0];
                    frame.sequence = static_cast<uint8_t>(next++);
                }
                append(frame);
            }
        }
        queueIncoming(encoded);
        return written;
    }

private:
    mutable std::mutex _requestMutex;
    std::vector<SonyFrame> _requests;
    std::mutex _replyMutex;
    std::deque<std::vector<SonyFrame>> _replies;
    std::mutex _sequenceMutex;
    unsigned _nextSequence[2]{0, 0};
};

std::vector<PeripheralDevice> fullDevices() {
    return {
        device(kPhone, 1, "Pixel 9", 0x240414),
        device(kLaptop, 2, "Laptop", 0x010104),
        device(kTablet, 0, "Tablet", 0xFFFFFF),
    };
}

// List payload for the type 0x02 list (MAC, slot, 3-byte CoD, name).
std::vector<uint8_t> listPayload(uint8_t command, const std::vector<PeripheralDevice>& devices,
                                 uint8_t playbackRightSlot) {
    std::vector<uint8_t> payload{command, 0x02, static_cast<uint8_t>(devices.size())};
    for (const auto& d : devices) {
        payload.insert(payload.end(), d.address.begin(), d.address.end());
        payload.push_back(d.slot);
        payload.push_back(static_cast<uint8_t>((d.classOfDevice >> 16) & 0xff));
        payload.push_back(static_cast<uint8_t>((d.classOfDevice >> 8) & 0xff));
        payload.push_back(static_cast<uint8_t>(d.classOfDevice & 0xff));
        payload.push_back(static_cast<uint8_t>(d.name.size()));
        payload.insert(payload.end(), d.name.begin(), d.name.end());
    }
    payload.push_back(playbackRightSlot);
    return payload;
}

SonyFrame listReply(const std::vector<PeripheralDevice>& devices, uint8_t playbackRightSlot) {
    return t2(listPayload(0x37, devices, playbackRightSlot));
}

// 3D 02 <action> <rawResult> <MAC17>; rawResult = (action << 4) | outcome.
SonyFrame actionReply(PeripheralAction action, uint8_t rawResult, const std::string& address) {
    std::vector<uint8_t> payload{0x3D, 0x02, static_cast<uint8_t>(action), rawResult};
    payload.insert(payload.end(), address.begin(), address.end());
    return t2(std::move(payload));
}

// 3D 01 <SourceSwitchResult> <MAC17>.
SonyFrame sourceSwitchReply(uint8_t result, const std::string& address) {
    std::vector<uint8_t> payload{0x3D, 0x01, result};
    payload.insert(payload.end(), address.begin(), address.end());
    return t2(std::move(payload));
}

std::vector<uint8_t> withAddress(std::vector<uint8_t> prefix, const std::string& address) {
    prefix.insert(prefix.end(), address.begin(), address.end());
    return prefix;
}

// Scripts the full connect() exchange for a "WH-1000XM5" profile:
// V2 handshake, Table 2 support functions, the four Table 1 refreshes and the
// connect-time peripheral list GET.
void queueConnectReplies(ScriptedTransport& transport, const std::vector<PeripheralDevice>& devices,
                         uint8_t playbackRightSlot, bool table2 = true,
                         std::vector<uint8_t> supportFunctions = {
                             0x30, 0x00, 0x31, 0x00, 0x32, 0x00, 0x33, 0x00, 0x34, 0x00}) {
    const uint8_t enable = table2 ? 0x00 : 0x01;
    transport.queueReply({t1({0x01, 0x00, 0x03, 0x00, 0x20, 0x02, enable, enable})});
    if (table2) {
        std::vector<uint8_t> support{0x07, 0x00, static_cast<uint8_t>(supportFunctions.size() / 2)};
        support.insert(support.end(), supportFunctions.begin(), supportFunctions.end());
        transport.queueReply({t2(std::move(support))});
    }
    transport.queueReply({t1({0x23, 0x00, 0x55, 0x00})});
    transport.queueReply({t1({0x67, 0x17, 0x01, 0x01, 0x00, 0x00, 0x00})});
    transport.queueReply({t1({0x57, 0x00, 0x00, 0x06, 0x0a, 0x0a, 0x0a, 0x0a, 0x0a, 0x0a})});
    transport.queueReply({t1({0xe7, 0x01, 0x00})});
    const auto has = [&supportFunctions](uint8_t function) {
        return std::find(supportFunctions.begin(), supportFunctions.end(), function) !=
               supportFunctions.end();
    };
    if (table2 && (has(0x30) || has(0x32) || has(0x33))) {
        transport.queueReply({listReply(devices, playbackRightSlot)});
    }
}

template <class Predicate>
bool waitFor(Predicate&& predicate, std::chrono::milliseconds timeout = std::chrono::milliseconds(3000)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return predicate();
}

JsonProtocol::Json callMethod(const std::string& method, JsonProtocol::Json params, IDeviceService& service) {
    return JsonProtocol::execute(JsonProtocol::Json{
        {"version", 1}, {"id", 1}, {"method", method}, {"params", std::move(params)}}, service);
}

} // namespace

TEST_CASE("SonyDevice fetches the peripheral list when the headset advertises Table 2",
          "[core][peripheral][device]") {
    auto transport = std::make_shared<ScriptedTransport>();
    queueConnectReplies(*transport, fullDevices(), 1);
    SonyDevice dev(transport, SonyProtocolVersion::V1);
    dev.connect(DeviceAddress("11:22:33:44:55:66"), kHeadphones);

    REQUIRE(dev.isConnected());
    CHECK(dev.capabilities().table2);
    CHECK(dev.capabilities().peripheralManagement);
    CHECK(dev.capabilities().sourceSwitch);

    const auto snap = dev.snapshot();
    REQUIRE(snap->peripheralListLoaded);
    CHECK(snap->playbackRightSlot == 1);
    REQUIRE(snap->peripherals.size() == 3);
    CHECK(snap->peripherals[0].address == kPhone);
    CHECK(snap->peripherals[0].name == "Pixel 9");
    CHECK(snap->peripherals[0].slot == 1);
    CHECK(snap->peripherals[0].classOfDevice == 0x240414u);
    CHECK(snap->peripherals[0].hasClassOfDevice);
    CHECK(snap->peripherals[1].slot == 2);
    CHECK(snap->peripherals[1].classOfDevice == 0x010104u);
    CHECK(snap->peripherals[1].hasClassOfDevice);
    CHECK(snap->peripherals[2].address == kTablet);
    CHECK(snap->peripherals[2].slot == 0);
    CHECK(snap->peripherals[2].classOfDevice == 0xFFFFFFu);
    CHECK_FALSE(snap->peripherals[2].hasClassOfDevice);
    REQUIRE(snap->features.count("peripherals") == 1);
    CHECK(snap->features.at("peripherals").availability == "valid");
    CHECK(snap->features.at("peripherals").error.empty());
    CHECK(snap->features.at("peripherals").lastSuccessMs > 0);

    // Connect performs the support-function exchange and exactly one list GET
    // on Table 2; it must not send any action frame.
    const auto t2Requests = transport->payloads(DataType::DataMdrNo2);
    REQUIRE(t2Requests.size() == 2);
    CHECK(t2Requests[0] == std::vector<uint8_t>{0x06, 0x00});
    CHECK(t2Requests[1] == std::vector<uint8_t>{0x36, 0x02});
    dev.disconnect();
}

TEST_CASE("Table 2 list notifications update state and dispatch peripheral events",
          "[core][peripheral][device]") {
    auto transport = std::make_shared<ScriptedTransport>();
    queueConnectReplies(*transport, fullDevices(), 1);
    SonyDevice dev(transport, SonyProtocolVersion::V1);
    dev.connect(DeviceAddress("11:22:33:44:55:66"), kHeadphones);

    std::atomic<int> listEvents{0};
    std::atomic<int> stateEvents{0};
    std::atomic<int> batteryEvents{0};
    std::mutex handlerMutex;
    size_t lastCount = 0;
    uint8_t lastPlayback = 0;
    dev.events().onPeripheralListChanged([&](const PeripheralListChanged& evt) {
        std::lock_guard lock(handlerMutex);
        lastCount = evt.list.devices.size();
        lastPlayback = evt.list.playbackRightSlot;
        listEvents.fetch_add(1);
    });
    dev.events().onStateChanged([&](const DeviceStateChanged&) { stateEvents.fetch_add(1); });
    dev.events().onBatteryChanged([&](const BatteryChanged&) { batteryEvents.fetch_add(1); });

    const auto updated = std::vector<PeripheralDevice>{
        device(kPhone, 0, "Pixel 9", 0x240414),
        device(kLaptop, 1, "Laptop", 0x010104),
        device(kTablet, 2, "Tablet", 0xFFFFFF),
    };
    transport->pushNotification(listPayload(0x39, updated, 2));

    REQUIRE(waitFor([&] { return listEvents.load() == 1 && stateEvents.load() == 1; }));
    const auto snap = dev.snapshot();
    REQUIRE(snap->peripherals.size() == 3);
    CHECK(snap->peripherals[0].slot == 0);
    CHECK(snap->peripherals[1].slot == 1);
    CHECK(snap->peripherals[2].slot == 2);
    CHECK(snap->playbackRightSlot == 2);
    CHECK(snap->peripheralListLoaded);
    CHECK(snap->features.at("peripherals").availability == "valid");
    CHECK(batteryEvents.load() == 0);
    {
        std::lock_guard lock(handlerMutex);
        CHECK(lastCount == 3);
        CHECK(lastPlayback == 2);
    }
    // A device push is never answered with a Table 2 request.
    CHECK(transport->payloads(DataType::DataMdrNo2).size() == 2);
    dev.disconnect();
}

TEST_CASE("SonyDevice peripheral actions refresh state and notify listeners",
          "[core][peripheral][device]") {
    auto transport = std::make_shared<ScriptedTransport>();
    queueConnectReplies(*transport, fullDevices(), 1);
    SonyDevice dev(transport, SonyProtocolVersion::V1);
    dev.connect(DeviceAddress("11:22:33:44:55:66"), kHeadphones);
    REQUIRE(dev.capabilities().peripheralManagement);
    transport->clearRequests();

    std::atomic<int> listEvents{0};
    std::atomic<int> stateEvents{0};
    dev.events().onPeripheralListChanged([&](const PeripheralListChanged&) { listEvents.fetch_add(1); });
    dev.events().onStateChanged([&](const DeviceStateChanged&) { stateEvents.fetch_add(1); });

    SECTION("connectPeripheral") {
        auto connected = fullDevices();
        connected[2].slot = 2;
        transport->queueReply({actionReply(PeripheralAction::Connect, 0x10, kTablet)});
        transport->queueReply({listReply(connected, 1)});
        dev.connectPeripheral("aa:bb:cc:dd:ee:03");
        CHECK(dev.snapshot()->peripherals[2].slot == 2);
        CHECK(dev.snapshot()->features.at("peripherals").availability == "valid");
        const auto requests = transport->payloads(DataType::DataMdrNo2);
        REQUIRE(requests.size() == 2);
        CHECK(requests[0] == withAddress({0x3C, 0x02, 0x01}, kTablet));
        CHECK(requests[1] == std::vector<uint8_t>{0x36, 0x02});
        REQUIRE(waitFor([&] { return listEvents.load() == 1 && stateEvents.load() == 1; }));
    }
    SECTION("disconnectPeripheral") {
        auto disconnected = fullDevices();
        disconnected[1].slot = 0;
        transport->queueReply({actionReply(PeripheralAction::Disconnect, 0x00, kLaptop)});
        transport->queueReply({listReply(disconnected, 1)});
        dev.disconnectPeripheral("AA:BB:CC:DD:EE:02");
        CHECK(dev.snapshot()->peripherals[1].slot == 0);
        const auto requests = transport->payloads(DataType::DataMdrNo2);
        REQUIRE(requests.size() == 2);
        CHECK(requests[0] == withAddress({0x3C, 0x02, 0x00}, kLaptop));
        CHECK(requests[1] == std::vector<uint8_t>{0x36, 0x02});
        REQUIRE(waitFor([&] { return listEvents.load() == 1 && stateEvents.load() == 1; }));
    }
    SECTION("switchPeripheralPlayback") {
        transport->queueReply({sourceSwitchReply(0x00, kLaptop)});
        transport->queueReply({listReply(fullDevices(), 2)});
        dev.switchPeripheralPlayback("aa:bb:cc:dd:ee:02");
        CHECK(dev.snapshot()->playbackRightSlot == 2);
        const auto requests = transport->payloads(DataType::DataMdrNo2);
        REQUIRE(requests.size() == 2);
        CHECK(requests[0] == withAddress({0x3C, 0x01}, kLaptop));
        CHECK(requests[1] == std::vector<uint8_t>{0x36, 0x02});
        REQUIRE(waitFor([&] { return listEvents.load() == 1 && stateEvents.load() == 1; }));
    }
    SECTION("refreshPeripheralDevices") {
        auto renamed = fullDevices();
        renamed[2].name = "Tablet 2";
        transport->queueReply({listReply(renamed, 1)});
        dev.refreshPeripheralDevices();
        CHECK(dev.snapshot()->peripherals[2].name == "Tablet 2");
        const auto requests = transport->payloads(DataType::DataMdrNo2);
        REQUIRE(requests.size() == 1);
        CHECK(requests[0] == std::vector<uint8_t>{0x36, 0x02});
        REQUIRE(waitFor([&] { return listEvents.load() == 1 && stateEvents.load() == 1; }));
    }
    dev.disconnect();
}

TEST_CASE("SonyDevice without Table 2 rejects peripheral actions without sending Table 2 frames",
          "[core][peripheral][device]") {
    auto transport = std::make_shared<ScriptedTransport>();
    queueConnectReplies(*transport, {}, 0, false);
    SonyDevice dev(transport, SonyProtocolVersion::V1);
    dev.connect(DeviceAddress("11:22:33:44:55:66"), kHeadphones);
    REQUIRE(dev.isConnected());

    CHECK_FALSE(dev.capabilities().table2);
    CHECK_FALSE(dev.capabilities().peripheralManagement);
    CHECK_FALSE(dev.capabilities().sourceSwitch);
    const auto snap = dev.snapshot();
    CHECK_FALSE(snap->peripheralListLoaded);
    CHECK(snap->peripherals.empty());
    CHECK(snap->features.at("peripherals").availability == "unsupported");

    const auto expectUnsupported = [&](auto&& call) {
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
    expectUnsupported([&] { dev.connectPeripheral(kPhone); });
    expectUnsupported([&] { dev.disconnectPeripheral(kPhone); });
    expectUnsupported([&] { dev.switchPeripheralPlayback(kPhone); });
    expectUnsupported([&] { dev.switchToPeripheral(kTablet); });

    dev.refreshPeripheralDevices(); // non-throwing refresh keeps the feature unsupported
    CHECK(dev.snapshot()->features.at("peripherals").availability == "unsupported");
    CHECK(transport->payloads(DataType::DataMdrNo2).empty());
    dev.disconnect();
}

TEST_CASE("A peripheral list timeout keeps the connection alive and records the feature error",
          "[core][peripheral][device]") {
    auto transport = std::make_shared<ScriptedTransport>();
    const auto devices = fullDevices();
    transport->queueReply({t1({0x01, 0x00, 0x03, 0x00, 0x20, 0x02, 0x00, 0x00})});
    transport->queueReply({t2({0x07, 0x00, 0x05, 0x30, 0x00, 0x31, 0x00, 0x32, 0x00, 0x33, 0x00, 0x34, 0x00})});
    transport->queueReply({t1({0x23, 0x00, 0x55, 0x00})});
    transport->queueReply({t1({0x67, 0x17, 0x01, 0x01, 0x00, 0x00, 0x00})});
    transport->queueReply({t1({0x57, 0x00, 0x00, 0x06, 0x0a, 0x0a, 0x0a, 0x0a, 0x0a, 0x0a})});
    transport->queueReply({t1({0xe7, 0x01, 0x00})});
    // No reply is queued for the connect-time peripheral list GET.

    SonyDevice dev(transport, SonyProtocolVersion::V1);
    std::atomic<int> connectionEvents{0};
    dev.events().onConnectionChanged([&](const ConnectionChanged&) { connectionEvents.fetch_add(1); });
    dev.connect(DeviceAddress("11:22:33:44:55:66"), kHeadphones);

    CHECK(dev.isConnected());
    CHECK(connectionEvents.load() == 1);
    auto snap = dev.snapshot();
    CHECK_FALSE(snap->peripheralListLoaded);
    CHECK(snap->peripherals.empty());
    {
        const auto& failed = snap->features.at("peripherals");
        CHECK(failed.availability == "unknown");
        CHECK(failed.lastSuccessMs == 0);
        CHECK(failed.error.find("Timeout") != std::string::npos);
    }

    // A later successful refresh clears the error and loads the list.
    transport->queueReply({listReply(devices, 1)});
    dev.refreshPeripheralDevices();
    snap = dev.snapshot();
    REQUIRE(snap->peripheralListLoaded);
    CHECK(snap->peripherals.size() == 3);
    CHECK(snap->features.at("peripherals").availability == "valid");
    CHECK(snap->features.at("peripherals").error.empty());
    CHECK(snap->features.at("peripherals").lastSuccessMs > 0);

    // A timeout after a successful load keeps the last list but marks it stale.
    dev.refreshPeripheralDevices();
    snap = dev.snapshot();
    CHECK(snap->peripheralListLoaded);
    CHECK(snap->peripherals.size() == 3);
    CHECK(snap->features.at("peripherals").availability == "stale");
    CHECK(snap->features.at("peripherals").error.find("Timeout") != std::string::npos);
    dev.disconnect();
}

TEST_CASE("JSON snapshot exposes Table 2 capabilities and peripheral devices",
          "[core][peripheral][json]") {
    auto transport = std::make_shared<ScriptedTransport>();
    queueConnectReplies(*transport, fullDevices(), 1);
    DeviceService service(transport, nullptr);
    service.connect(DeviceAddress("11:22:33:44:55:66"), kHeadphones);
    REQUIRE(service.isConnected());

    auto response = callMethod("snapshot", JsonProtocol::Json::object(), service);
    REQUIRE(response["ok"].get<bool>());
    const auto& data = response["data"];
    CHECK(data["capabilities"]["table2"].get<bool>());
    CHECK(data["capabilities"]["peripheralManagement"].get<bool>());
    CHECK(data["capabilities"]["sourceSwitch"].get<bool>());
    CHECK(data["localAdapterAddress"].is_string());
    CHECK(data["playbackRightSlot"].get<int>() == 1);
    CHECK(data["peripheralListLoaded"].get<bool>());
    const auto& rows = data["peripheralDevices"];
    REQUIRE(rows.is_array());
    REQUIRE(rows.size() == 3);
    CHECK(rows[0]["address"] == kPhone);
    CHECK(rows[0]["name"] == "Pixel 9");
    CHECK(rows[0]["slot"].get<int>() == 1);
    CHECK(rows[0]["connected"].get<bool>());
    CHECK(rows[0]["playing"].get<bool>());
    CHECK(rows[0]["classOfDevice"].get<uint32_t>() == 0x240414u);
    CHECK(rows[0]["hasClassOfDevice"].get<bool>());
    CHECK(rows[1]["slot"].get<int>() == 2);
    CHECK(rows[1]["connected"].get<bool>());
    CHECK_FALSE(rows[1]["playing"].get<bool>());
    CHECK(rows[2]["address"] == kTablet);
    CHECK(rows[2]["slot"].get<int>() == 0);
    CHECK_FALSE(rows[2]["connected"].get<bool>());
    CHECK_FALSE(rows[2]["playing"].get<bool>());
    CHECK(rows[2]["classOfDevice"].get<uint32_t>() == 0xFFFFFFu);
    CHECK_FALSE(rows[2]["hasClassOfDevice"].get<bool>());
    CHECK(data["features"]["peripherals"]["availability"] == "valid");
    CHECK(data["features"]["peripherals"]["error"] == "");
    service.disconnect();
}

TEST_CASE("JSON peripheral methods reject disconnected, unsupported and malformed requests",
          "[core][peripheral][json]") {
    auto transport = std::make_shared<ScriptedTransport>();
    DeviceService service(transport, nullptr);

    SECTION("disconnected") {
        auto response = callMethod("peripheralConnect", {{"address", kPhone}}, service);
        CHECK_FALSE(response["ok"].get<bool>());
        CHECK(response["error"]["code"] == "Disconnected");
        CHECK(response["error"]["message"] == "Headphones are disconnected; wait for reconnection");
        CHECK(transport->payloads(DataType::DataMdr).empty());
        CHECK(transport->payloads(DataType::DataMdrNo2).empty());
    }
    SECTION("Table 2 not advertised") {
        queueConnectReplies(*transport, {}, 0, false);
        service.connect(DeviceAddress("11:22:33:44:55:66"), kHeadphones);
        REQUIRE(service.isConnected());
        transport->clearRequests();
        const std::vector<std::pair<std::string, JsonProtocol::Json>> calls{
            {"peripheralRefresh", JsonProtocol::Json::object()},
            {"peripheralConnect", JsonProtocol::Json{{"address", kPhone}}},
            {"peripheralDisconnect", JsonProtocol::Json{{"address", kPhone}}},
            {"peripheralSwitchPlayback", JsonProtocol::Json{{"address", kPhone}}},
            {"peripheralSwitch", JsonProtocol::Json{{"address", kPhone}}},
        };
        for (const auto& [method, params] : calls) {
            auto response = callMethod(method, params, service);
            CHECK_FALSE(response["ok"].get<bool>());
            CHECK(response["error"]["code"] == "Unsupported");
            CHECK(response["error"]["message"] == "Feature not supported by this device");
        }
        CHECK(transport->payloads(DataType::DataMdrNo2).empty());
    }
    SECTION("malformed addresses and parameters") {
        queueConnectReplies(*transport, fullDevices(), 1);
        service.connect(DeviceAddress("11:22:33:44:55:66"), kHeadphones);
        REQUIRE(service.isConnected());
        transport->clearRequests();
        const auto expectInvalid = [&](const std::string& method, JsonProtocol::Json params) {
            auto response = callMethod(method, params, service);
            CHECK_FALSE(response["ok"].get<bool>());
            CHECK(response["error"]["code"] == "InvalidRequest");
        };
        expectInvalid("peripheralConnect", {{"address", "AA:BB:CC:DD:EE"}});
        expectInvalid("peripheralConnect", {{"address", "AA:BB:CC:DD:EE:0G"}});
        expectInvalid("peripheralConnect", {{"address", "AA-BB-CC-DD-EE-01"}});
        expectInvalid("peripheralDisconnect", JsonProtocol::Json::object());
        expectInvalid("peripheralSwitchPlayback", {{"address", "nope"}});
        expectInvalid("peripheralSwitch", {{"address", kTablet}, {"replace", "not-an-address"}});
        expectInvalid("peripheralSwitch", {{"address", kTablet}, {"replace", 12}});
        CHECK(transport->payloads(DataType::DataMdrNo2).empty());
    }
}

TEST_CASE("JSON peripheral actions update the snapshot and send Table 2 frames",
          "[core][peripheral][json]") {
    auto transport = std::make_shared<ScriptedTransport>();
    queueConnectReplies(*transport, fullDevices(), 1);
    DeviceService service(transport, nullptr);
    service.connect(DeviceAddress("11:22:33:44:55:66"), kHeadphones);
    REQUIRE(service.isConnected());
    transport->clearRequests();

    SECTION("peripheralDisconnect normalizes a lower-case address") {
        auto devices = fullDevices();
        devices[1].slot = 0;
        transport->queueReply({actionReply(PeripheralAction::Disconnect, 0x00, kLaptop)});
        transport->queueReply({listReply(devices, 1)});
        auto response = callMethod("peripheralDisconnect", {{"address", "aa:bb:cc:dd:ee:02"}}, service);
        REQUIRE(response["ok"].get<bool>());
        const auto& rows = response["data"]["peripheralDevices"];
        REQUIRE(rows.size() == 3);
        CHECK(rows[1]["slot"].get<int>() == 0);
        CHECK_FALSE(rows[1]["connected"].get<bool>());
        CHECK_FALSE(rows[1]["playing"].get<bool>());
        CHECK(response["data"]["peripheralListLoaded"].get<bool>());
        const auto requests = transport->payloads(DataType::DataMdrNo2);
        REQUIRE(requests.size() == 2);
        CHECK(requests[0] == withAddress({0x3C, 0x02, 0x00}, kLaptop));
        CHECK(requests[1] == std::vector<uint8_t>{0x36, 0x02});
    }
    SECTION("peripheralConnect") {
        transport->queueReply({actionReply(PeripheralAction::Connect, 0x10, kLaptop)});
        transport->queueReply({listReply(fullDevices(), 1)});
        auto response = callMethod("peripheralConnect", {{"address", "aa:bb:cc:dd:ee:02"}}, service);
        REQUIRE(response["ok"].get<bool>());
        CHECK(response["data"]["peripheralDevices"][1]["slot"].get<int>() == 2);
        CHECK(response["data"]["peripheralDevices"][1]["connected"].get<bool>());
        const auto requests = transport->payloads(DataType::DataMdrNo2);
        REQUIRE(requests.size() == 2);
        CHECK(requests[0] == withAddress({0x3C, 0x02, 0x01}, kLaptop));
        CHECK(requests[1] == std::vector<uint8_t>{0x36, 0x02});
    }
    SECTION("peripheralSwitchPlayback") {
        transport->queueReply({sourceSwitchReply(0x00, kLaptop)});
        transport->queueReply({listReply(fullDevices(), 2)});
        auto response = callMethod("peripheralSwitchPlayback", {{"address", "aa:bb:cc:dd:ee:02"}}, service);
        REQUIRE(response["ok"].get<bool>());
        CHECK(response["data"]["playbackRightSlot"].get<int>() == 2);
        CHECK_FALSE(response["data"]["peripheralDevices"][0]["playing"].get<bool>());
        CHECK(response["data"]["peripheralDevices"][1]["playing"].get<bool>());
        const auto requests = transport->payloads(DataType::DataMdrNo2);
        REQUIRE(requests.size() == 2);
        CHECK(requests[0] == withAddress({0x3C, 0x01}, kLaptop));
        CHECK(requests[1] == std::vector<uint8_t>{0x36, 0x02});
    }
    SECTION("peripheralRefresh") {
        auto renamed = fullDevices();
        renamed[2].name = "Tablet 2";
        transport->queueReply({listReply(renamed, 1)});
        auto response = callMethod("peripheralRefresh", JsonProtocol::Json::object(), service);
        REQUIRE(response["ok"].get<bool>());
        CHECK(response["data"]["peripheralDevices"][2]["name"] == "Tablet 2");
        const auto requests = transport->payloads(DataType::DataMdrNo2);
        REQUIRE(requests.size() == 1);
        CHECK(requests[0] == std::vector<uint8_t>{0x36, 0x02});
    }
    SECTION("peripheralSwitch to a connected device that is not playing") {
        transport->queueReply({listReply(fullDevices(), 1)});
        transport->queueReply({sourceSwitchReply(0x00, kLaptop)});
        transport->queueReply({listReply(fullDevices(), 2)});
        auto response = callMethod("peripheralSwitch", {{"address", kLaptop}}, service);
        REQUIRE(response["ok"].get<bool>());
        CHECK(response["data"]["playbackRightSlot"].get<int>() == 2);
        const auto requests = transport->payloads(DataType::DataMdrNo2);
        REQUIRE(requests.size() == 3);
        CHECK(requests[0] == std::vector<uint8_t>{0x36, 0x02});
        CHECK(requests[1] == withAddress({0x3C, 0x01}, kLaptop));
        CHECK(requests[2] == std::vector<uint8_t>{0x36, 0x02});
    }
    SECTION("peripheralSwitch to the current playback owner sends no action frame") {
        transport->queueReply({listReply(fullDevices(), 1)});
        auto response = callMethod("peripheralSwitch", {{"address", kPhone}}, service);
        REQUIRE(response["ok"].get<bool>());
        CHECK(response["data"]["playbackRightSlot"].get<int>() == 1);
        const auto requests = transport->payloads(DataType::DataMdrNo2);
        REQUIRE(requests.size() == 1);
        CHECK(requests[0] == std::vector<uint8_t>{0x36, 0x02});
    }
}

TEST_CASE("peripheralSwitch swaps a full pair with disconnect, connect and source switch",
          "[core][peripheral][json]") {
    auto transport = std::make_shared<ScriptedTransport>();
    queueConnectReplies(*transport, fullDevices(), 1);
    DeviceService service(transport, nullptr);
    service.connect(DeviceAddress("11:22:33:44:55:66"), kHeadphones);
    REQUIRE(service.isConnected());
    transport->clearRequests();

    auto afterDisconnect = fullDevices();
    afterDisconnect[1].slot = 0;
    auto afterConnect = afterDisconnect;
    afterConnect[2].slot = 2;

    transport->queueReply({listReply(fullDevices(), 1)});                               // initial GET
    transport->queueReply({actionReply(PeripheralAction::Disconnect, 0x00, kLaptop)});  // 3C 02 00 laptop
    transport->queueReply({listReply(afterDisconnect, 1)});                             // poll GET
    transport->queueReply({actionReply(PeripheralAction::Connect, 0x10, kTablet)});     // 3C 02 01 tablet
    transport->queueReply({listReply(afterConnect, 1)});                                // post-connect GET
    transport->queueReply({sourceSwitchReply(0x00, kTablet)});                          // 3C 01 tablet
    transport->queueReply({listReply(afterConnect, 2)});                                // read-back GET

    auto response = callMethod("peripheralSwitch", {{"address", kTablet}, {"replace", kLaptop}}, service);
    REQUIRE(response["ok"].get<bool>());
    const auto& data = response["data"];
    CHECK(data["playbackRightSlot"].get<int>() == 2);
    CHECK(data["peripheralDevices"][0]["slot"].get<int>() == 1);
    CHECK_FALSE(data["peripheralDevices"][0]["playing"].get<bool>());
    CHECK(data["peripheralDevices"][1]["slot"].get<int>() == 0);
    CHECK_FALSE(data["peripheralDevices"][1]["connected"].get<bool>());
    CHECK(data["peripheralDevices"][2]["slot"].get<int>() == 2);
    CHECK(data["peripheralDevices"][2]["playing"].get<bool>());
    CHECK(data["peripheralDevices"][2]["connected"].get<bool>());
    CHECK(data["features"]["peripherals"]["availability"] == "valid");

    const auto requests = transport->payloads(DataType::DataMdrNo2);
    REQUIRE(requests.size() == 7);
    CHECK(requests[0] == std::vector<uint8_t>{0x36, 0x02});
    CHECK(requests[1] == withAddress({0x3C, 0x02, 0x00}, kLaptop));
    CHECK(requests[2] == std::vector<uint8_t>{0x36, 0x02});
    CHECK(requests[3] == withAddress({0x3C, 0x02, 0x01}, kTablet));
    CHECK(requests[4] == std::vector<uint8_t>{0x36, 0x02});
    CHECK(requests[5] == withAddress({0x3C, 0x01}, kTablet));
    CHECK(requests[6] == std::vector<uint8_t>{0x36, 0x02});
}

TEST_CASE("switchToPeripheral waits for a freed multipoint slot before connecting",
          "[core][peripheral][device]") {
    auto transport = std::make_shared<ScriptedTransport>();
    queueConnectReplies(*transport, fullDevices(), 1);
    SonyDevice dev(transport, SonyProtocolVersion::V1);
    dev.connect(DeviceAddress("11:22:33:44:55:66"), kHeadphones);
    REQUIRE(dev.capabilities().peripheralManagement);
    transport->clearRequests();

    auto afterDisconnect = fullDevices();
    afterDisconnect[1].slot = 0;
    auto afterConnect = afterDisconnect;
    afterConnect[2].slot = 2;

    // Initial list, the DISCONNECT result, and a first read-back that still
    // shows both slots occupied. A fast CONNECT used to run from this state,
    // leaving the firmware to evict a device of its own choosing (possibly
    // this PC, which also drops the control link). DISCONNECT answers
    // "in progress"; completion arrives in the list, not another 0x3D.
    transport->queueReply({listReply(fullDevices(), 1)});
    transport->queueReply({actionReply(PeripheralAction::Disconnect, 0x02, kLaptop)});
    transport->queueReply({listReply(fullDevices(), 1)});

    SECTION("a headset list push wakes the wait") {
        transport->queueReply({actionReply(PeripheralAction::Connect, 0x12, kTablet)});
        transport->queueReply({listReply(afterConnect, 1)});
        transport->queueReply({sourceSwitchReply(0x00, kTablet)});
        transport->queueReply({listReply(afterConnect, 2)});

        std::exception_ptr failure;
        std::thread worker([&] {
            try {
                dev.switchToPeripheral(kTablet, kLaptop);
            } catch (...) {
                failure = std::current_exception();
            }
        });
        CHECK(waitFor([&] {
            return transport->payloads(DataType::DataMdrNo2).size() >= 3;
        }));
        // Let the first read-back reply (still showing the old device) reach
        // the list state, then verify CONNECT is held back until the push.
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        CHECK(transport->payloads(DataType::DataMdrNo2).size() == 3);
        transport->pushNotification(listPayload(0x39, afterDisconnect, 1));
        worker.join();
        if (failure) std::rethrow_exception(failure);

        const auto requests = transport->payloads(DataType::DataMdrNo2);
        REQUIRE(requests.size() == 7);
        CHECK(requests[0] == std::vector<uint8_t>{0x36, 0x02});
        CHECK(requests[1] == withAddress({0x3C, 0x02, 0x00}, kLaptop));
        CHECK(requests[2] == std::vector<uint8_t>{0x36, 0x02});
        CHECK(requests[3] == withAddress({0x3C, 0x02, 0x01}, kTablet));
        CHECK(requests[4] == std::vector<uint8_t>{0x36, 0x02});
        CHECK(requests[5] == withAddress({0x3C, 0x01}, kTablet));
        CHECK(requests[6] == std::vector<uint8_t>{0x36, 0x02});
        CHECK(dev.snapshot()->playbackRightSlot == 2);
        CHECK(dev.snapshot()->peripherals[1].slot == 0);
        CHECK(dev.snapshot()->peripherals[2].slot == 2);
    }

    SECTION("a periodic list GET catches a missed push") {
        transport->queueReply({listReply(afterDisconnect, 1)});
        transport->queueReply({actionReply(PeripheralAction::Connect, 0x12, kTablet)});
        transport->queueReply({listReply(afterConnect, 1)});
        transport->queueReply({sourceSwitchReply(0x00, kTablet)});
        transport->queueReply({listReply(afterConnect, 2)});

        dev.switchToPeripheral(kTablet, kLaptop);

        const auto requests = transport->payloads(DataType::DataMdrNo2);
        REQUIRE(requests.size() == 8);
        CHECK(requests[0] == std::vector<uint8_t>{0x36, 0x02});
        CHECK(requests[1] == withAddress({0x3C, 0x02, 0x00}, kLaptop));
        CHECK(requests[2] == std::vector<uint8_t>{0x36, 0x02});
        CHECK(requests[3] == std::vector<uint8_t>{0x36, 0x02});
        CHECK(requests[4] == withAddress({0x3C, 0x02, 0x01}, kTablet));
        CHECK(requests[5] == std::vector<uint8_t>{0x36, 0x02});
        CHECK(requests[6] == withAddress({0x3C, 0x01}, kTablet));
        CHECK(requests[7] == std::vector<uint8_t>{0x36, 0x02});
        CHECK(dev.snapshot()->playbackRightSlot == 2);
        CHECK(dev.snapshot()->peripherals[1].slot == 0);
        CHECK(dev.snapshot()->peripherals[2].slot == 2);
    }
    dev.disconnect();
}

TEST_CASE("switchToPeripheral auto-picks the only connected device that is not playing",
          "[core][peripheral][device]") {
    auto transport = std::make_shared<ScriptedTransport>();
    queueConnectReplies(*transport, fullDevices(), 1);
    SonyDevice dev(transport, SonyProtocolVersion::V1);
    dev.connect(DeviceAddress("11:22:33:44:55:66"), kHeadphones);
    REQUIRE(dev.capabilities().peripheralManagement);
    transport->clearRequests();

    auto afterDisconnect = fullDevices();
    afterDisconnect[1].slot = 0;
    auto afterConnect = afterDisconnect;
    afterConnect[2].slot = 2;

    transport->queueReply({listReply(fullDevices(), 1)});
    transport->queueReply({actionReply(PeripheralAction::Disconnect, 0x00, kLaptop)});
    transport->queueReply({listReply(afterDisconnect, 1)});
    transport->queueReply({actionReply(PeripheralAction::Connect, 0x10, kTablet)});
    transport->queueReply({listReply(afterConnect, 1)});
    transport->queueReply({sourceSwitchReply(0x00, kTablet)});
    transport->queueReply({listReply(afterConnect, 2)});

    dev.switchToPeripheral(kTablet); // empty replace: kPhone is the playback owner, kLaptop is the only candidate
    const auto requests = transport->payloads(DataType::DataMdrNo2);
    REQUIRE(requests.size() == 7);
    CHECK(requests[0] == std::vector<uint8_t>{0x36, 0x02});
    CHECK(requests[1] == withAddress({0x3C, 0x02, 0x00}, kLaptop));
    CHECK(requests[2] == std::vector<uint8_t>{0x36, 0x02});
    CHECK(requests[3] == withAddress({0x3C, 0x02, 0x01}, kTablet));
    CHECK(requests[4] == std::vector<uint8_t>{0x36, 0x02});
    CHECK(requests[5] == withAddress({0x3C, 0x01}, kTablet));
    CHECK(requests[6] == std::vector<uint8_t>{0x36, 0x02});
    CHECK(dev.snapshot()->playbackRightSlot == 2);
    CHECK(dev.snapshot()->peripherals[2].slot == 2);
    CHECK(dev.snapshot()->features.at("peripherals").availability == "valid");
    dev.disconnect();
}

TEST_CASE("switchToPeripheral reports an ambiguous auto-pick without touching the headset",
          "[core][peripheral][device]") {
    auto transport = std::make_shared<ScriptedTransport>();
    // playbackRightSlot 0: both connected devices are candidates for eviction.
    queueConnectReplies(*transport, fullDevices(), 0);
    SonyDevice dev(transport, SonyProtocolVersion::V1);
    dev.connect(DeviceAddress("11:22:33:44:55:66"), kHeadphones);
    REQUIRE(dev.capabilities().peripheralManagement);
    transport->clearRequests();

    transport->queueReply({listReply(fullDevices(), 0)});
    std::string message;
    try {
        dev.switchToPeripheral(kTablet);
    } catch (const std::invalid_argument& ex) {
        message = ex.what();
    }
    CHECK(message == "Both slots are in use; choose which device to disconnect");

    // Only the initial list fetch was sent; no DISCONNECT/CONNECT frame left
    // the application with an undecided victim.
    const auto requests = transport->payloads(DataType::DataMdrNo2);
    REQUIRE(requests.size() == 1);
    CHECK(requests[0] == std::vector<uint8_t>{0x36, 0x02});
    CHECK(dev.snapshot()->playbackRightSlot == 0);
    dev.disconnect();
}

TEST_CASE("switchToPeripheral rejects unknown targets and invalid replacements",
          "[core][peripheral][device]") {
    const auto makeHarness = [](std::vector<PeripheralDevice> devices) {
        struct Harness {
            std::shared_ptr<ScriptedTransport> transport;
            std::unique_ptr<SonyDevice> dev;
        };
        auto transport = std::make_shared<ScriptedTransport>();
        queueConnectReplies(*transport, devices, 1);
        auto dev = std::make_unique<SonyDevice>(transport, SonyProtocolVersion::V1);
        dev->connect(DeviceAddress("11:22:33:44:55:66"), kHeadphones);
        REQUIRE(dev->capabilities().peripheralManagement);
        transport->clearRequests();
        return Harness{std::move(transport), std::move(dev)};
    };
    const auto expectRejected = [](SonyDevice& dev, ScriptedTransport& transport,
                                   const std::string& target, const std::string& replace,
                                   const std::string& expectedMessage) {
        transport.queueReply({listReply(fullDevices(), 1)});
        std::string message;
        try {
            dev.switchToPeripheral(target, replace);
        } catch (const std::invalid_argument& ex) {
            message = ex.what();
        }
        CHECK(message == expectedMessage);
        // Only the initial list fetch was sent; no DISCONNECT/CONNECT frame
        // left the application with an undecided victim.
        const auto requests = transport.payloads(DataType::DataMdrNo2);
        REQUIRE(requests.size() == 1);
        CHECK(requests[0] == std::vector<uint8_t>{0x36, 0x02});
    };

    SECTION("target not in the paired-device list") {
        auto harness = makeHarness(fullDevices());
        expectRejected(*harness.dev, *harness.transport, "AA:BB:CC:DD:EE:99", {},
                        "Device is not in the headphone's paired-device list");
        harness.dev->disconnect();
    }
    SECTION("replacement is the target itself") {
        auto harness = makeHarness(fullDevices());
        expectRejected(*harness.dev, *harness.transport, kTablet, kTablet,
                        "Both slots are in use; choose a connected device other than the target to disconnect");
        harness.dev->disconnect();
    }
    SECTION("replacement is not connected") {
        auto devices = fullDevices();
        devices.push_back(device("AA:BB:CC:DD:EE:04", 0, "Watch", 0xFFFFFF));
        auto harness = makeHarness(devices);
        expectRejected(*harness.dev, *harness.transport, kTablet, "AA:BB:CC:DD:EE:04",
                        "Both slots are in use; choose a connected device other than the target to disconnect");
        harness.dev->disconnect();
    }
}

TEST_CASE("switchToPeripheral retries a transient source-switch failure once",
          "[core][peripheral][device]") {
    auto transport = std::make_shared<ScriptedTransport>();
    auto initial = fullDevices();
    initial[1].slot = 0; // only the phone is connected; the laptop has a free slot
    queueConnectReplies(*transport, initial, 1);
    SonyDevice dev(transport, SonyProtocolVersion::V1);
    dev.connect(DeviceAddress("11:22:33:44:55:66"), kHeadphones);
    REQUIRE(dev.capabilities().sourceSwitch);
    transport->clearRequests();

    auto connected = initial;
    connected[1].slot = 2;

    transport->queueReply({listReply(initial, 1)});                                // initial GET
    transport->queueReply({actionReply(PeripheralAction::Connect, 0x10, kLaptop)});
    transport->queueReply({listReply(connected, 1)});                              // connected, still not playing
    transport->queueReply({sourceSwitchReply(0x03, kLaptop)});                     // A2DP not connected
    transport->queueReply({sourceSwitchReply(0x00, kLaptop)});                     // retry succeeds
    transport->queueReply({listReply(connected, 2)});                              // read-back

    dev.switchToPeripheral(kLaptop);
    const auto requests = transport->payloads(DataType::DataMdrNo2);
    REQUIRE(requests.size() == 6);
    CHECK(requests[0] == std::vector<uint8_t>{0x36, 0x02});
    CHECK(requests[1] == withAddress({0x3C, 0x02, 0x01}, kLaptop));
    CHECK(requests[2] == std::vector<uint8_t>{0x36, 0x02});
    CHECK(requests[3] == withAddress({0x3C, 0x01}, kLaptop));
    CHECK(requests[4] == withAddress({0x3C, 0x01}, kLaptop));
    CHECK(requests[5] == std::vector<uint8_t>{0x36, 0x02});
    CHECK(dev.snapshot()->playbackRightSlot == 2);
    CHECK(dev.snapshot()->peripherals[1].slot == 2);
    CHECK(dev.snapshot()->features.at("peripherals").availability == "valid");
    dev.disconnect();
}

TEST_CASE("switchToPeripheral surfaces the second source-switch failure",
          "[core][peripheral][device]") {
    auto transport = std::make_shared<ScriptedTransport>();
    auto initial = fullDevices();
    initial[1].slot = 0;
    queueConnectReplies(*transport, initial, 1);
    SonyDevice dev(transport, SonyProtocolVersion::V1);
    dev.connect(DeviceAddress("11:22:33:44:55:66"), kHeadphones);
    REQUIRE(dev.capabilities().sourceSwitch);
    transport->clearRequests();

    auto connected = initial;
    connected[1].slot = 2;

    transport->queueReply({listReply(initial, 1)});
    transport->queueReply({actionReply(PeripheralAction::Connect, 0x10, kLaptop)});
    transport->queueReply({listReply(connected, 1)});
    transport->queueReply({sourceSwitchReply(0x03, kLaptop)});
    transport->queueReply({sourceSwitchReply(0x03, kLaptop)});

    bool threw = false;
    SonyErrorCode code = SonyErrorCode::Timeout;
    std::string message;
    try {
        dev.switchToPeripheral(kLaptop);
    } catch (const SonyException& ex) {
        threw = true;
        code = ex.code();
        message = ex.what();
    }
    CHECK(threw);
    CHECK(code == SonyErrorCode::InvalidResponse);
    CHECK(message == "The target device is not connected for audio playback");

    const auto requests = transport->payloads(DataType::DataMdrNo2);
    REQUIRE(requests.size() == 5);
    CHECK(requests[3] == withAddress({0x3C, 0x01}, kLaptop));
    CHECK(requests[4] == withAddress({0x3C, 0x01}, kLaptop));
    CHECK(dev.snapshot()->playbackRightSlot == 1);
    CHECK(dev.snapshot()->peripherals[1].slot == 2);
    dev.disconnect();
}

TEST_CASE("switchToPeripheral skips the audio switch when source switching is not advertised",
          "[core][peripheral][device]") {
    auto transport = std::make_shared<ScriptedTransport>();
    // No 0x31 (source switch) function: device management is still advertised.
    queueConnectReplies(*transport, fullDevices(), 1, true, {0x30, 0x00, 0x32, 0x00, 0x34, 0x00});
    SonyDevice dev(transport, SonyProtocolVersion::V1);
    dev.connect(DeviceAddress("11:22:33:44:55:66"), kHeadphones);
    REQUIRE(dev.capabilities().table2);
    CHECK(dev.capabilities().peripheralManagement);
    CHECK_FALSE(dev.capabilities().sourceSwitch);
    REQUIRE(dev.snapshot()->peripheralListLoaded);
    transport->clearRequests();

    // A connected, non-playing target cannot be made the playback owner.
    transport->queueReply({listReply(fullDevices(), 1)});
    bool threw = false;
    SonyErrorCode code = SonyErrorCode::Timeout;
    try {
        dev.switchToPeripheral(kLaptop);
    } catch (const SonyException& ex) {
        threw = true;
        code = ex.code();
    }
    CHECK(threw);
    CHECK(code == SonyErrorCode::Unsupported);
    {
        const auto blocked = transport->payloads(DataType::DataMdrNo2);
        REQUIRE(blocked.size() == 1); // only the initial list read; no 3C 01 was sent
        CHECK(blocked[0] == std::vector<uint8_t>{0x36, 0x02});
    }
    transport->clearRequests();

    // Bringing a paired device into a freed slot still works; the playback
    // switch leg is simply skipped.
    auto afterDisconnect = fullDevices();
    afterDisconnect[1].slot = 0;
    auto afterConnect = afterDisconnect;
    afterConnect[2].slot = 2;
    transport->queueReply({listReply(fullDevices(), 1)});
    transport->queueReply({actionReply(PeripheralAction::Disconnect, 0x00, kLaptop)});
    transport->queueReply({listReply(afterDisconnect, 1)});
    transport->queueReply({actionReply(PeripheralAction::Connect, 0x10, kTablet)});
    transport->queueReply({listReply(afterConnect, 1)});
    dev.switchToPeripheral(kTablet, kLaptop);
    const auto requests = transport->payloads(DataType::DataMdrNo2);
    REQUIRE(requests.size() == 5);
    CHECK(requests[0] == std::vector<uint8_t>{0x36, 0x02});
    CHECK(requests[1] == withAddress({0x3C, 0x02, 0x00}, kLaptop));
    CHECK(requests[2] == std::vector<uint8_t>{0x36, 0x02});
    CHECK(requests[3] == withAddress({0x3C, 0x02, 0x01}, kTablet));
    CHECK(requests[4] == std::vector<uint8_t>{0x36, 0x02});
    CHECK(dev.snapshot()->playbackRightSlot == 1);
    CHECK(dev.snapshot()->peripherals[2].slot == 2);
    CHECK(dev.snapshot()->features.at("peripherals").availability == "valid");
    dev.disconnect();
}

TEST_CASE("connectPeripheral fails fast when a late 0x3D Error arrives after InProgress",
          "[core][peripheral][device]") {
    auto transport = std::make_shared<ScriptedTransport>();
    auto initial = fullDevices();
    initial[2].slot = 0;
    queueConnectReplies(*transport, initial, 1);
    SonyDevice dev(transport, SonyProtocolVersion::V1);
    dev.connect(DeviceAddress("11:22:33:44:55:66"), kHeadphones);
    REQUIRE(dev.capabilities().peripheralManagement);
    transport->clearRequests();

    transport->queueReply({actionReply(PeripheralAction::Connect, 0x12, kTablet)});
    transport->queueReply({listReply(initial, 1)});

    const auto start = std::chrono::steady_clock::now();
    std::exception_ptr failure;
    std::thread worker([&] {
        try {
            dev.connectPeripheral(kTablet);
        } catch (...) {
            failure = std::current_exception();
        }
    });

    REQUIRE(waitFor([&] { return transport->payloads(DataType::DataMdrNo2).size() >= 2; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    transport->pushNotification(actionReply(PeripheralAction::Connect, 0x11, kTablet).payload);
    worker.join();

    const auto elapsed = std::chrono::steady_clock::now() - start;
    CHECK(elapsed < std::chrono::seconds(2));
    REQUIRE(failure != nullptr);
    bool caughtInvalid = false;
    try {
        std::rethrow_exception(failure);
    } catch (const SonyException& ex) {
        caughtInvalid = (ex.code() == SonyErrorCode::InvalidResponse);
        CHECK(std::string(ex.what()).find("error") != std::string::npos);
    }
    CHECK(caughtInvalid);
    dev.disconnect();
}

TEST_CASE("switchPeripheralPlayback does not retry terminal refusals like FailedCalling",
          "[core][peripheral][device]") {
    auto transport = std::make_shared<ScriptedTransport>();
    queueConnectReplies(*transport, fullDevices(), 1);
    SonyDevice dev(transport, SonyProtocolVersion::V1);
    dev.connect(DeviceAddress("11:22:33:44:55:66"), kHeadphones);
    REQUIRE(dev.capabilities().sourceSwitch);
    transport->clearRequests();

    // 0x02 = FailedCalling; should fail immediately without sending a second 3C 01.
    transport->queueReply({sourceSwitchReply(0x02, kLaptop)});
    CHECK_THROWS_AS(dev.switchPeripheralPlayback(kLaptop), SonyException);

    const auto requests = transport->payloads(DataType::DataMdrNo2);
    REQUIRE(requests.size() == 1);
    CHECK(requests[0] == withAddress({0x3C, 0x01}, kLaptop));
    dev.disconnect();
}

TEST_CASE("disconnectPeripheral does not treat an unloaded empty list as confirmation",
          "[core][peripheral][device]") {
    auto transport = std::make_shared<ScriptedTransport>();
    // Connect with Table 2 advertised, but initial list GET times out so
    // peripheralListLoaded remains false.
    transport->queueReply({t1({0x01, 0x00, 0x03, 0x00, 0x20, 0x02, 0x00, 0x00})});
    transport->queueReply({t2({0x07, 0x00, 0x02, 0x31, 0x00, 0x32, 0x00})});
    transport->queueReply({t1({0x23, 0x00, 0x55, 0x00})});
    transport->queueReply({t1({0x67, 0x17, 0x01, 0x01, 0x00, 0x00, 0x00})});
    transport->queueReply({t1({0x57, 0x00, 0x00, 0x06, 0x0a, 0x0a, 0x0a, 0x0a, 0x0a, 0x0a})});
    transport->queueReply({t1({0xe7, 0x01, 0x00})});

    SonyDevice dev(transport, SonyProtocolVersion::V1);
    dev.connect(DeviceAddress("11:22:33:44:55:66"), kHeadphones);
    REQUIRE_FALSE(dev.snapshot()->peripheralListLoaded);
    transport->clearRequests();

    // Disconnect returns InProgress, best-effort list GET has no reply queued,
    // then headset pushes a real 0x39 list confirming kLaptop is in slot 0.
    auto afterDisconnect = fullDevices();
    afterDisconnect[1].slot = 0;
    transport->queueReply({actionReply(PeripheralAction::Disconnect, 0x02, kLaptop)});

    std::exception_ptr failure;
    std::atomic<bool> done{false};
    std::thread worker([&] {
        try {
            dev.disconnectPeripheral(kLaptop);
        } catch (...) {
            failure = std::current_exception();
        }
        done.store(true);
    });

    REQUIRE(waitFor([&] { return transport->payloads(DataType::DataMdrNo2).size() >= 2; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    // Must NOT have returned prematurely from the unloaded empty list.
    CHECK_FALSE(done.load());

    // Now push a loaded list showing kLaptop disconnected.
    transport->pushNotification(listPayload(0x39, afterDisconnect, 1));
    worker.join();
    if (failure) std::rethrow_exception(failure);
    CHECK(dev.snapshot()->peripheralListLoaded);
    CHECK(dev.snapshot()->peripherals[1].slot == 0);
    dev.disconnect();
}
