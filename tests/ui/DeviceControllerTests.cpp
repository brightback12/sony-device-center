#include <QtTest>
#include "DeviceCenterController.h"
#include "DeviceBackend.h"
#include "sony/core/DeviceService.h"
#include "sony/protocol/FrameCodec.h"
#include "sony/transport/FakeTransport.h"
#include "../support/ReplyTransport.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <string>
#include <vector>
using namespace sony;
using namespace sony::devicecenter;
class SlowService : public core::IDeviceService {
public:
    std::atomic<int> ticks{0};
    void tick() override { ++ticks; std::this_thread::sleep_for(std::chrono::milliseconds(200)); }
    std::vector<core::DiscoveredDevice> discoverDevices() override { return {}; }
    void connect(const transport::DeviceAddress&, std::string_view) override {}
    void disconnect() noexcept override {}
    bool isConnected() const noexcept override { return false; }
    core::SonyDevice* activeDevice() noexcept override { return nullptr; }
    protocol::DeviceStateSnapshot snapshot() const override { return std::make_shared<const protocol::DeviceState>(); }
};
class CancellableService : public SlowService {
public:
    std::atomic<bool> entered{false};
    std::mutex mutex;
    std::condition_variable changed;
    bool cancelled{false};
    void tick() override {
        std::unique_lock lock(mutex);
        entered = true;
        changed.wait_for(lock, std::chrono::seconds(2), [this] { return cancelled; });
    }
    void cancelPending() noexcept override {
        std::lock_guard lock(mutex);
        cancelled = true;
        changed.notify_all();
    }
};
// Emulates a V2 headset that advertises Table 2 device management (with
// class-of-device) and source switching, then reports a remembered-device list.
class PeripheralReplyTransport : public sony::transport::FakeTransport {
public:
    std::atomic<int> listRequests{0};
    size_t send(std::span<const std::byte> data) override {
        std::vector<uint8_t> bytes;
        for (auto b : data) bytes.push_back(static_cast<uint8_t>(b));
        sony::protocol::SonyFrame frame{};
        try { frame = sony::protocol::FrameCodec::decode(bytes); }
        catch (...) { return FakeTransport::send(data); }
        using sony::protocol::DataType;
        if (frame.type != DataType::DataMdr && frame.type != DataType::DataMdrNo2)
            return FakeTransport::send(data);
        const size_t written = FakeTransport::send(data);
        queueIncoming(sony::protocol::FrameCodec::encode(sony::protocol::SonyFrame{
            .type = DataType::Ack,
            .sequence = static_cast<uint8_t>(1 - (frame.sequence & 1)),
            .payload = {}
        }));
        const auto& p = frame.payload;
        if (p.empty()) return written;
        if (frame.type == DataType::DataMdr) {
            std::vector<uint8_t> reply;
            if (p[0] == 0x00) reply = {0x01, 0x00, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00};
            else if (p[0] == 0x22 && p.size() > 1 && p[1] == 0x09) reply = {0x23, 0x09, 81, 0, 79, 0};
            else if (p[0] == 0x22 && p.size() > 1) reply = {0x23, p[1], 85, 0};
            else if (p[0] == 0x66 && p.size() > 1 && p[1] == 0x15) reply = {0x67, 0x15, 1, 1, 0, 2, 0, 1};
            else if (p[0] == 0x66 && p.size() > 1) reply = {0x67, p[1], 1, 1, 0, 0, 0};
            else if (p[0] == 0x56) reply = {0x57, 0, 0, 6, 10, 11, 12, 13, 14, 15};
            else if (p[0] == 0xe6) reply = {0xe7, 1, 0};
            if (!reply.empty()) queueData(DataType::DataMdr, reply);
        } else if (p[0] == 0x06) {
            // CONNECT_RET_SUPPORT_FUNCTION: Classic BT pairing, pairing with COD, source switch.
            queueData(DataType::DataMdrNo2, {0x07, 0x00, 3, 0x30, 0x01, 0x32, 0x02, 0x31, 0x03});
        } else if (p[0] == 0x36) {
            ++listRequests;
            const uint8_t type = p.size() > 1 ? p[1] : 0x02;
            std::vector<uint8_t> reply{0x37, type, 3};
            appendDevice(reply, type, "AA:BB:CC:DD:EE:FF", 2, 0x240404, "Phone");
            appendDevice(reply, type, "11:22:33:44:55:66", 1, 0xFFFFFF, "Tablet");
            appendDevice(reply, type, "22:33:44:55:66:77", 0, 0x240404, "");
            reply.push_back(rightSlot.load());
            queueData(DataType::DataMdrNo2, reply);
        } else if (p[0] == 0x3C && p.size() == 19 && p[1] == 0x01) {
            // Source switch: 3C 01 <MAC17> -> 3D 01 <result> <MAC17>.
            const std::string address(reinterpret_cast<const char*>(p.data() + 2), 17);
            if (address == "11:22:33:44:55:66") rightSlot.store(1);
            else if (address == "AA:BB:CC:DD:EE:FF") rightSlot.store(2);
            std::vector<uint8_t> reply{0x3D, 0x01, 0x00};
            reply.insert(reply.end(), address.begin(), address.end());
            queueData(DataType::DataMdrNo2, reply);
        }
        return written;
    }
    std::atomic<uint8_t> rightSlot{2};
private:
    static void appendDevice(std::vector<uint8_t>& out, uint8_t type, const std::string& address,
                             uint8_t slot, uint32_t cod, const std::string& name) {
        out.insert(out.end(), address.begin(), address.end());
        out.push_back(slot);
        if (type == 0x02) {
            out.push_back(static_cast<uint8_t>((cod >> 16) & 0xFF));
            out.push_back(static_cast<uint8_t>((cod >> 8) & 0xFF));
            out.push_back(static_cast<uint8_t>(cod & 0xFF));
        }
        out.push_back(static_cast<uint8_t>(name.size()));
        out.insert(out.end(), name.begin(), name.end());
    }
    void queueData(sony::protocol::DataType type, const std::vector<uint8_t>& payload) {
        queueIncoming(sony::protocol::FrameCodec::encode(sony::protocol::SonyFrame{
            .type = type, .sequence = _sequence++, .payload = payload
        }));
    }
    uint8_t _sequence{0};
};
class DeviceControllerTests : public QObject {
    Q_OBJECT
private slots:
    void twsBatteryReadingsAreExposedAndCleared() {
        auto transport = std::make_shared<ReplyTransport>();
        auto service = std::make_shared<core::DeviceService>(transport);
        service->connect(transport::DeviceAddress("11:22:33:44:55:66"), "WF-1000XM4");
        DeviceCenterController controller(nullptr, service);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(), 2000);
        QCOMPARE(controller.batteryLeft(), 81);
        QCOMPARE(controller.batteryRight(), 79);
        QCOMPARE(controller.batteryCase(), 85);
        controller.disconnectDevice();
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(), 2000);
        QCOMPARE(controller.batteryLeft(), -1);
        QCOMPARE(controller.batteryRight(), -1);
        QCOMPARE(controller.batteryCase(), -1);
    }
    void destructionCancelsPendingBackendWork() {
        auto service = std::make_shared<CancellableService>();
        auto controller = std::make_unique<DeviceCenterController>(nullptr, service);
        QTRY_VERIFY_WITH_TIMEOUT(service->entered.load(), 1500);
        QElapsedTimer elapsed; elapsed.start();
        controller.reset();
        QVERIFY(elapsed.elapsed() < 500);
    }
    void startupCompletesBeforeBluetoothMaintenance() {
        auto service = std::make_shared<SlowService>();
        DeviceBackend backend(service);
        QSignalSpy completed(&backend, &DeviceBackend::completed);
        backend.start();
        QCOMPARE(completed.count(), 1);
        QCOMPARE(service->ticks.load(), 0);
        backend.shutdown();
    }
    void startupDoesNotBlockGui() {
        auto service = std::make_shared<SlowService>();
        QElapsedTimer elapsed; elapsed.start();
        DeviceCenterController controller(nullptr, service);
        QVERIFY(elapsed.elapsed() < 100);
        QVERIFY(controller.busy());
        bool guiTick = false;
        QTimer::singleShot(10, [&] { guiTick = true; });
        QTRY_VERIFY_WITH_TIMEOUT(guiTick, 100);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(), 2000);
        QCOMPARE(controller.batteryLevel(), -1);
        QCOMPARE(controller.noiseControlMode(), QString("unknown"));
        QCOMPARE(controller.codec(), QString("Unknown"));
    }
    void equalizerCapabilities_data() {
        QTest::addColumn<QString>("model");
        QTest::addColumn<bool>("tenBand");
        QTest::newRow("WH-1000XM6") << QString("WH-1000XM6") << true;
        QTest::newRow("WH-1000XM5") << QString("WH-1000XM5") << false;
    }
    void equalizerCapabilities() {
        QFETCH(QString, model);
        QFETCH(bool, tenBand);
        auto transport = std::make_shared<ReplyTransport>();
        auto service = std::make_shared<core::DeviceService>(transport);
        service->connect(transport::DeviceAddress("11:22:33:44:55:66"), model.toStdString());
        DeviceCenterController controller(nullptr, service);
        QSignalSpy capabilitiesChanged(&controller, &DeviceCenterController::capabilitiesChanged);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(), 2000);
        QVERIFY(!capabilitiesChanged.isEmpty());
        QVERIFY(controller.hasEqualizer());
        QCOMPARE(controller.tenBandEqualizer(), tenBand);
        QCOMPARE(controller.property("tenBandEqualizer"), QVariant(tenBand));
        QCOMPARE(controller.hasClearBass(), !tenBand);
    }
    void peripheralSnapshotFieldsAndPlaybackFlags() {
        auto transport = std::make_shared<PeripheralReplyTransport>();
        auto service = std::make_shared<core::DeviceService>(transport);
        service->connect(transport::DeviceAddress("11:22:33:44:55:66"), "WH-ULT900N");
        DeviceCenterController controller(nullptr, service);
        QSignalSpy capabilitiesChanged(&controller, &DeviceCenterController::capabilitiesChanged);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(), 3000);
        QVERIFY2(controller.lastError().isEmpty(), qPrintable(controller.lastError()));
        QVERIFY(controller.isConnected());
        QVERIFY(controller.hasPeripheralManagement());
        QVERIFY(controller.hasSourceSwitch());
        QCOMPARE(controller.property("hasPeripheralManagement").toBool(), true);
        QCOMPARE(controller.property("hasSourceSwitch").toBool(), true);
        QVERIFY(!capabilitiesChanged.isEmpty());
        QVERIFY(controller.peripheralListLoaded());
        QCOMPARE(controller.playbackRightSlot(), 2);
        QCOMPARE(controller.property("peripheralListLoaded").toBool(), true);
        QCOMPARE(controller.property("playbackRightSlot").toInt(), 2);
        const auto devices = controller.peripheralDevices();
        QCOMPARE(devices.size(), 3);
        QCOMPARE(controller.property("peripheralDevices").toList().size(), 3);

        const auto phone = devices[0].toMap();
        QCOMPARE(phone.value("address").toString(), QString("AA:BB:CC:DD:EE:FF"));
        QCOMPARE(phone.value("name").toString(), QString("Phone"));
        QCOMPARE(phone.value("slot").toInt(), 2);
        QVERIFY(phone.value("connected").toBool());
        QVERIFY(phone.value("playing").toBool());
        QCOMPARE(phone.value("classOfDevice").toUInt(), 0x240404u);
        QVERIFY(phone.value("hasClassOfDevice").toBool());

        const auto tablet = devices[1].toMap();
        QCOMPARE(tablet.value("address").toString(), QString("11:22:33:44:55:66"));
        QCOMPARE(tablet.value("slot").toInt(), 1);
        QVERIFY(tablet.value("connected").toBool());
        QVERIFY(!tablet.value("playing").toBool());
        QVERIFY(!tablet.value("hasClassOfDevice").toBool());

        const auto saved = devices[2].toMap();
        QCOMPARE(saved.value("name").toString(), QString(""));
        QCOMPARE(saved.value("slot").toInt(), 0);
        QVERIFY(!saved.value("connected").toBool());
        QVERIFY(!saved.value("playing").toBool());
        QVERIFY(saved.value("hasClassOfDevice").toBool());

        // Non-Windows CI reports no local adapter; Windows may report one.
        const auto adapter = controller.localAdapterAddress();
        QVERIFY2(adapter.isEmpty() || adapter.size() == 17, qPrintable(adapter));
        QCOMPARE(controller.property("localAdapterAddress").toString(), adapter);

        // Source switching updates the right slot and the playing flags.
        controller.switchPeripheralPlayback("11:22:33:44:55:66");
        QVERIFY(controller.busy());
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(), 3000);
        QVERIFY2(controller.lastError().isEmpty(), qPrintable(controller.lastError()));
        QCOMPARE(controller.playbackRightSlot(), 1);
        QVERIFY(!controller.peripheralDevices()[0].toMap().value("playing").toBool());
        QVERIFY(controller.peripheralDevices()[1].toMap().value("playing").toBool());

        // Explicit refresh re-reads the list and keeps it.
        const int requests = transport->listRequests.load();
        controller.refreshPeripheralDevices();
        QVERIFY(controller.busy());
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(), 3000);
        QVERIFY2(controller.lastError().isEmpty(), qPrintable(controller.lastError()));
        QVERIFY(transport->listRequests.load() > requests);
        QCOMPARE(controller.peripheralDevices().size(), 3);
    }
    void peripheralActionsFailWhenDeviceLacksTable2() {
        auto transport = std::make_shared<ReplyTransport>();
        auto service = std::make_shared<core::DeviceService>(transport);
        service->connect(transport::DeviceAddress("11:22:33:44:55:66"), "WH-1000XM5");
        DeviceCenterController controller(nullptr, service);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(), 2000);
        QVERIFY(controller.isConnected());
        QVERIFY(!controller.hasPeripheralManagement());
        QVERIFY(!controller.hasSourceSwitch());
        QCOMPARE(controller.property("hasPeripheralManagement").toBool(), false);
        QVERIFY(controller.peripheralDevices().isEmpty());
        QVERIFY(!controller.peripheralListLoaded());
        const QString address = "AA:BB:CC:DD:EE:FF";
        controller.refreshPeripheralDevices();
        QVERIFY(controller.busy());
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(), 3000);
        QVERIFY(!controller.lastError().isEmpty());
        controller.peripheralConnect(address);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(), 3000);
        QVERIFY(!controller.lastError().isEmpty());
        controller.peripheralDisconnect(address);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(), 3000);
        QVERIFY(!controller.lastError().isEmpty());
        controller.switchPeripheralPlayback(address);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(), 3000);
        QVERIFY(!controller.lastError().isEmpty());
        controller.switchToPeripheral(address);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(), 3000);
        QVERIFY(!controller.lastError().isEmpty());
        controller.switchToPeripheral(address, "11:22:33:44:55:66");
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(), 3000);
        QVERIFY(!controller.lastError().isEmpty());
        QVERIFY(controller.peripheralDevices().isEmpty());
        QVERIFY(!controller.hasPeripheralManagement());
        QVERIFY(!controller.hasSourceSwitch());
    }
    void peripheralActionsFailWhenDisconnected() {
        auto service = std::make_shared<SlowService>();
        DeviceCenterController controller(nullptr, service);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(), 2000);
        QVERIFY(!controller.hasPeripheralManagement());
        QVERIFY(!controller.hasSourceSwitch());
        QVERIFY(controller.peripheralDevices().isEmpty());
        QVERIFY(!controller.peripheralListLoaded());
        QCOMPARE(controller.playbackRightSlot(), 0);
        const QString address = "AA:BB:CC:DD:EE:FF";
        controller.refreshPeripheralDevices();
        QVERIFY(controller.busy());
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(), 3000);
        QVERIFY(!controller.lastError().isEmpty());
        controller.peripheralConnect(address);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(), 3000);
        QVERIFY(!controller.lastError().isEmpty());
        controller.peripheralDisconnect(address);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(), 3000);
        QVERIFY(!controller.lastError().isEmpty());
        controller.switchPeripheralPlayback(address);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(), 3000);
        QVERIFY(!controller.lastError().isEmpty());
        controller.switchToPeripheral(address);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(), 3000);
        QVERIFY(!controller.lastError().isEmpty());
        controller.switchToPeripheral(address, "11:22:33:44:55:66");
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(), 3000);
        QVERIFY(!controller.lastError().isEmpty());
        QVERIFY(controller.peripheralDevices().isEmpty());
        QVERIFY(!controller.peripheralListLoaded());
        QCOMPARE(controller.playbackRightSlot(), 0);
    }
    void failedActionPreservesConfirmedValue() {
        auto transport = std::make_shared<ReplyTransport>();
        auto service = std::make_shared<core::DeviceService>(transport);
        service->connect(transport::DeviceAddress("11:22:33:44:55:66"),"WH-1000XM5");
        DeviceCenterController controller(nullptr, service);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(),2000);
        QCOMPARE(controller.noiseControlMode(),QString("cancelling"));
        transport->simulateTimeoutOnSend();
        controller.setNoiseControlOff();
        QVERIFY(controller.busy());
        QCOMPARE(controller.noiseControlMode(),QString("cancelling"));
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(),3000);
        QVERIFY(!controller.lastError().isEmpty());
        QCOMPARE(controller.noiseControlMode(),QString("cancelling"));
    }
    void notificationsUpdateStateAndBands() {
        auto transport = std::make_shared<ReplyTransport>();
        auto service = std::make_shared<core::DeviceService>(transport);
        service->connect(transport::DeviceAddress("11:22:33:44:55:66"),"WH-1000XM5");
        DeviceCenterController controller(nullptr, service);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(),2000);
        QCOMPARE(controller.equalizerBands().size(),5);
        QCOMPARE(controller.equalizerBands()[4].toInt(),5);
        transport->notify({0x69,0x17,1,1,1,0,12});
        QTRY_COMPARE_WITH_TIMEOUT(controller.noiseControlMode(),QString("ambient"),1000);
        QCOMPARE(controller.ambientLevel(),12);
    }
    void ambientWithUnknownLevelUsesFallback() {
        auto transport = std::make_shared<ReplyTransport>();
        auto service = std::make_shared<core::DeviceService>(transport);
        service->connect(transport::DeviceAddress("11:22:33:44:55:66"),"WH-1000XM6");
        DeviceCenterController controller(nullptr, service);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(),2000);
        QCOMPARE(controller.ambientLevel(),0);
        auto lastAmbientLevel = [&transport]() -> int {
            int level = -1;
            for (const auto& bytes : transport->sentFrames()) {
                const auto p = protocol::FrameCodec::decode(bytes).payload;
                if (p.size() == 7 && p[0] == 0x68 && p[1] == 0x17) level = p[6];
            }
            return level;
        };
        controller.setAmbient(controller.ambientLevel(), false);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(),2000);
        QVERIFY2(controller.lastError().isEmpty(), qPrintable(controller.lastError()));
        QCOMPARE(lastAmbientLevel(),10);
        controller.setAmbient(15, false);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(),2000);
        controller.setAmbient(0, true);
        QTRY_VERIFY_WITH_TIMEOUT(!controller.busy(),2000);
        QVERIFY2(controller.lastError().isEmpty(), qPrintable(controller.lastError()));
        QCOMPARE(lastAmbientLevel(),15);
    }
    void destructionDrainsWorkerAndCallbacks() {
        auto service = std::make_shared<SlowService>();
        auto controller = std::make_unique<DeviceCenterController>(nullptr,service);
        QTest::qWait(20);
        controller.reset();
        QCoreApplication::processEvents();
    }
};
QTEST_GUILESS_MAIN(DeviceControllerTests)
#include "DeviceControllerTests.moc"
