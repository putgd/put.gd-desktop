#include "core/FastPng.h"
#include "core/SanitizedPng.h"
#include "platform/Geometry.h"
#include <QColor>
#include <QImage>
#include <QRectF>
#include <QTest>

using namespace putgd;

namespace {

QImage patternImage(int w, int h, QImage::Format format, int seed) {
    QImage img(w, h, format);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const int r = (x * 13 + y * 5 + seed * 37) & 255;
            const int g = (y * 19 + x * 3 + seed * 53) & 255;
            const int b = ((x ^ y) * 7 + seed * 97) & 255;
            img.setPixelColor(x, y, QColor(r, g, b, 255));
        }
    }
    return img;
}

CaptureFrame makeFrame(const QString& id, const QRectF& logical, const QImage& pixels, qreal density = 1.0) {
    return CaptureFrame{id, logical, QRect(QPoint(0, 0), pixels.size()), density, 0, pixels};
}

quint8 pngColorType(const QByteArray& png) {
    if (png.size() < 26) return 255;
    return quint8(png.at(25));
}

}  // namespace

class GeometryTest final : public QObject {
    Q_OBJECT

private slots:
    void twoSideBySideAlignedOpaqueMonitorsUseRgb32AndEncodeRgbPng() {
        const QImage left = patternImage(32, 24, QImage::Format_RGB32, 1);
        const QImage right = patternImage(32, 24, QImage::Format_RGB32, 2);
        const QList<CaptureFrame> frames{
            makeFrame("DP-1", QRectF(0, 0, 32, 24), left),
            makeFrame("DP-2", QRectF(32, 0, 32, 24), right),
        };
        Error error;
        const QImage composed = composeFrames(frames, QRectF(0, 0, 64, 24), 1000000, error);
        QVERIFY2(!error, qPrintable(error.message));
        QCOMPARE(composed.size(), QSize(64, 24));
        QCOMPARE(composed.format(), QImage::Format_RGB32);
        QVERIFY(!composed.hasAlphaChannel());
        for (int y = 0; y < 24; ++y) {
            for (int x = 0; x < 32; ++x) {
                QCOMPARE(composed.pixelColor(x, y), left.pixelColor(x, y));
                QCOMPARE(composed.pixelColor(x + 32, y), right.pixelColor(x, y));
            }
        }
        const QByteArray png = fastpng::encode(composed);
        QVERIFY(!png.isEmpty());
        QCOMPARE(pngColorType(png), quint8(2));
        QSize verified;
        QVERIFY(!inspectSanitizedPng(png, &verified));
        QCOMPARE(verified, QSize(64, 24));
        const QImage roundtrip = QImage::fromData(png, "PNG");
        QCOMPARE(roundtrip.size(), composed.size());
        QCOMPARE(roundtrip.convertToFormat(QImage::Format_RGB32), composed);
    }

    void twoSideBySideAllOpaqueAlphaFormatMonitorsUseRgb32() {
        // KWin, GNOME and Cinnamon frequently deliver 32-bit alpha formats whose
        // desktop pixels are all alpha == 255. Fully covered layouts still drop
        // the unused alpha channel so FastPng writes colorType=2 (RGB).
        for (const auto fmt : {QImage::Format_ARGB32, QImage::Format_ARGB32_Premultiplied,
                               QImage::Format_RGBA8888, QImage::Format_RGBA8888_Premultiplied}) {
            const QImage left = patternImage(19, 13, fmt, 3);
            const QImage right = patternImage(21, 13, fmt, 4);
            const QList<CaptureFrame> frames{
                makeFrame("DP-1", QRectF(0, 0, 19, 13), left),
                makeFrame("DP-2", QRectF(19, 0, 21, 13), right),
            };
            Error error;
            const QImage composed = composeFrames(frames, QRectF(0, 0, 40, 13), 1000000, error);
            QVERIFY2(!error, qPrintable(error.message));
            QCOMPARE(composed.format(), QImage::Format_RGB32);
            QVERIFY(!composed.hasAlphaChannel());
            for (int y = 0; y < 13; ++y) {
                for (int x = 0; x < 19; ++x)
                    QCOMPARE(composed.pixelColor(x, y), left.pixelColor(x, y));
                for (int x = 0; x < 21; ++x)
                    QCOMPARE(composed.pixelColor(x + 19, y), right.pixelColor(x, y));
            }
            const QByteArray png = fastpng::encode(composed);
            QCOMPARE(pngColorType(png), quint8(2));
        }
    }

    void threeSideBySideAlignedOpaqueMonitorsUseRgb32() {
        const QImage left = patternImage(20, 16, QImage::Format_RGB32, 5);
        const QImage mid = patternImage(24, 16, QImage::Format_RGB32, 6);
        const QImage right = patternImage(18, 16, QImage::Format_RGB32, 7);
        const QList<CaptureFrame> frames{
            makeFrame("DP-1", QRectF(-20, 0, 20, 16), left),
            makeFrame("DP-2", QRectF(0, 0, 24, 16), mid),
            makeFrame("DP-3", QRectF(24, 0, 18, 16), right),
        };
        Error error;
        const QImage composed = composeFrames(frames, QRectF(-20, 0, 62, 16), 1000000, error);
        QVERIFY2(!error, qPrintable(error.message));
        QCOMPARE(composed.size(), QSize(62, 16));
        QCOMPARE(composed.format(), QImage::Format_RGB32);
        QVERIFY(!composed.hasAlphaChannel());
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 20; ++x) QCOMPARE(composed.pixelColor(x, y), left.pixelColor(x, y));
            for (int x = 0; x < 24; ++x) QCOMPARE(composed.pixelColor(x + 20, y), mid.pixelColor(x, y));
            for (int x = 0; x < 18; ++x) QCOMPARE(composed.pixelColor(x + 44, y), right.pixelColor(x, y));
        }
    }

    void twoByTwoGridOpaqueMonitorsUseRgb32() {
        const QImage tl = patternImage(16, 12, QImage::Format_RGB32, 10);
        const QImage tr = patternImage(16, 12, QImage::Format_RGB32, 11);
        const QImage bl = patternImage(16, 12, QImage::Format_RGB32, 12);
        const QImage br = patternImage(16, 12, QImage::Format_RGB32, 13);
        const QList<CaptureFrame> frames{
            makeFrame("TL", QRectF(0, 0, 16, 12), tl),
            makeFrame("TR", QRectF(16, 0, 16, 12), tr),
            makeFrame("BL", QRectF(0, 12, 16, 12), bl),
            makeFrame("BR", QRectF(16, 12, 16, 12), br),
        };
        Error error;
        const QImage composed = composeFrames(frames, QRectF(0, 0, 32, 24), 1000000, error);
        QVERIFY2(!error, qPrintable(error.message));
        QCOMPARE(composed.size(), QSize(32, 24));
        QCOMPARE(composed.format(), QImage::Format_RGB32);
        QVERIFY(!composed.hasAlphaChannel());
        for (int y = 0; y < 12; ++y) {
            for (int x = 0; x < 16; ++x) {
                QCOMPARE(composed.pixelColor(x, y), tl.pixelColor(x, y));
                QCOMPARE(composed.pixelColor(x + 16, y), tr.pixelColor(x, y));
                QCOMPARE(composed.pixelColor(x, y + 12), bl.pixelColor(x, y));
                QCOMPARE(composed.pixelColor(x + 16, y + 12), br.pixelColor(x, y));
            }
        }
    }

    void mixedFractionalScaleFullyCoveredLayoutUsesRgb32() {
        // 125% left monitor (160x120 logical -> 200x150 physical) beside
        // 150% right monitor (160x120 logical -> 240x180 physical).
        const QImage left = patternImage(200, 150, QImage::Format_RGB32, 21);
        const QImage right = patternImage(240, 180, QImage::Format_RGB32, 22);
        const QList<CaptureFrame> frames{
            makeFrame("L", QRectF(0, 0, 160, 120), left, 1.25),
            makeFrame("R", QRectF(160, 0, 160, 120), right, 1.5),
        };
        Error error;
        const QImage composed = composeFrames(frames, QRectF(0, 0, 320, 120), 1000000, error);
        QVERIFY2(!error, qPrintable(error.message));
        QCOMPARE(composed.size(), QSize(480, 180));
        QCOMPARE(composed.format(), QImage::Format_RGB32);
        QVERIFY(!composed.hasAlphaChannel());
        // Right monitor is at native 1.5x density -> exact 1:1 pixel match.
        for (int y = 0; y < 180; ++y)
            for (int x = 0; x < 240; ++x)
                QCOMPARE(composed.pixelColor(x + 240, y), right.pixelColor(x, y));
    }

    void lShapedMixedSizeLayoutPreservesTransparentGap() {
        // 1080p-ratio left monitor beside 4K-ratio right monitor: uncovered bottom-left quadrant.
        const QImage small = patternImage(32, 18, QImage::Format_RGB32, 31);
        const QImage large = patternImage(64, 36, QImage::Format_RGB32, 32);
        const QList<CaptureFrame> frames{
            makeFrame("FHD", QRectF(0, 0, 32, 18), small),
            makeFrame("UHD", QRectF(32, 0, 64, 36), large),
        };
        Error error;
        const QImage composed = composeFrames(frames, QRectF(0, 0, 96, 36), 1000000, error);
        QVERIFY2(!error, qPrintable(error.message));
        QCOMPARE(composed.size(), QSize(96, 36));
        QCOMPARE(composed.format(), QImage::Format_ARGB32);
        QVERIFY(composed.hasAlphaChannel());
        // Covered monitors keep exact opaque pixels.
        for (int y = 0; y < 18; ++y)
            for (int x = 0; x < 32; ++x)
                QCOMPARE(composed.pixelColor(x, y), small.pixelColor(x, y));
        for (int y = 0; y < 36; ++y)
            for (int x = 0; x < 64; ++x)
                QCOMPARE(composed.pixelColor(x + 32, y), large.pixelColor(x, y));
        // Uncovered L-gap pixels must stay fully transparent (alpha == 0).
        for (int y = 18; y < 36; ++y) {
            for (int x = 0; x < 32; ++x) {
                QCOMPARE(qAlpha(composed.pixel(x, y)), 0);
                QCOMPARE(composed.pixel(x, y), QRgb(0));
            }
        }
        const QByteArray png = fastpng::encode(composed);
        QCOMPARE(pngColorType(png), quint8(6));
    }

    void disjointMonitorsWithGapPreserveTransparency() {
        const QImage left = patternImage(20, 16, QImage::Format_RGB32, 41);
        const QImage right = patternImage(20, 16, QImage::Format_RGB32, 42);
        const QList<CaptureFrame> frames{
            makeFrame("L", QRectF(0, 0, 20, 16), left),
            makeFrame("R", QRectF(26, 0, 20, 16), right),
        };
        Error error;
        const QImage composed = composeFrames(frames, QRectF(0, 0, 46, 16), 1000000, error);
        QVERIFY2(!error, qPrintable(error.message));
        QCOMPARE(composed.size(), QSize(46, 16));
        QCOMPARE(composed.format(), QImage::Format_ARGB32);
        QVERIFY(composed.hasAlphaChannel());
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 20; ++x) QCOMPARE(composed.pixelColor(x, y), left.pixelColor(x, y));
            for (int x = 20; x < 26; ++x) {
                QCOMPARE(qAlpha(composed.pixel(x, y)), 0);
                QCOMPARE(composed.pixel(x, y), QRgb(0));
            }
            for (int x = 26; x < 46; ++x) QCOMPARE(composed.pixelColor(x, y), right.pixelColor(x - 26, y));
        }
    }

    void semiTransparentFrameOnFullyCoveredLayoutPreservesAlpha() {
        const QImage left = patternImage(16, 12, QImage::Format_RGB32, 51);
        // Test both a pixel inside a 4-pixel word block (x=5) and a pixel in the
        // tail column (x=18, width=19 where 19 % 4 == 3) across ARGB32 and RGBA8888.
        for (const int alphaX : {5, 18}) {
            for (const auto fmt : {QImage::Format_ARGB32, QImage::Format_ARGB32_Premultiplied, QImage::Format_RGBA8888}) {
                QImage right = patternImage(19, 12, fmt, 52);
                const QColor semi(40, 120, 200, 128);
                right.setPixelColor(alphaX, 7, semi);
                right.setPixelColor(alphaX, 3, QColor(0, 0, 0, 0));
                const QList<CaptureFrame> frames{
                    makeFrame("L", QRectF(0, 0, 16, 12), left),
                    makeFrame("R", QRectF(16, 0, 19, 12), right),
                };
                Error error;
                const QImage composed = composeFrames(frames, QRectF(0, 0, 35, 12), 1000000, error);
                QVERIFY2(!error, qPrintable(error.message));
                QCOMPARE(composed.size(), QSize(35, 12));
                QCOMPARE(composed.format(), QImage::Format_ARGB32);
                QVERIFY(composed.hasAlphaChannel());
                QCOMPARE(qAlpha(composed.pixel(16 + alphaX, 3)), 0);
                const QColor got = composed.pixelColor(16 + alphaX, 7);
                QCOMPARE(got.alpha(), 128);
                // Allow ±1 from premultiplication roundtrip in QPainter SourceOver.
                QVERIFY(qAbs(got.red() - semi.red()) <= 1);
                QVERIFY(qAbs(got.green() - semi.green()) <= 1);
                QVERIFY(qAbs(got.blue() - semi.blue()) <= 1);
            }
        }
    }

    void singleMonitorPassThroughUnchanged() {
        // Contained selection preserves the frame's original format and pixels.
        const QImage rgb = patternImage(30, 20, QImage::Format_RGB32, 61);
        const QList<CaptureFrame> rgbFrames{makeFrame("ONE", QRectF(10, 20, 30, 20), rgb)};
        Error error;
        const QImage rgbCrop = composeFrames(rgbFrames, QRectF(15, 24, 12, 10), 1000000, error);
        QVERIFY2(!error, qPrintable(error.message));
        QCOMPARE(rgbCrop.format(), QImage::Format_RGB32);
        QCOMPARE(rgbCrop, rgb.copy(5, 4, 12, 10));

        QImage argb = patternImage(30, 20, QImage::Format_ARGB32, 62);
        argb.setPixelColor(6, 5, QColor(10, 20, 30, 96));
        const QList<CaptureFrame> argbFrames{makeFrame("ONE", QRectF(10, 20, 30, 20), argb)};
        const QImage argbCrop = composeFrames(argbFrames, QRectF(15, 24, 12, 10), 1000000, error);
        QVERIFY2(!error, qPrintable(error.message));
        QCOMPARE(argbCrop.format(), QImage::Format_ARGB32);
        QCOMPARE(argbCrop, argb.copy(5, 4, 12, 10));

        // Selection extending outside a single monitor into a layout gap keeps transparency.
        const QImage withGap = composeFrames(rgbFrames, QRectF(10, 20, 35, 20), 1000000, error);
        QVERIFY2(!error, qPrintable(error.message));
        QCOMPARE(withGap.size(), QSize(35, 20));
        QCOMPARE(withGap.format(), QImage::Format_ARGB32);
        QVERIFY(withGap.hasAlphaChannel());
        for (int y = 0; y < 20; ++y)
            for (int x = 30; x < 35; ++x)
                QCOMPARE(qAlpha(withGap.pixel(x, y)), 0);
    }
};

QTEST_GUILESS_MAIN(GeometryTest)
#include "test_geometry.moc"
