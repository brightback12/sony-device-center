#include "sony/core/DeviceService.h"
#include "sony/core/IpcServer.h"
#include "sony/protocol/FrameCodec.h"
#include "sony/transport/FakeTransport.h"
#include "sony/transport/PlatformTransport.h"
#include "sony/transport/Logger.h"


#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>
#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#endif

using namespace sony;
using namespace sony::core;
using namespace sony::protocol;
using namespace sony::transport;

namespace {

std::atomic<bool> g_shutdown{false};

void signalHandler(int sig) {
    if (sig == SIGINT || sig == SIGTERM) {
        g_shutdown.store(true);
    }
}

class SimulatedDaemonTransport : public FakeTransport {
public:
    size_t send(std::span<const std::byte> data) override {
        size_t res = FakeTransport::send(data);
        if (data.empty()) {
            return res;
        }
        std::vector<uint8_t> bytes(data.size());
        std::transform(data.begin(), data.end(), bytes.begin(), [](std::byte b) {
            return static_cast<uint8_t>(b);
        });
        SonyFrame frame;
        try {
            frame = FrameCodec::decode(bytes);
        } catch (...) {
            return res;
        }
        if (frame.type != DataType::DataMdr && frame.type != DataType::DataMdrNo2) {
            return res; // host ACKs for device frames are not requests
        }
        queueIncoming(FrameCodec::encode(SonyFrame{
            .type = DataType::Ack,
            .sequence = static_cast<uint8_t>(1 - (frame.sequence & 1)),
            .payload = {}
        }));
        if (frame.type == DataType::DataMdrNo2) {
            _handleTable2(frame.payload);
        } else {
            _handleTable1(frame.payload);
        }
        return res;
    }

private:
    struct SimDevice {
        std::string address;
        std::string name;
        uint8_t slot;
        uint32_t classOfDevice;
    };

    static std::string upper(std::string text) {
        for (char& c : text) {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        return text;
    }

    // Reply sequences alternate per data type; the session drops a data frame
    // whose sequence repeats the previous frame of the same type.
    void _reply(DataType type, std::vector<uint8_t> payload) {
        auto& seq = type == DataType::DataMdrNo2 ? _nextTable2Seq : _nextTable1Seq;
        queueIncoming(FrameCodec::encode(SonyFrame{
            .type = type,
            .sequence = static_cast<uint8_t>((seq++) & 1),
            .payload = std::move(payload)
        }));
    }

    void _handleTable1(const std::vector<uint8_t>& payload) {
        if (payload.empty()) {
            return;
        }
        const uint8_t op = payload[0];
        if (op == 0x00) { // Init: protocol info, Table 1 and Table 2 enabled
            _reply(DataType::DataMdr, {0x01, 0x00, 0x03, 0x00, 0x20, 0x02, 0x00, 0x00});
        } else if (op == 0x22) { // Battery query
            _reply(DataType::DataMdr, {0x23, 0x00, 87, 0x00}); // 87%
        } else if (op == 0x66) { // NC query
            _reply(DataType::DataMdr, {0x67, 0x17, 0x01, 0x01, 0x00, 0x00, 0x00}); // ANC
        } else if (op == 0x56) { // EQ query
            _reply(DataType::DataMdr, {0x57, 0x00, 0x16, 0x06, 0x0e, 0x0a, 0x0a, 0x0a, 0x0a, 0x0a}); // Bass Boost
        } else if (op == 0xe6) { // DSEE query
            _reply(DataType::DataMdr, {0xe7, 0x01, 0x01}); // DSEE on
        }
    }

    void _handleTable2(const std::vector<uint8_t>& payload) {
        if (payload.empty()) {
            return;
        }
        const uint8_t op = payload[0];
        if (op == 0x06) { // Support functions: classic pairing, source switch, with CoD, LE, handover
            _reply(DataType::DataMdrNo2, {0x07, 0x00, 0x05, 0x30, 0x00, 0x31, 0x00, 0x32, 0x00, 0x33, 0x00, 0x34, 0x00});
        } else if (op == 0x36 && payload.size() >= 2) { // Peripheral list
            const uint8_t type = payload[1];
            std::vector<uint8_t> list{0x37, type, static_cast<uint8_t>(_devices.size())};
            for (const auto& d : _devices) {
                list.insert(list.end(), d.address.begin(), d.address.end());
                list.push_back(d.slot);
                if (type == 0x02) {
                    list.push_back(static_cast<uint8_t>((d.classOfDevice >> 16) & 0xff));
                    list.push_back(static_cast<uint8_t>((d.classOfDevice >> 8) & 0xff));
                    list.push_back(static_cast<uint8_t>(d.classOfDevice & 0xff));
                }
                list.push_back(static_cast<uint8_t>(d.name.size()));
                list.insert(list.end(), d.name.begin(), d.name.end());
            }
            list.push_back(_playbackRightSlot);
            _reply(DataType::DataMdrNo2, std::move(list));
        } else if (op == 0x3c && payload.size() >= 19) {
            if (payload[1] == 0x02 && payload.size() >= 20) {
                const uint8_t action = payload[2];
                const std::string mac(payload.begin() + 3, payload.begin() + 20);
                if (auto* device = _find(upper(mac))) {
                    if (action == 0x00) { // disconnect
                        if (_playbackRightSlot == device->slot) {
                            _playbackRightSlot = 0;
                        }
                        device->slot = 0;
                    } else if (action == 0x01 && device->slot == 0) { // connect
                        const bool slot1Used = _slotUsed(1);
                        const bool slot2Used = _slotUsed(2);
                        if (slot1Used && slot2Used) {
                            // A full pair lets the headset choose; the simulator
                            // drops slot 2's occupant deterministically.
                            for (auto& other : _devices) {
                                if (&other != device && other.slot == 2) {
                                    if (_playbackRightSlot == 2) {
                                        _playbackRightSlot = 0;
                                    }
                                    other.slot = 0;
                                }
                            }
                        }
                        device->slot = slot1Used ? 2 : 1;
                    }
                }
                const uint8_t rawResult = static_cast<uint8_t>((action & 0x0f) << 4); // success outcome
                std::vector<uint8_t> reply{0x3D, 0x02, action, rawResult};
                reply.insert(reply.end(), mac.begin(), mac.end());
                _reply(DataType::DataMdrNo2, std::move(reply));
            } else if (payload[1] == 0x01 && payload.size() >= 19) {
                const std::string mac(payload.begin() + 2, payload.begin() + 19);
                uint8_t result = 0x03; // not connected for audio playback
                if (const auto* device = _find(upper(mac)); device && device->slot != 0) {
                    _playbackRightSlot = device->slot;
                    result = 0x00;
                }
                std::vector<uint8_t> reply{0x3D, 0x01, result};
                reply.insert(reply.end(), mac.begin(), mac.end());
                _reply(DataType::DataMdrNo2, std::move(reply));
            }
        }
    }

    bool _slotUsed(uint8_t slot) const {
        return std::any_of(_devices.begin(), _devices.end(), [slot](const SimDevice& d) {
            return d.slot == slot;
        });
    }

    SimDevice* _find(const std::string& address) {
        for (auto& d : _devices) {
            if (d.address == address) {
                return &d;
            }
        }
        return nullptr;
    }

    std::vector<SimDevice> _devices{
        {"AA:BB:CC:DD:EE:01", "Pixel 9", 1, 0x240414},
        {"AA:BB:CC:DD:EE:02", "Work Laptop", 2, 0x010104},
        {"AA:BB:CC:DD:EE:03", "Tablet", 0, 0xFFFFFF},
    };
    uint8_t _playbackRightSlot{1};
    unsigned _nextTable1Seq{0};
    unsigned _nextTable2Seq{0};
};

void printHelp() {
    std::cout << "Usage: sonyd [options]\n\n"
              << "Options:\n"
              << "  -s, --socket <path>   Path to IPC Unix domain socket\n"
              << "  -d, --device <addr>   Bluetooth address of Sony device to connect to\n"
              << "  --simulated, --fake   Run in simulation mode (ideal for headless or testing)\n"
              << "  -v, --verbose         Enable diagnostic protocol logging\n"
              << "  -h, --help            Show this help text\n";
}

} // namespace

int main(int argc, char* argv[]) {
    std::cout << std::unitbuf;
    std::string socketPath = defaultSocketPath();
    std::string deviceAddr;
    std::string deviceName;  // resolved from discovery; never guessed
    bool simulated = false;
    bool verbose = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            printHelp();
            return 0;
        } else if ((arg == "-s" || arg == "--socket") && i + 1 < argc) {
            socketPath = argv[++i];
        } else if ((arg == "-d" || arg == "--device") && i + 1 < argc) {
            deviceAddr = argv[++i];
        } else if (arg == "--simulated" || arg == "--fake") {
            simulated = true;
        } else if (arg == "-v" || arg == "--verbose") {
            verbose = true;
        }
    }

    if (verbose) {
        Logger::setLogLevel(LogLevel::Debug);
        Logger::setDeveloperMode(true);
    }

    std::signal(SIGINT, signalHandler);
    std::signal(SIGTERM, signalHandler);

    std::cout << "===============================================\n"
              << "  sonyd — Sony Audio Device Background Daemon  \n"
              << "===============================================\n";

    std::shared_ptr<ITransport> transport;
    std::shared_ptr<IDeviceDiscovery> discovery;

    if (!simulated) {
        transport = transport::createPlatformTransport();
        discovery = transport::createPlatformDiscovery();
    }

    std::string targetAddress = deviceAddr;

    if (simulated) {
        auto fakeTransport = std::make_shared<SimulatedDaemonTransport>();
        auto fakeDiscovery = std::make_shared<FakeDeviceDiscovery>();
        fakeDiscovery->addDevice(transport::DiscoveredDevice{
            .name = deviceName.empty() ? "WH-1000XM5" : deviceName,
            .address = DeviceAddress(targetAddress.empty() ? "CC:98:8B:00:11:22" : targetAddress)
        });
        transport = fakeTransport;
        discovery = fakeDiscovery;
        if (targetAddress.empty()) {
            targetAddress = "CC:98:8B:00:11:22";
            deviceName = "WH-1000XM5";
        }
    }

    auto service = std::make_shared<DeviceService>(transport, discovery);

    service->startAutoConnect(targetAddress);

    // Start IPC Server
    auto server = std::make_unique<IpcServer>(service, socketPath);
    try {
        server->start();
        std::cout << "[sonyd] IPC socket listening at: " << socketPath << "\n"
                  << "[sonyd] Ready for sonyctl and UI connections.\n"
                  << "[sonyd] Press Ctrl+C to terminate daemon.\n";
    } catch (const std::exception& ex) {
        std::cerr << "[sonyd] Failed to start IPC server: " << ex.what() << "\n";
        return 1;
    }

    while (!g_shutdown.load()) {
#ifdef __APPLE__
        // Native channel teardown defers releases across a main-run-loop turn
        // to drain queued IOBluetooth callbacks. A headless daemon must service
        // that loop too; otherwise every reconnect retains the deferred objects.
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.001, false);
#endif
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    std::cout << "\n[sonyd] Shutdown signal received. Closing IPC server...\n";
    server->stop();
    service->disconnect();
#ifdef __APPLE__
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.001, false);
#endif
    std::cout << "[sonyd] Daemon terminated cleanly.\n";

    return 0;
}
