#include "kwin_output_identity.h"
#include "session_kwin_connector.h"

#include <KScreen/Config>
#include <KScreen/ConfigMonitor>
#include <KScreen/EDID>
#include <KScreen/GetConfigOperation>
#include <KScreen/Output>
#include <QFile>
#include <QGuiApplication>
#include <memory>

namespace {
  QByteArray managed_edid(const std::string &name) {
    const auto connector = platf::session_kwin_capture::unique_managed_connector(name);
    if (!connector) return {};
    QFile file(QString::fromStdString((*connector / "edid").string()));
    if (!file.open(QIODevice::ReadOnly)) return {};
    // EDID has a 128-byte base block and an 8-bit extension count.
    const QByteArray raw = file.read(128 * 256 + 1);
    if (raw.size() < 128 || raw.size() != (static_cast<uint8_t>(raw[126]) + 1) * 128 ||
        !raw.startsWith(QByteArray::fromHex("00ffffffffffff00"))) return {};
    for (qsizetype block = 0; block < raw.size(); block += 128) {
      uint8_t checksum = 0;
      for (qsizetype i = block; i < block + 128; ++i) checksum += static_cast<uint8_t>(raw[i]);
      if (checksum) return {};
    }
    return raw;
  }

  struct observer_t {
    int argc = 1;
    char application_name[10] = "vibepollo";
    char *argv[2] = {application_name, nullptr};
    QGuiApplication app {argc, argv};
    std::string name;
    QByteArray expected;
    KScreen::ConfigPtr config;
    std::optional<int> output_id;
    int status = 0;

    void validate() {
      if (!config || expected != managed_edid(name)) { status = -1; return; }
      KScreen::OutputPtr selected;
      for (const auto &out : config->outputs()) {
        if (out->name() != QString::fromStdString(name)) continue;
        if (selected) { status = -1; return; }
        selected = out;
      }
      if (!selected || !selected->isConnected() || !selected->isEnabled() || !selected->edid() ||
          !selected->edid()->isValid() || selected->edid()->rawData() != expected ||
          (output_id && *output_id != selected->id())) { status = -1; return; }
      output_id = selected->id();
      status = 1;
    }

    void start() {
      auto *operation = new KScreen::GetConfigOperation(KScreen::ConfigOperation::NoOptions, &app);
      QObject::connect(operation, &KScreen::ConfigOperation::finished, &app, [this](auto *op) {
        if (op->hasError()) { status = -1; return; }
        config = op->config();
        validate();
        if (status < 0) return;
        auto *monitor = KScreen::ConfigMonitor::instance();
        QObject::connect(monitor, &KScreen::ConfigMonitor::configurationChanged, &app, [this] {
          if (status > 0) validate();
        });
        monitor->addConfig(config);
      });
    }
  };
}

extern "C" Q_DECL_EXPORT bool vibepollo_kwin_output_identity_v1(const char *name, kwin_output_identity_v1 *result) {
  const auto expected = managed_edid(name);
  if (expected.isEmpty() || QCoreApplication::instance()) return false;
  // Broker admission cleared the environment. Select the Wayland QPA backend
  // explicitly even on a desktop that normally runs Qt applications on X11.
  qputenv("QT_QPA_PLATFORM", "wayland");
  qunsetenv("KSCREEN_BACKEND");
  auto observer = std::make_unique<observer_t>();
  if (QGuiApplication::platformName() != QStringLiteral("wayland")) return false;
  observer->name = name;
  observer->expected = expected;
  observer->start();
  *result = {observer.release(), [](void *state) {
    QCoreApplication::processEvents();
    return static_cast<observer_t *>(state)->status;
  }, [](void *state) { delete static_cast<observer_t *>(state); }};
  return true;
}
