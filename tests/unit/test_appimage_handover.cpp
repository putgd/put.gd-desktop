#include "app/AppImageHandover.h"
#include "app/HistoryService.h"
#include "app/LocalServer.h"
#include "app/LoginStartup.h"
#include "app/OperationService.h"
#include "app/PackageUpdate.h"
#include "core/SettingsService.h"
#include "fixtures/ElfImage.h"
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>

using namespace putgd;
using namespace putgd::handover;

namespace {
const QString kStableInfo = QStringLiteral("zsync|https://app.put.gd/dl/stable/appimage.zsync");

BusyProbes allIdleProbes() {
 auto idle = [] { return false; };
 return BusyProbes{idle, idle, idle, idle, idle, idle, idle, idle, idle,
                   idle, idle, idle, idle, idle, idle, idle, idle, idle};
}

void writeExecutable(const QString& path, const QByteArray& bytes) {
 QFile file(path);
 QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
 QCOMPARE(file.write(bytes), bytes.size());
 file.close();
 QVERIFY(file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
}

QJsonObject callDispatch(LocalServer& server, const QString& method, const QJsonObject& params) {
 QJsonObject reply;
 bool done = false;
 server.dispatch(
     {{"schemaVersion", 1},
      {"requestId", QUuid::createUuid().toString(QUuid::WithoutBraces)},
      {"session", server.socketPath()},
      {"method", method},
      {"params", params}},
     [&](Error error, QJsonObject result) {
      done = true;
      reply = {{"ok", !error}, {"error", error.toJson()}, {"result", result}};
     });
 QTEST_ASSERT(done);
 return reply;
}
} // namespace

class AppImageHandoverContract : public QObject {
 Q_OBJECT
private slots:
 void nativePackageHandoverRequiresReplacement() {
  RunningAppImage resident;
  resident.imagePath = "/usr/bin/putgd";
  resident.startupIdentity = {true, 1, 2, 100, 0, 0};
  CandidateAppImage candidate;
  candidate.imagePath = resident.imagePath;
  auto disk = resident.startupIdentity;
  CandidateInspector inspector;
  inspector.identity = [&](const QString&) { return disk; };
  QVERIFY(!evaluateEligibility(resident, candidate, inspector).eligible);
  ++disk.inode;
  QVERIFY(evaluateEligibility(resident, candidate, inspector).eligible);
  candidate.imagePath = "/other/putgd";
  QVERIFY(!evaluateEligibility(resident, candidate, inspector).eligible);
 }

 // #4571: the new version, started by the package's script, runs with the environment put.gd was
 // started with, but not with what belonged to that one start.
 void packageUpdateTakesOverTheSession() {
  const QList<QByteArray> block{"WAYLAND_DISPLAY=wayland-0", "XDG_CURRENT_DESKTOP=KDE", "EMPTY=", "ODD=a=b", "INVOCATION_ID=1",
                                "NOTIFY_SOCKET=/x", "XDG_ACTIVATION_TOKEN=t", "PUTGD_RESTART_CHOSEN=1", "broken", "=x", ""};
  const QList<QPair<QByteArray, QByteArray>> expected{
   {"WAYLAND_DISPLAY", "wayland-0"}, {"XDG_CURRENT_DESKTOP", "KDE"}, {"EMPTY", ""}, {"ODD", "a=b"}};
  QCOMPARE(packageUpdate::sessionEnvironment(block.join('\0')), expected);
 }

 // #4571: whoever notices the update first asks, once, and Not now lasts until that put.gd is gone.
 void eligibilityOnRealFilesystem() {
  QTemporaryDir dir;
  QVERIFY(dir.isValid());
  const auto oldPath = dir.filePath("putgd-26.1221.9027-x86_64.AppImage");
  const auto newPath = dir.filePath("putgd-26.1223.10954-x86_64.AppImage");
  writeExecutable(oldPath, test::elfImage(kStableInfo.toUtf8()));
  writeExecutable(newPath, test::elfImage(kStableInfo.toUtf8()));

  RunningAppImage running;
  running.isAppImage = true;
  running.imagePath = QFileInfo(oldPath).canonicalFilePath();
  running.startupIdentity = fileIdentity(running.imagePath);
  running.updateInfo = LoginStartup::appImageUpdateInformation(running.imagePath);
  running.version = QStringLiteral("26.1221.9027");
  running.channel = QStringLiteral("stable");
  QVERIFY(running.startupIdentity.valid);
  QCOMPARE(running.updateInfo, kStableInfo);

  // Clicking the exact same unchanged AppImage does not trigger handover.
  auto res = evaluateEligibility(running, {oldPath, "26.1221.9027", "stable", "settings", false});
  QVERIFY(!res.eligible);
  QCOMPARE(res.reason, QStringLiteral("same_image"));

  // Opening a strictly newer AppImage beside the intact old one triggers handover.
  res = evaluateEligibility(running, {newPath, "26.1223.10954", "stable", "settings", false});
  QVERIFY(res.eligible);
  QCOMPARE(res.reason, QStringLiteral("newer_version"));

  // Replacing the running AppImage in place triggers handover even with same path.
  QVERIFY(QFile::remove(oldPath));
  QVERIFY(QFile::rename(newPath, oldPath));
  res = evaluateEligibility(running, {oldPath, "26.1223.10954", "stable", "settings", false});
  QVERIFY(res.eligible);
  QCOMPARE(res.reason, QStringLiteral("file_replaced"));

  // Deleting the running AppImage and putting a file at a different path triggers file_gone.
  QVERIFY(QFile::remove(oldPath));
  const auto thirdPath = dir.filePath("putgd-26.1221.9027-copy.AppImage");
  writeExecutable(thirdPath, test::elfImage(kStableInfo.toUtf8()));
  res = evaluateEligibility(running, {thirdPath, "26.1221.9027", "stable", "settings", false});
  QVERIFY(res.eligible);
  QCOMPARE(res.reason, QStringLiteral("file_gone"));
 }

 // Test per part: every single subsystem in BusyProbes blocks handover individually
 // when busy, and fails closed if left unwired (null).
 void busyCheckCoversEveryPart_data() {
  QTest::addColumn<int>("index");
  QTest::addColumn<QString>("part");
  const QList<QPair<int, QString>> parts{
      {0, "recording"},
      {1, "scroll_capture"},
      {2, "image_editor"},
      {3, "capture"},
      {4, "sensitive_check"},
      {5, "upload"},
      {6, "text_recognition"},
      {7, "history"},
      {8, "album"},
      {9, "setup"},
      {10, "update_install"},
      {11, "ocr_download"},
      {12, "diagnostics"},
      {13, "clipboard"},
      {14, "cleanup"},
      {15, "shortcut_recording"},
      {16, "ui_busy"},
      {17, "unsaved_settings"},
  };
  for (const auto& [idx, name] : parts)
   QTest::newRow(qPrintable(name)) << idx << name;
 }

 void busyCheckCoversEveryPart() {
  QFETCH(int, index);
  QFETCH(QString, part);

  const auto selectField = [](BusyProbes& p, int i) -> std::function<bool()>* {
   std::function<bool()>* fields[] = {
       &p.recording, &p.scrollCapture, &p.imageEditor, &p.captureOrSelection,
       &p.sensitiveCheck, &p.uploads, &p.textRecognition, &p.historyWork,
       &p.albumWork, &p.setupWork, &p.updateInstall, &p.ocrModelDownload,
       &p.diagnosticsBundle, &p.clipboardWork, &p.manualCleanup,
       &p.shortcutRecording, &p.uiCommandOrTransition, &p.unsavedSettingsCheckpoint,
   };
   return fields[i];
  };

  // All idle => not busy.
  const auto clean = checkBusy(allIdleProbes());
  QVERIFY(!clean.busy);
  QVERIFY(clean.part.isEmpty());
  QVERIFY(clean.reason.isEmpty());

  // Setting only this one part to true blocks handover with its exact part and reason.
  auto busyProbes = allIdleProbes();
  *selectField(busyProbes, index) = [] { return true; };
  const auto busy = checkBusy(busyProbes);
  QVERIFY(busy.busy);
  QCOMPARE(busy.part, part);
  QVERIFY(!busy.reason.isEmpty());

  // Leaving only this one part unwired (null) fails closed as busy.
  auto missingProbes = allIdleProbes();
  *selectField(missingProbes, index) = {};
  const auto missing = checkBusy(missingProbes);
  QVERIFY(missing.busy);
  QCOMPARE(missing.part, QStringLiteral("unconfigured_") + part);
  QVERIFY(!missing.reason.isEmpty());
 }

 void uiBusyReasonsAndCheckpointState() {
  for (const auto& part : {"unsaved_settings", "unsaved_album", "open_dialog", "shortcut_recording", "ui_busy", "unknown"})
   QVERIFY(!busyReasonForUiPart(QString::fromLatin1(part)).isEmpty());

  QVERIFY(!hasUnsavedSettingsState({}));
  QVERIFY(!hasUnsavedSettingsState({{"dirty", false}, {"conflict", false}, {"autosaveBlocked", false},
                                    {"provisionalProfile", QJsonObject{}},
                                    {"profileEditors", QJsonArray{QJsonObject{{"providers", QJsonObject{{"s3", QJsonObject{}}}}}}}}));
  QVERIFY(hasUnsavedSettingsState({{"dirty", true}}));
  QVERIFY(hasUnsavedSettingsState({{"conflict", true}}));
  QVERIFY(hasUnsavedSettingsState({{"autosaveBlocked", true}}));
  QVERIFY(hasUnsavedSettingsState({{"provisionalProfile", QJsonObject{{"id", "p1"}}}}));
  QVERIFY(hasUnsavedSettingsState({{"profileEditors", QJsonArray{QJsonObject{{"providers", QJsonObject{{"s3", QJsonObject{}}, {"b2", QJsonObject{}}}}}}}}));
 }

 void localServerHandoverValidationAndStoppingGate() {
  QTemporaryDir dir;
  QVERIFY(dir.isValid());
  SettingsService settings(dir.filePath("config.json"));
  ProviderRegistry providers;
  UnavailableSource source;
  OperationService operations(dir.filePath("data"), settings, providers, source);
  HistoryService history(operations);
  LocalServer server(settings, operations, history);
  QVERIFY(server.listen(dir.filePath("rt")));

  // Without a handler, returns handover_unavailable.
  auto res = callDispatch(server, "app.handover",
                          {{"image", "/tmp/a.AppImage"}, {"version", "26.1223.1"}, {"channel", "stable"},
                           {"view", "settings"}, {"background", false}});
  QVERIFY(!res["ok"].toBool());
  QCOMPARE(res["error"].toObject()["code"].toString(), QStringLiteral("handover_unavailable"));

  // Relative path or bad channel or bad view is rejected as invalid_request.
  bool called = false;
  server.setHandoverHandler([&](const QJsonObject&, JsonReply reply) {
   called = true;
   reply({}, {{"handedOver", false}, {"eligible", false}});
  });
  for (const auto& bad : QList<QJsonObject>{
           {{"image", "relative.AppImage"}, {"version", "1"}, {"channel", "stable"}, {"view", "settings"}, {"background", false}},
           {{"image", "/tmp/a.AppImage"}, {"version", "1"}, {"channel", "beta"}, {"view", "settings"}, {"background", false}},
           {{"image", "/tmp/a.AppImage"}, {"version", "1"}, {"channel", "stable"}, {"view", "about"}, {"background", false}},
           {{"image", "/tmp/a.AppImage"}, {"version", "1"}, {"channel", "stable"}, {"view", "settings"}},
       }) {
   res = callDispatch(server, "app.handover", bad);
   QVERIFY(!res["ok"].toBool());
   QCOMPARE(res["error"].toObject()["code"].toString(), QStringLiteral("invalid_request"));
   QVERIFY(!called);
  }

  // Valid params reach handler.
  res = callDispatch(server, "app.handover",
                     {{"image", "/tmp/a.AppImage"}, {"version", "26.1223.1"}, {"channel", "stable"},
                      {"view", "settings"}, {"background", false}});
  QVERIFY(res["ok"].toBool());
  QVERIFY(called);

  // Once stopping is armed, every new request (including ui.show and app.handover) fails with ui_stopping.
  server.setStopping(true);
  called = false;
  for (const auto& method : {"app.handover", "ui.show", "diagnostics"}) {
   const QJsonObject params = QString::fromLatin1(method) == "app.handover"
                                  ? QJsonObject{{"image", "/tmp/a.AppImage"}, {"version", "1"}, {"channel", ""}, {"view", "settings"}, {"background", false}}
                                  : QString::fromLatin1(method) == "ui.show"
                                        ? QJsonObject{{"view", "settings"}}
                                        : QJsonObject{};
   res = callDispatch(server, QString::fromLatin1(method), params);
   QVERIFY(!res["ok"].toBool());
   QCOMPARE(res["error"].toObject()["code"].toString(), QStringLiteral("ui_stopping"));
  }
  QVERIFY(!called);
 }

};

QTEST_GUILESS_MAIN(AppImageHandoverContract)
#include "test_appimage_handover.moc"
