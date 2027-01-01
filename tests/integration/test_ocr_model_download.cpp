// On-demand PaddleOCR model downloader (putgd-cli) and resident OcrModelService
// contract tests against a loopback mock server (#2364). Zero live network.
#include "app/OcrModelService.h"
#include "cli/OcrModelDownload.h"
#include "core/SettingsService.h"
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTest>
#include <unistd.h>

using namespace putgd;

namespace {

QByteArray payload(int size, quint32 seed) {
 QByteArray out(size, '\0');
 for (auto& ch : out) {
  seed = seed * 1664525u + 1013904223u;
  ch = char(seed >> 24);
 }
 return out;
}

QString sha256Hex(const QByteArray& data) {
 return QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
}

class ModelServer final : public QObject {
 Q_OBJECT
public:
 QHash<QByteArray, QByteArray> files;
 QList<QByteArray> requestedPaths;

 ModelServer() {
  QVERIFY(server_.listen(QHostAddress::LocalHost));
  connect(&server_, &QTcpServer::newConnection, this, &ModelServer::accept);
 }

 QString baseUrl() const {
  return QStringLiteral("http://127.0.0.1:%1").arg(server_.serverPort());
 }

private:
 void accept() {
  while (auto* socket = server_.nextPendingConnection()) {
   auto buf = std::make_shared<QByteArray>();
   connect(socket, &QTcpSocket::readyRead, socket, [this, socket, buf] {
    *buf += socket->readAll();
    const auto end = buf->indexOf("\r\n\r\n");
    if (end < 0) return;
    const auto line = buf->left(buf->indexOf("\r\n"));
    const auto parts = line.split(' ');
    const auto path = parts.value(1);
    requestedPaths.append(path);

    const auto it = files.constFind(path);
    if (it == files.cend()) {
     socket->write("HTTP/1.1 404 Not Found\r\nContent-Length: 7\r\nConnection: close\r\n\r\nmissing");
     socket->disconnectFromHost();
     return;
    }

    const QByteArray& body = *it;
    socket->write("HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" + body);
    socket->disconnectFromHost();
   });
  }
 }

 QTcpServer server_;
};

paddleModel::Pack makePack(const QString& baseUrl,
                           const QByteArray& det,
                           const QByteArray& rec,
                           const QByteArray& dict,
                           const QByteArray& license) {
 paddleModel::Pack pack;
 pack.id = QStringLiteral("pp-ocrv5-mobile-en");
 pack.name = QStringLiteral("PP-OCRv5 Mobile (English)");
 pack.license = QStringLiteral("Apache-2.0");
 pack.languages = {QStringLiteral("eng")};
 const QList<QPair<QString, QByteArray>> items{
  {QStringLiteral("det.onnx"), det},
  {QStringLiteral("rec.onnx"), rec},
  {QStringLiteral("ppocrv5_en_dict.txt"), dict},
  {QStringLiteral("LICENSE"), license},
 };
 for (const auto& [name, data] : items) {
  paddleModel::FileSpec spec;
  spec.fileName = name;
  spec.url = baseUrl + QStringLiteral("/") + name;
  spec.bytes = data.size();
  spec.sha256 = sha256Hex(data);
  pack.files.append(spec);
 }
 return pack;
}

bool hasStagingResidueIn(const QString& dir) {
 const QDir d(dir);
 if (!d.exists()) return false;
 for (const auto& entry : d.entryList(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot)) {
  if (entry.startsWith(QLatin1String(paddleModel::stagingPrefix)) || entry.endsWith(QStringLiteral(".part")))
   return true;
 }
 return false;
}

bool hasStagingResidue(const QString& dir) {
 return hasStagingResidueIn(dir) || hasStagingResidueIn(QFileInfo(dir).dir().path());
}

} // namespace

class OcrModelDownloadTest final : public QObject {
 Q_OBJECT
private slots:

 void productionModeRefusesNonHttpsUrls() {
  ModelServer server;
  const auto det = payload(1024, 1);
  const auto rec = payload(1024, 2);
  const QByteArray dict("a\n");
  const QByteArray lic("Apache-2.0\n");
  QTemporaryDir root;
  OcrModelDownloadOptions opts;
  opts.modelDirectory = root.filePath("models/paddleocr");
  opts.pack = makePack(server.baseUrl(), det, rec, dict, lic);
  opts.allowHttpForTesting = false;

  Error err;
  downloadOcrModel(opts, {}, err);
  QCOMPARE(err.code, QStringLiteral("invalid_request"));
  QVERIFY(server.requestedPaths.isEmpty());
 }

 void tamperedBytesRejectedWithZeroResidue() {
  ModelServer server;
  const auto det = payload(4096, 3);
  const auto rec = payload(4096, 4);
  const QByteArray dict("a\nb\n");
  const QByteArray lic("Apache-2.0\n");
  QByteArray badRec = rec;
  badRec[10] = char(badRec[10] ^ 0xFF);

  server.files["/det.onnx"] = det;
  server.files["/rec.onnx"] = badRec;
  server.files["/ppocrv5_en_dict.txt"] = dict;
  server.files["/LICENSE"] = lic;

  QTemporaryDir root;
  const auto target = root.filePath("models/paddleocr");
  OcrModelDownloadOptions opts;
  opts.modelDirectory = target;
  opts.pack = makePack(server.baseUrl(), det, rec, dict, lic);
  opts.allowHttpForTesting = true;

  Error err;
  downloadOcrModel(opts, {}, err);
  QCOMPARE(err.code, QStringLiteral("ocr_model_verification_failed"));
  QCOMPARE(err.details["reason"].toString(), QStringLiteral("sha256_mismatch"));
  QVERIFY(!QFileInfo::exists(QDir(target).filePath("det.onnx")));
  QVERIFY(!QFileInfo::exists(QDir(target).filePath("rec.onnx")));
  QVERIFY(!hasStagingResidue(target));
 }

 void symlinkedTargetOrLeafFileIsRefused() {
  ModelServer server;
  const auto det = payload(1024, 9);
  const auto rec = payload(1024, 10);
  const QByteArray dict("a\n");
  const QByteArray lic("Apache-2.0\n");
  server.files["/det.onnx"] = det;
  server.files["/rec.onnx"] = rec;
  server.files["/ppocrv5_en_dict.txt"] = dict;
  server.files["/LICENSE"] = lic;

  QTemporaryDir root;
  const auto realDir = root.filePath("real");
  QVERIFY(QDir().mkpath(realDir));
  const auto linkedDir = root.filePath("linked");
  QCOMPARE(::symlink(QFile::encodeName(realDir).constData(), QFile::encodeName(linkedDir).constData()), 0);

  OcrModelDownloadOptions opts;
  opts.modelDirectory = linkedDir;
  opts.pack = makePack(server.baseUrl(), det, rec, dict, lic);
  opts.allowHttpForTesting = true;
  Error err;
  downloadOcrModel(opts, {}, err);
  QCOMPARE(err.code, QStringLiteral("ocr_model_unsafe"));
  QVERIFY(!QFileInfo::exists(QDir(realDir).filePath("det.onnx")));

  // Symlinked leaf file inside an otherwise safe directory is also refused before rename.
  const auto safeDir = root.filePath("safe");
  QVERIFY(QDir().mkpath(safeDir));
  const auto outside = root.filePath("outside.txt");
  {
   QFile f(outside);
   QVERIFY(f.open(QIODevice::WriteOnly));
   f.write("preserve-me");
  }
  QCOMPARE(::symlink(QFile::encodeName(outside).constData(), QFile::encodeName(QDir(safeDir).filePath("det.onnx")).constData()), 0);
  opts.modelDirectory = safeDir;
  err = {};
  downloadOcrModel(opts, {}, err);
  QCOMPARE(err.code, QStringLiteral("ocr_model_unsafe"));
  {
   QFile f(outside);
   QVERIFY(f.open(QIODevice::ReadOnly));
   QCOMPARE(f.readAll(), QByteArray("preserve-me"));
  }
  QVERIFY(!hasStagingResidue(safeDir));
 }


 // Publication failure preserves previous install, unexpected user files are
 // never overwritten, and same-size tampering on disk clears verified immediately.
 void installPreservesUserFilesAndDetectsTamper() {
  ModelServer server;
  const auto detV1 = payload(2048, 31);
  const auto recV1 = payload(2048, 32);
  const auto detV2 = payload(2048, 41);
  const auto recV2 = payload(2048, 42);
  const QByteArray dict("a\nb\n");
  const QByteArray lic("Apache-2.0\n");

  server.files["/det.onnx"] = detV1;
  server.files["/rec.onnx"] = recV1;
  server.files["/ppocrv5_en_dict.txt"] = dict;
  server.files["/LICENSE"] = lic;

  QTemporaryDir root;
  const auto target = root.filePath("models/paddleocr");
  const auto packV1 = makePack(server.baseUrl(), detV1, recV1, dict, lic);
  const auto packV2 = makePack(server.baseUrl(), detV2, recV2, dict, lic);

  OcrModelDownloadOptions opts;
  opts.modelDirectory = target;
  opts.pack = packV1;
  opts.allowHttpForTesting = true;
  Error err;
  (void)downloadOcrModel(opts, {}, err);
  QVERIFY2(!err, qPrintable(err.code + ": " + err.message));
  QVERIFY(paddleModel::inspect(target, true, packV1).verified);

  // Publication failure while replacing v1 -> v2 preserves v1 intact with zero staging residue.
  server.files["/det.onnx"] = detV2;
  server.files["/rec.onnx"] = recV2;
  opts.pack = packV2;
  opts.failPublicationForTesting = true;
  err = {};
  (void)downloadOcrModel(opts, {}, err);
  QCOMPARE(err.code, QStringLiteral("ocr_model_io"));
  QVERIFY(paddleModel::inspect(target, true, packV1).verified);
  QVERIFY(!hasStagingResidue(root.filePath("models")));
  opts.failPublicationForTesting = false;

  // Unexpected user file inside target dir causes downloadOcrModel to refuse without overwriting.
  const auto userFile = QDir(target).filePath("my-notes.txt");
  {
   QFile f(userFile);
   QVERIFY(f.open(QIODevice::WriteOnly));
   f.write("precious");
  }
  err = {};
  (void)downloadOcrModel(opts, {}, err);
  QCOMPARE(err.code, QStringLiteral("ocr_model_unsafe"));
  QVERIFY(QFileInfo::exists(userFile));
  QVERIFY(QFile::remove(userFile));

  // Same-size tamper on disk immediately clears OcrModelService verified:true even on status(false).
  SettingsService settings(root.filePath("config.json"), [](auto, auto) { return Error{}; });
  QVERIFY(settings.save(Settings::defaults(), {}));
  OcrModelService svc(settings, QStringLiteral("/bin/false"), {}, target);
  svc.setPack(packV1);
  svc.setOrtStatusForTesting(true, QStringLiteral("1.21.0"));
  QVERIFY(svc.status(true)["model"].toObject()["verified"].toBool());
  QVERIFY(svc.status(false)["model"].toObject()["verified"].toBool());
  {
   QFile f(QDir(target).filePath("det.onnx"));
   QVERIFY(f.open(QIODevice::ReadWrite));
   QByteArray data = f.readAll();
   data[0] = char(data[0] ^ 0x42);
   QVERIFY(f.seek(0));
   QCOMPARE(f.write(data), data.size());
   f.close();
  }
  QVERIFY(!svc.status(false)["model"].toObject()["verified"].toBool());
  QCOMPARE(svc.status(true)["model"].toObject()["state"].toString(), QStringLiteral("corrupt"));
 }

 void upgradesRetiredV5PackAtomicallyWithoutUnsafeError() {
  QTemporaryDir root;
  const QByteArray det("v6-det-bytes");
  const QByteArray rec("v6-rec-bytes");
  const QByteArray yml("PostProcess:\n  character_dict:\n  - a\n");
  const QByteArray lic("Apache-2.0\n");

  ModelServer server;
  server.files["/det.onnx"] = det;
  server.files["/rec.onnx"] = rec;
  server.files["/ppocrv6_rec.yml"] = yml;
  server.files["/LICENSE"] = lic;

  // Use the real built-in pack id ("ppocrv6-tiny") so retired v5 recognition applies.
  paddleModel::Pack v6Pack;
  v6Pack.id = paddleModel::defaultPack().id;
  v6Pack.name = paddleModel::defaultPack().name;
  v6Pack.license = paddleModel::defaultPack().license;
  v6Pack.languages = paddleModel::defaultPack().languages;
  for (const auto& [name, body] : QList<QPair<QString, QByteArray>>{
           {QStringLiteral("det.onnx"), det},
           {QStringLiteral("rec.onnx"), rec},
           {QStringLiteral("ppocrv6_rec.yml"), yml},
           {QStringLiteral("LICENSE"), lic},
       }) {
   paddleModel::FileSpec spec;
   spec.fileName = name;
   spec.url = server.baseUrl() + QStringLiteral("/") + name;
   spec.bytes = body.size();
   spec.sha256 = QString::fromLatin1(QCryptographicHash::hash(body, QCryptographicHash::Sha256).toHex());
   v6Pack.files.append(spec);
  }

  // Seed a pre-existing PP-OCRv5 Mobile EN directory on disk.
  const auto target = root.filePath("models/paddleocr");
  QVERIFY(QDir().mkpath(target));
  for (const auto& [name, body] : QList<QPair<QString, QByteArray>>{
           {QStringLiteral("det.onnx"), QByteArray("legacy-v5-det")},
           {QStringLiteral("rec.onnx"), QByteArray("legacy-v5-rec")},
           {QStringLiteral("ppocrv5_en_dict.txt"), QByteArray("a\nb\n")},
           {QStringLiteral("LICENSE"), lic},
           {QString::fromLatin1(paddleModel::ownerSentinel), QByteArray("ppocrv5-mobile-en\n")},
       }) {
   QFile f(QDir(target).filePath(name));
   QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
   QCOMPARE(f.write(body), body.size());
  }

  const auto before = paddleModel::inspect(target, false, v6Pack);
  QCOMPARE(before.state, QStringLiteral("corrupt"));
  QCOMPARE(before.error, QStringLiteral("outdated_pack"));

  OcrModelDownloadOptions opts;
  opts.modelDirectory = target;
  opts.pack = v6Pack;
  opts.allowHttpForTesting = true;
  Error err;
  QJsonObject res = downloadOcrModel(opts, {}, err);
  if (err && err.code == QLatin1String("ocr_model_io") && err.details["reason"] == QLatin1String("atomic_exchange_unsupported")) {
   // On filesystems without renameat2(RENAME_EXCHANGE), verify v5 files stayed
   // intact, delete cleanly via paddleModel::remove, then re-download v6.
   QVERIFY(QFileInfo::exists(QDir(target).filePath("ppocrv5_en_dict.txt")));
   Error rmErr;
   QVERIFY2(paddleModel::remove(target, rmErr, nullptr, v6Pack), qPrintable(rmErr.code + ": " + rmErr.message));
   err = {};
   res = downloadOcrModel(opts, {}, err);
  }
  QVERIFY2(!err, qPrintable(err.code + ": " + err.message));
  QVERIFY(res["installed"].toBool());
  QVERIFY(res["verified"].toBool());
  QCOMPARE(res["pack"].toString(), v6Pack.id);
  QVERIFY(!QFileInfo::exists(QDir(target).filePath("ppocrv5_en_dict.txt")));
  QVERIFY(QFileInfo::exists(QDir(target).filePath("ppocrv6_rec.yml")));
  const auto after = paddleModel::inspect(target, true, v6Pack);
  QCOMPARE(after.state, QStringLiteral("installed"));
  QVERIFY(after.installed && after.verified);

  // Sol Round 1 #1: Downloading over a folder containing ppocrv5_en_dict.txt
  // WITHOUT a retired v5 owner sentinel (missing, foreign, or current v6) MUST
  // fail closed with ocr_model_unsafe and preserve the file untouched.
  for (const auto& [caseName, sentinelBody] : QList<QPair<QString, QByteArray>>{
           {QStringLiteral("missing-sentinel"), QByteArray()},
           {QStringLiteral("foreign-sentinel"), QByteArray("foreign-pack\n")},
           {QStringLiteral("current-v6-sentinel"), QByteArray("ppocrv6-tiny\n")},
       }) {
   const auto badTarget = root.filePath(QStringLiteral("models/bad-") + caseName);
   QVERIFY(QDir().mkpath(badTarget));
   const auto keepPath = QDir(badTarget).filePath("ppocrv5_en_dict.txt");
   {
    QFile f(keepPath);
    QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
    f.write("precious-user-file\n");
   }
   if (!sentinelBody.isEmpty()) {
    QFile sf(QDir(badTarget).filePath(QString::fromLatin1(paddleModel::ownerSentinel)));
    QVERIFY(sf.open(QIODevice::WriteOnly | QIODevice::Truncate));
    sf.write(sentinelBody);
   }
   OcrModelDownloadOptions badOpts = opts;
   badOpts.modelDirectory = badTarget;
   Error badErr;
   (void)downloadOcrModel(badOpts, {}, badErr);
   QCOMPARE(badErr.code, QStringLiteral("ocr_model_unsafe"));
   QVERIFY2(QFileInfo::exists(keepPath), qPrintable(caseName));
  }
 }

};

QTEST_GUILESS_MAIN(OcrModelDownloadTest)
#include "test_ocr_model_download.moc"
