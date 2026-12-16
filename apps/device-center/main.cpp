#include <QGuiApplication>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QIcon>

#include "DeviceCenterController.h"
#include "sony/transport/Logger.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace {

std::string logTimestamp() {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const auto millis = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;
    const std::time_t time = system_clock::to_time_t(now);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &time);
#else
    localtime_r(&time, &local);
#endif
    char clock[16];
    std::strftime(clock, sizeof(clock), "%H:%M:%S", &local);
    char result[32];
    std::snprintf(result, sizeof(result), "%s.%03d", clock, static_cast<int>(millis.count()));
    return result;
}

// Opt-in diagnostics: set SONY_DEVICE_CENTER_LOG to a file path to capture
// transport, session and Table 2 frames while reproducing a hardware issue.
// Without the variable the app keeps its normal quiet logging behavior.
void installOptionalLogging() {
    const char* path = std::getenv("SONY_DEVICE_CENTER_LOG");
    if (!path || !*path) return;

    auto stream = std::make_shared<std::ofstream>(path, std::ios::out | std::ios::app);
    if (stream->is_open()) {
        sony::Logger::setLogSink([stream](sony::LogLevel level, std::string_view category,
                                          std::string_view message) {
            static std::mutex mutex;
            std::lock_guard lock(mutex);
            (*stream) << logTimestamp() << " [" << sony::to_string(level) << "] [" << category
                      << "] " << message << '\n';
            stream->flush();
        });
    }
    sony::Logger::setDeveloperMode(true);
}

} // namespace

int main(int argc, char *argv[]) {
    installOptionalLogging();
    QGuiApplication app(argc, argv);

    // Main.qml customises background/handle/indicator on its controls. The
    // native "Windows" and "macOS" styles Qt picks by default there refuse
    // that (one warning per control, and native-looking widgets), so pin the
    // one style that honours customisation on every platform.
    QQuickStyle::setStyle("Basic");
    app.setApplicationName("Sony Device Center");
    app.setOrganizationName("SonyBridge");
    app.setApplicationVersion(SONY_DEVICE_CENTER_VERSION);

    // Wayland and the GNOME/KDE shells match a window to its .desktop entry by
    // this name; without it the taskbar falls back to a generic placeholder
    // even though the window icon below is set.
    QGuiApplication::setDesktopFileName("sony-device-center");

    // The raster form is used deliberately: QIcon can only read the SVG brand
    // asset when Qt's qsvg image plugin is deployed alongside the binary.
    app.setWindowIcon(QIcon(":/resources/brand/app-icon.png"));

    sony::devicecenter::DeviceCenterController controller;

    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty("controller", &controller);

    const QUrl url(QStringLiteral("qrc:/qml/Main.qml"));
    QObject::connect(&engine, &QQmlApplicationEngine::objectCreated,
                     &app, [url](QObject *obj, const QUrl &objUrl) {
        if (!obj && url == objUrl)
            QCoreApplication::exit(-1);
    }, Qt::QueuedConnection);

    engine.load(url);

    return app.exec();
}
