#include "platform/gnome/GnomeProtocol.h"
#include "core/SanitizedPng.h"
#include <QTest>
#include <QBuffer>
#include <QImage>
#include <QJsonArray>
#include <QJsonObject>
#include <array>

using namespace putgd;

class GnomeBridgeTest final : public QObject {
  Q_OBJECT
  QJsonObject meta(const QByteArray& bytes, const QString& mime = "text/plain;charset=utf-8") {
    return {{"version", 1}, {"requestId", "synthetic-request"}, {"mime", mime}, {"bytes", bytes.size()}};
  }

 private slots:
  void forgedStaleAndLengthMismatchAreRejected() {
    const QByteArray bytes = "synthetic";
    QCOMPARE(gnome::decodeTransfer(meta(bytes), bytes, "another-request", {}).error.code, QString("bridge_protocol"));
    auto metadata = meta(bytes);
    metadata["bytes"] = bytes.size() + 1;
    QCOMPARE(gnome::decodeTransfer(metadata, bytes, "synthetic-request", {}).error.code, QString("bridge_protocol"));
    metadata = meta(bytes);
    metadata["version"] = 2;
    QCOMPARE(gnome::decodeTransfer(metadata, bytes, "synthetic-request", {}).error.code, QString("bridge_protocol"));
  }

  void singleFrameCaptureStripsMetadataAndRejectsHiddenTransparentColor() {
    auto be32 = [](quint32 v) {
      QByteArray out(4, '\0');
      out[0] = char((v >> 24) & 0xff);
      out[1] = char((v >> 16) & 0xff);
      out[2] = char((v >> 8) & 0xff);
      out[3] = char(v & 0xff);
      return out;
    };
    auto makeChunk = [&](const QByteArray& type, const QByteArray& data) {
      static const auto table = [] {
        std::array<quint32, 256> t{};
        for (quint32 n = 0; n < 256; ++n) {
          quint32 c = n;
          for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xedb88320U ^ (c >> 1) : c >> 1;
          t[n] = c;
        }
        return t;
      }();
      const QByteArray body = type + data;
      quint32 c = 0xffffffffU;
      for (char ch : body) c = table[(c ^ quint8(ch)) & 0xff] ^ (c >> 8);
      return be32(quint32(data.size())) + body + be32(c ^ 0xffffffffU);
    };
    auto insertBeforeIend = [](const QByteArray& png, const QByteArray& extra) {
      return png.left(png.size() - 12) + extra + png.right(12);
    };
    auto encode = [](const QImage& img) -> QByteArray {
      QByteArray png;
      QBuffer buffer(&png);
      if (!buffer.open(QIODevice::WriteOnly) || !img.save(&buffer, "PNG"))
        return {};
      return png;
    };

    // 1. Opaque single-frame capture with Shell-style tEXt + extra metadata chunks:
    //    metadata is stripped cleanly and verified bytes pass straight through.
    QImage rgb(32, 24, QImage::Format_RGB32);
    rgb.fill(QColor(25, 110, 180));
    rgb.setPixelColor(7, 5, QColor(240, 200, 40));
    QByteArray dirty = encode(rgb);
    QVERIFY(!dirty.isEmpty());
    dirty = insertBeforeIend(dirty, makeChunk("tEXt", QByteArray("Software\0gnome-screenshot", 25)));
    dirty = insertBeforeIend(dirty, makeChunk("tEXt", QByteArray("Creation Time\0CANARY-TIME", 25)));
    dirty = insertBeforeIend(dirty, makeChunk("iTXt", QByteArray("Comment\0\0\0\0\0CANARY-ITXT", 23)));
    dirty = insertBeforeIend(dirty, makeChunk("eXIf", QByteArray("CANARY-EXIF")));
    dirty = insertBeforeIend(dirty, makeChunk("tIME", QByteArray(7, '\x01')));
    dirty = insertBeforeIend(dirty, makeChunk("iCCP", QByteArray("CANARY-ICC")));
    dirty = insertBeforeIend(dirty, makeChunk("pHYs", QByteArray("\x00\x00\x0b\x13\x00\x00\x0b\x13\x01", 9)));
    {
      auto m = meta(dirty, "application/x-putgd-capture");
      m["frames"] = QJsonArray{QJsonObject{{"offset", 0}, {"length", dirty.size()}, {"identity", "m1"},
          {"logical", QJsonArray{10, 20, 32, 24}}, {"native", QJsonArray{0, 0, 32, 24}}, {"density", 1.0}, {"rotation", 0}}};
      m["selection"] = QJsonArray{10, 20, 32, 24};
      const auto res = gnome::decodeTransfer(m, dirty, "synthetic-request", {});
      QVERIFY(!res.error);
      QVERIFY(!res.payload.encodedPng.isEmpty());
      QVERIFY(res.payload.encodedPng.size() < dirty.size());
      QSize verified;
      QVERIFY(!inspectSanitizedPng(res.payload.encodedPng, &verified));
      QCOMPARE(verified, rgb.size());
      for (const char* forbidden : {"gnome-screenshot", "CANARY", "tEXt", "iTXt", "eXIf", "tIME", "iCCP", "pHYs"})
        QVERIFY2(!res.payload.encodedPng.contains(forbidden), forbidden);
      const QImage roundtrip = QImage::fromData(res.payload.encodedPng, "PNG");
      QCOMPARE(roundtrip.convertToFormat(QImage::Format_ARGB32), rgb.convertToFormat(QImage::Format_ARGB32));
    }

    // 2. Cropped selection (logicalRect != selection) does not reuse the uncropped frame bytes.
    {
      auto m = meta(dirty, "application/x-putgd-capture");
      m["frames"] = QJsonArray{QJsonObject{{"offset", 0}, {"length", dirty.size()}, {"identity", "m1"},
          {"logical", QJsonArray{10, 20, 32, 24}}, {"native", QJsonArray{0, 0, 32, 24}}, {"density", 1.0}, {"rotation", 0}}};
      m["selection"] = QJsonArray{12, 22, 20, 16};
      const auto res = gnome::decodeTransfer(m, dirty, "synthetic-request", {});
      QVERIFY(!res.error);
      QVERIFY(res.payload.encodedPng.isEmpty());
      QCOMPARE(res.payload.image.size(), QSize(20, 16));
    }

    // 3. RGBA capture with hidden non-zero RGB under alpha == 0 is refused passthrough,
    //    while RGBA with zeroed transparent pixels passes through cleanly.
    {
      QImage hidden(16, 12, QImage::Format_ARGB32);
      hidden.fill(qRgba(10, 20, 30, 255));
      hidden.setPixel(2, 3, qRgba(210, 140, 70, 0));
      const QByteArray hiddenPng = encode(hidden);
      QVERIFY(!hiddenPng.isEmpty());
      auto m = meta(hiddenPng, "application/x-putgd-capture");
      m["frames"] = QJsonArray{QJsonObject{{"offset", 0}, {"length", hiddenPng.size()}, {"identity", "w1"},
          {"logical", QJsonArray{0, 0, 16, 12}}, {"native", QJsonArray{0, 0, 16, 12}}, {"density", 1.0}, {"rotation", 0}}};
      m["selection"] = QJsonArray{0, 0, 16, 12};
      const auto res = gnome::decodeTransfer(m, hiddenPng, "synthetic-request", {});
      QVERIFY(!res.error);
      QVERIFY(res.payload.encodedPng.isEmpty());
      // Premultiplied image must never bypass the alpha check.
      QVERIFY(sanitizePngBytes(hiddenPng, hidden.convertToFormat(QImage::Format_ARGB32_Premultiplied)).isEmpty());

      QImage cleanAlpha(16, 12, QImage::Format_ARGB32);
      cleanAlpha.fill(qRgba(10, 20, 30, 255));
      cleanAlpha.setPixel(2, 3, qRgba(0, 0, 0, 0));
      const QByteArray cleanPng = insertBeforeIend(encode(cleanAlpha), makeChunk("tEXt", QByteArray("Software\0CANARY", 15)));
      auto m2 = meta(cleanPng, "application/x-putgd-capture");
      m2["frames"] = QJsonArray{QJsonObject{{"offset", 0}, {"length", cleanPng.size()}, {"identity", "w1"},
          {"logical", QJsonArray{0, 0, 16, 12}}, {"native", QJsonArray{0, 0, 16, 12}}, {"density", 1.0}, {"rotation", 0}}};
      m2["selection"] = QJsonArray{0, 0, 16, 12};
      const auto res2 = gnome::decodeTransfer(m2, cleanPng, "synthetic-request", {});
      QVERIFY(!res2.error);
      QVERIFY(!res2.payload.encodedPng.isEmpty());
      QVERIFY(!inspectSanitizedPng(res2.payload.encodedPng));
      QVERIFY(!res2.payload.encodedPng.contains("CANARY"));
    }
  }
};

QTEST_GUILESS_MAIN(GnomeBridgeTest)
#include "test_gnome_bridge.moc"
