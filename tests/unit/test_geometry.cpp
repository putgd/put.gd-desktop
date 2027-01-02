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

    void frameCropRectUsesVerifiedDensityAndPinsFarEdge() {
        struct Case {
            const char* name;
            QRectF logical;
            QSize native;
            qreal density;
            QRectF selection;
            QRect expected;
        };
        const Case cases[] = {
            {"1080p@175 mid", {0, 0, 1097, 617}, {1920, 1080}, 1.75, {508, 268, 80, 80}, {889, 469, 140, 140}},
            {"1080p@175 corner", {0, 0, 1097, 617}, {1920, 1080}, 1.75, {1017, 537, 80, 80}, {1779, 939, 141, 141}},
            {"1080p@175 full", {0, 0, 1097, 617}, {1920, 1080}, 1.75, {0, 0, 1097, 617}, {0, 0, 1920, 1080}},
            {"1440p@150 mid", {0, 0, 1707, 960}, {2560, 1440}, 1.5, {800, 400, 80, 80}, {1200, 600, 120, 120}},
            {"1440p@150 corner", {0, 0, 1707, 960}, {2560, 1440}, 1.5, {1627, 880, 80, 80}, {2440, 1320, 120, 120}},
            {"1440p@150 full", {0, 0, 1707, 960}, {2560, 1440}, 1.5, {0, 0, 1707, 960}, {0, 0, 2560, 1440}},
            {"2256x1504@150 height", {0, 0, 1504, 1003}, {2256, 1504}, 1.5, {800, 400, 80, 80}, {1200, 600, 120, 120}},
            {"1366x768@250 full", {0, 0, 546, 307}, {1366, 768}, 2.5, {0, 0, 546, 307}, {0, 0, 1366, 768}},
            {"1080p@110 binary edge", {0, 0, 1745, 982}, {1920, 1080}, 1.1, {100, 100, 100, 100}, {110, 110, 110, 110}},
            {"1080p@115 binary edge", {0, 0, 1670, 939}, {1920, 1080}, 1.15, {100, 100, 100, 100}, {115, 115, 115, 115}},
            {"width-derived density", {0, 0, 1707, 960}, {2560, 1440}, 2560.0 / 1707.0, {800, 400, 80, 80}, {1199, 600, 121, 120}},
            {"1080p@float32_4/3", {0, 0, 1440, 810}, {1920, 1080}, qreal(float(4.0 / 3.0)), {300, 150, 60, 60}, {400, 200, 80, 80}},
            {"mismatched density", {0, 0, 960, 540}, {1920, 1080}, 1.0, {100, 50, 40, 30}, {200, 100, 80, 60}},
        };
        for (const auto& c : cases) {
            const CaptureFrame frame{"DP-1", c.logical, QRect(QPoint(0, 0), c.native), c.density, 0, {}};
            QVERIFY2(frameCropRect(frame, c.selection) == c.expected, c.name);
        }
        const QImage full = patternImage(2560, 1440, QImage::Format_RGB32, 7);
        const QList<CaptureFrame> frames{makeFrame("DP-1", QRectF(0, 0, 1707, 960), full, 1.5)};
        Error error;
        const QImage whole = composeFrames(frames, QRectF(0, 0, 1707, 960), 10000000, error);
        QVERIFY2(!error, qPrintable(error.message));
        QCOMPARE(whole.size(), QSize(2560, 1440));
        QCOMPARE(whole.pixelColor(2559, 1439), full.pixelColor(2559, 1439));
        const QImage mid = composeFrames(frames, QRectF(800, 400, 80, 80), 10000000, error);
        QVERIFY2(!error, qPrintable(error.message));
        QCOMPARE(mid.size(), QSize(120, 120));
        QCOMPARE(mid.pixelColor(0, 0), full.pixelColor(1200, 600));
    }

};

QTEST_GUILESS_MAIN(GeometryTest)
#include "test_geometry.moc"
