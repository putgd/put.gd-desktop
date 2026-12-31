#include "core/ArtifactStore.h"
#include "core/FastPng.h"
#include "core/ImageFormat.h"
#include "core/PreviewSize.h"
#include "core/SanitizedPng.h"
#include <QBuffer>
#include <QByteArrayView>
#include <QColorSpace>
#include <QCryptographicHash>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QImageReader>
#include <QRgba64>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>
#include <QtEndian>
#include <atomic>
#include <cstring>
#include <vector>
#include <zlib.h>

using namespace putgd;

namespace {

class ShortWriteDevice final : public QIODevice {
public:
    explicit ShortWriteDevice(qint64 limit) : limit_(limit) {}
    bool isSequential() const override { return true; }
protected:
    qint64 readData(char*, qint64) override { return -1; }
    qint64 writeData(const char*, qint64 count) override {
        if (written_ + count > limit_) return -1;
        written_ += count;
        return count;
    }
private:
    qint64 limit_ = 0;
    qint64 written_ = 0;
};

class BoundedHashFile final : public QFile {
public:
    BoundedHashFile(const QString& path, qint64 bound, const std::atomic<bool>& abandon)
        : QFile(path), bound_(bound), abandon_(abandon) {}
    bool exceeded() const { return exceeded_; }
    QByteArray inlineHash() const { return hashValid_ ? hash_.result().toHex() : QByteArray{}; }
    qint64 hashedBytes() const { return hashedBytes_; }
protected:
    qint64 writeData(const char* bytes, qint64 count) override {
        if (abandon_.load()) return -1;
        const qint64 at = pos();
        if (count < 0 || at < 0 || at > bound_ || count > bound_ - at) { exceeded_ = true; return -1; }
        if (at != hashedBytes_) hashValid_ = false;
        const qint64 written = QFile::writeData(bytes, count);
        if (written > 0 && hashValid_) {
            hash_.addData(QByteArrayView(bytes, qsizetype(written)));
            hashedBytes_ += written;
        }
        return written;
    }
private:
    qint64 bound_;
    const std::atomic<bool>& abandon_;
    bool exceeded_ = false;
    QCryptographicHash hash_{QCryptographicHash::Sha256};
    qint64 hashedBytes_ = 0;
    bool hashValid_ = true;
};

QByteArray pngChunk(const char* type, const QByteArray& payload) {
    QByteArray out;
    char len[4];
    qToBigEndian<quint32>(quint32(payload.size()), len);
    out.append(len, 4);
    out.append(type, 4);
    out.append(payload);
    uLong c = ::crc32(0L, Z_NULL, 0);
    c = ::crc32(c, reinterpret_cast<const Bytef*>(out.constData() + 4), uInt(payload.size() + 4));
    char sum[4];
    qToBigEndian<quint32>(quint32(c), sum);
    out.append(sum, 4);
    return out;
}

QByteArray insertBeforeIend(const QByteArray& png, const QByteArray& extra) {
    return png.left(png.size() - 12) + extra + png.right(12);
}

QImage makeUiTile(int w, int h, QImage::Format fmt) {
    QImage img(w, h, fmt);
    if (fmt == QImage::Format_Grayscale8) {
        for (int y = 0; y < h; ++y) {
            auto* row = img.scanLine(y);
            for (int x = 0; x < w; ++x) row[x] = quint8((y < h / 3) ? 240 : (x % 17 == 0 ? 32 : 248));
        }
        return img;
    }
    img.fill(Qt::white);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const bool bar = y < h / 5;
            const bool stripe = (x % 11 == 0) && (y % 5 == 0);
            const int a = img.hasAlphaChannel() ? ((x + y == 0) ? 0 : (bar ? 180 : 255)) : 255;
            const QRgb c = bar ? qRgba(34, 40, 49, a)
                               : (stripe ? qRgba(59, 130, 246, a) : qRgba(246, 247, 249, a));
            img.setPixel(x, y, c);
        }
    }
    return img;
}

QImage makePhotoTile(int w, int h, QImage::Format fmt) {
    QImage img(w, h, fmt);
    quint32 rng = 0x9e3779b9U;
    auto next = [&]() {
        rng ^= rng << 13;
        rng ^= rng >> 17;
        rng ^= rng << 5;
        return rng;
    };
    if (fmt == QImage::Format_Grayscale8) {
        for (int y = 0; y < h; ++y) {
            auto* row = img.scanLine(y);
            for (int x = 0; x < w; ++x) row[x] = quint8((x * 5 + y * 3 + int(next() % 17U)) & 255);
        }
        return img;
    }
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const int r = (x * 7 + y * 3 + int(next() % 15U)) & 255;
            const int g = (x * 3 + y * 11 + int(next() % 15U)) & 255;
            const int b = (x * 5 + y * 7 + int(next() % 15U)) & 255;
            const int a = img.hasAlphaChannel() ? int((x * 13 + y * 7) & 255) : 255;
            if (fmt == QImage::Format_RGBA8888) {
                auto* px = img.scanLine(y) + qsizetype(x) * 4;
                px[0] = quint8(r);
                px[1] = quint8(g);
                px[2] = quint8(b);
                px[3] = quint8(a);
            } else {
                img.setPixel(x, y, qRgba(r, g, b, a));
            }
        }
    }
    return img;
}

QImage decodePng(const QByteArray& bytes) {
    QBuffer buf;
    buf.setData(bytes);
    if (!buf.open(QIODevice::ReadOnly)) return {};
    QImageReader reader(&buf, "png");
    reader.setAutoDetectImageFormat(false);
    return reader.read();
}

}  // namespace

class FastPngTest : public QObject {
    Q_OBJECT
private slots:
    void losslessAcrossFormatsDimensionsAndProfiles() {
        const QList<QImage::Format> formats = {
            QImage::Format_RGB32,
            QImage::Format_ARGB32,
            QImage::Format_RGBA8888,
            QImage::Format_RGBX8888,
            QImage::Format_RGB888,
            QImage::Format_Grayscale8,
        };
        const QList<QSize> sizes = {{1, 1}, {1, 7}, {7, 1}, {13, 19}, {65, 37}};

        for (const auto fmt : formats) {
            for (const auto& sz : sizes) {
                for (const bool photo : {false, true}) {
                    QImage src = photo ? makePhotoTile(sz.width(), sz.height(), fmt)
                                       : makeUiTile(sz.width(), sz.height(), fmt);
                    src.setText("Comment", "CANARY-TEXT");
                    // Test both untagged and explicit sRGB: both take the FastPng path.
                    if (photo) src.setColorSpace(QColorSpace(QColorSpace::SRgb));
                    src.setDotsPerMeterX(4321);

                    const QByteArray png = fastpng::encode(src, {.scrubTransparentRgb = false});
                    QVERIFY2(!png.isEmpty(), qPrintable(QString("fmt=%1 %2x%3").arg(int(fmt)).arg(sz.width()).arg(sz.height())));
                    QSize inspected;
                    QVERIFY(!inspectSanitizedPng(png, &inspected));
                    QCOMPARE(inspected, sz);
                    QVERIFY(!png.contains("CANARY-TEXT"));
                    QVERIFY(!png.contains("iCCP"));
                    QVERIFY(!png.contains("pHYs"));

                    const QImage decoded = decodePng(png);
                    QCOMPARE(decoded.size(), sz);
                    if (fmt == QImage::Format_Grayscale8) {
                        const QImage a = decoded.convertToFormat(QImage::Format_Grayscale8);
                        for (int y = 0; y < sz.height(); ++y) {
                            QCOMPARE(std::memcmp(a.constScanLine(y), src.constScanLine(y), size_t(sz.width())), 0);
                        }
                    } else if (src.hasAlphaChannel()) {
                        const QImage a = decoded.convertToFormat(QImage::Format_ARGB32);
                        const QImage b = src.convertToFormat(QImage::Format_ARGB32);
                        for (int y = 0; y < sz.height(); ++y) {
                            QCOMPARE(std::memcmp(a.constScanLine(y), b.constScanLine(y), size_t(sz.width()) * 4), 0);
                        }
                    } else {
                        const QImage a = decoded.convertToFormat(QImage::Format_RGB32);
                        const QImage b = src.convertToFormat(QImage::Format_RGB32);
                        for (int y = 0; y < sz.height(); ++y) {
                            QCOMPARE(std::memcmp(a.constScanLine(y), b.constScanLine(y), size_t(sz.width()) * 4), 0);
                        }
                    }
                }
            }
        }
    }

    void lossless4kUiAndPhoto() {
        // Fast synthetic 4K images (no QPainter overhead) verifying both adaptive branches at 4K.
        QImage ui(3840, 2160, QImage::Format_RGB32);
        ui.fill(qRgb(246, 247, 249));
        for (int y = 0; y < 80; ++y) {
            auto* row = reinterpret_cast<QRgb*>(ui.scanLine(y));
            for (int x = 0; x < 3840; ++x) row[x] = qRgb(32, 36, 44);
        }
        for (int y = 200; y < 2000; y += 32) {
            auto* row = reinterpret_cast<QRgb*>(ui.scanLine(y));
            for (int x = 100; x < 3700; x += 9) row[x] = qRgb(34, 40, 49);
        }
        const QByteArray uiPng = fastpng::encode(ui);
        QVERIFY(!uiPng.isEmpty());
        QSize uiSize;
        QVERIFY(!inspectSanitizedPng(uiPng, &uiSize));
        QCOMPARE(uiSize, QSize(3840, 2160));
        QCOMPARE(decodePng(uiPng).convertToFormat(QImage::Format_RGB32), ui);

        QImage photo(3840, 2160, QImage::Format_RGB32);
        for (int y = 0; y < 2160; ++y) {
            auto* row = reinterpret_cast<QRgb*>(photo.scanLine(y));
            for (int x = 0; x < 3840; ++x) {
                row[x] = qRgb((x * 3 + y) & 255, (x + y * 5) & 255, ((x ^ y) + y) & 255);
            }
        }
        const QByteArray photoPng = fastpng::encode(photo);
        QVERIFY(!photoPng.isEmpty());
        QSize photoSize;
        QVERIFY(!inspectSanitizedPng(photoPng, &photoSize));
        QCOMPARE(photoSize, QSize(3840, 2160));
        QCOMPARE(decodePng(photoPng).convertToFormat(QImage::Format_RGB32), photo);
    }

    void scrubTransparentRgbAndShortWriteFailure() {
        QImage alpha(17, 11, QImage::Format_ARGB32);
        alpha.fill(qRgba(200, 100, 50, 0));
        alpha.setPixel(3, 4, qRgba(10, 20, 30, 1));
        alpha.setPixel(7, 5, qRgba(40, 50, 60, 128));
        alpha.setPixel(16, 10, qRgba(70, 80, 90, 255));

        const QByteArray raw = fastpng::encode(alpha, {.scrubTransparentRgb = false});
        QVERIFY(sanitizePngBytes(raw, alpha).isEmpty());

        const QByteArray scrubbed = fastpng::encode(alpha, {.scrubTransparentRgb = true});
        QVERIFY(!scrubbed.isEmpty());
        const QImage decoded = decodePng(scrubbed).convertToFormat(QImage::Format_ARGB32);
        QCOMPARE(decoded.pixel(0, 0), 0u);
        QCOMPARE(decoded.pixel(3, 4), qRgba(10, 20, 30, 1));
        QCOMPARE(decoded.pixel(7, 5), qRgba(40, 50, 60, 128));
        QCOMPARE(decoded.pixel(16, 10), qRgba(70, 80, 90, 255));
        QCOMPARE(sanitizePngBytes(scrubbed, decoded), scrubbed);

        // Simulated disk full / quota truncation mid-stream must fail cleanly.
        ShortWriteDevice tiny(16);
        QVERIFY(tiny.open(QIODevice::WriteOnly));
        QVERIFY(!fastpng::write(tiny, alpha));
        ShortWriteDevice mid(64);
        QVERIFY(mid.open(QIODevice::WriteOnly));
        QVERIFY(!fastpng::write(mid, makePhotoTile(64, 64, QImage::Format_RGB32)));
        QVERIFY(fastpng::encode(QImage()).isEmpty());
    }

    void streamingBoundedUnbufferedScrollCaptureWriteAndSha256() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        constexpr int width = 480;
        constexpr int height = 2400;
        const qint64 raw = qint64(height) * qint64(width) * 4;
        const qint64 fullBound = raw + raw / 1000 + height + 65536;

        for (const bool photo : {false, true}) {
            std::vector<QRgb> backing(size_t(width) * size_t(height));
            if (photo) {
                quint32 rng = 0x9e3779b9U;
                for (int y = 0; y < height; ++y) {
                    QRgb* row = backing.data() + size_t(y) * size_t(width);
                    for (int x = 0; x < width; ++x) {
                        rng ^= rng << 13;
                        rng ^= rng >> 17;
                        rng ^= rng << 5;
                        row[x] = qRgb((x * 7 + y * 3 + int(rng % 15U)) & 255,
                                      (x * 3 + y * 11 + int(rng % 15U)) & 255,
                                      (x * 5 + y * 7 + int(rng % 15U)) & 255);
                    }
                }
            } else {
                for (int y = 0; y < height; ++y) {
                    QRgb* row = backing.data() + size_t(y) * size_t(width);
                    const bool header = (y % 400) < 48;
                    const bool rule = (y % 32) == 0;
                    for (int x = 0; x < width; ++x) {
                        if (header) row[x] = qRgb(34, 40, 49);
                        else if (rule && x >= 24 && x < width - 24 && (x % 9) < 4) row[x] = qRgb(34, 40, 49);
                        else row[x] = qRgb(246, 247, 249);
                    }
                }
            }
            // Mirrors ScrollCapture.cpp's non-owning RGB32 view over mapped spool pages.
            const QImage view(reinterpret_cast<const uchar*>(backing.data()), width, height,
                              qsizetype(width) * 4, QImage::Format_RGB32);
            const QString outPath = dir.filePath(photo ? "scroll-photo.png" : "scroll-ui.png");

            std::atomic<bool> abandon{false};
            BoundedHashFile out(outPath, fullBound, abandon);
            QVERIFY(out.open(QIODevice::WriteOnly | QIODevice::Unbuffered));
            fastpng::Options scrollOpts;
            scrollOpts.zlibLevel = 4;
            QVERIFY(fastpng::write(out, view, scrollOpts));
            QVERIFY(out.flush());
            const qint64 bytes = out.size();
            const QByteArray streamedSha = out.inlineHash();
            const qint64 hashedBytes = out.hashedBytes();
            out.close();

            QCOMPARE(out.error(), QFileDevice::NoError);
            QVERIFY(!out.exceeded());
            QVERIFY(bytes >= 59);
            QCOMPARE(hashedBytes, bytes);
            QCOMPARE(streamedSha.size(), 64);

            QFile check(outPath);
            QVERIFY(check.open(QIODevice::ReadOnly));
            const QByteArray diskBytes = check.readAll();
            QCOMPARE(qint64(diskBytes.size()), bytes);
            QCOMPARE(streamedSha, QCryptographicHash::hash(diskBytes, QCryptographicHash::Sha256).toHex());

            QSize inspected;
            QVERIFY(!inspectSanitizedPng(diskBytes, &inspected));
            QCOMPARE(inspected, QSize(width, height));

            const QImage decoded = decodePng(diskBytes).convertToFormat(QImage::Format_RGB32);
            QCOMPARE(decoded.size(), QSize(width, height));
            for (int y = 0; y < height; ++y) {
                QCOMPARE(std::memcmp(decoded.constScanLine(y), view.constScanLine(y), size_t(width) * 4), 0);
            }

            if (photo) {
                // Tight bound triggers exceeded() mid-stream across multi-chunk IDAT output.
                const qint64 tightBound = bytes / 2;
                const QString cappedPath = dir.filePath("scroll-capped.png");
                BoundedHashFile capped(cappedPath, tightBound, abandon);
                QVERIFY(capped.open(QIODevice::WriteOnly | QIODevice::Unbuffered));
                QVERIFY(!fastpng::write(capped, view, scrollOpts));
                QVERIFY(capped.exceeded());
                QVERIFY(capped.size() <= tightBound);
                capped.close();

                // Abandon aborts immediately without reporting input_excessive.
                abandon.store(true);
                const QString abortedPath = dir.filePath("scroll-aborted.png");
                BoundedHashFile aborted(abortedPath, fullBound, abandon);
                QVERIFY(aborted.open(QIODevice::WriteOnly | QIODevice::Unbuffered));
                QVERIFY(!fastpng::write(aborted, view, scrollOpts));
                QVERIFY(!aborted.exceeded());
                aborted.close();
            }
        }
    }

    void customZlibLevelIsLosslessAndLeavesDefaultUnchanged() {
        const QList<QImage> samples = {
            makeUiTile(128, 96, QImage::Format_RGB32),
            makePhotoTile(128, 96, QImage::Format_RGB32),
            makePhotoTile(65, 37, QImage::Format_ARGB32),
        };
        for (const QImage& img : samples) {
            const QByteArray defaultPng = fastpng::encode(img);
            const QByteArray explicitZero = fastpng::encode(img, {.zlibLevel = 0});
            const QByteArray negativeLevel = fastpng::encode(img, {.zlibLevel = -1});
            const QByteArray levelOne = fastpng::encode(img, {.zlibLevel = 1});
            QVERIFY(!defaultPng.isEmpty());
            QCOMPARE(explicitZero, defaultPng);
            QCOMPARE(negativeLevel, defaultPng);
            QCOMPARE(levelOne, defaultPng);

            const QByteArray levelFour = fastpng::encode(img, {.zlibLevel = 4});
            QVERIFY(!levelFour.isEmpty());
            QSize inspected;
            QVERIFY(!inspectSanitizedPng(levelFour, &inspected));
            QCOMPARE(inspected, img.size());
            const QImage decodedFour = decodePng(levelFour).convertToFormat(img.format());
            QCOMPARE(decodedFour.size(), img.size());
            for (int y = 0; y < img.height(); ++y) {
                QCOMPARE(std::memcmp(decodedFour.constScanLine(y), img.constScanLine(y), size_t(img.width()) * 4), 0);
            }

            const QByteArray levelNine = fastpng::encode(img, {.zlibLevel = 9});
            const QByteArray clampedHigh = fastpng::encode(img, {.zlibLevel = 99});
            QVERIFY(!levelNine.isEmpty());
            QCOMPARE(clampedHigh, levelNine);
            QSize clampedInspected;
            QVERIFY(!inspectSanitizedPng(clampedHigh, &clampedInspected));
            QCOMPARE(clampedInspected, img.size());
            const QImage decodedHigh = decodePng(clampedHigh).convertToFormat(img.format());
            QCOMPARE(decodedHigh.size(), img.size());
            for (int y = 0; y < img.height(); ++y) {
                QCOMPARE(std::memcmp(decodedHigh.constScanLine(y), img.constScanLine(y), size_t(img.width()) * 4), 0);
            }
        }
    }

    void sanitizedPngRejectsHiddenAlphaAtEveryLaneAndBadChunks() {
        for (const auto fmt : {QImage::Format_ARGB32, QImage::Format_RGBA8888}) {
            // Odd width 15 exercises 4-pixel 64-bit fast path AND tail pixels.
            QImage clean(15, 7, fmt);
            clean.fill(0);
            for (int y = 0; y < 7; ++y) {
                for (int x = 0; x < 15; ++x) {
                    const int a = (x % 3 == 0) ? 0 : (x % 3 == 1 ? 1 : 255);
                    const int r = a ? 12 : 0, g = a ? 34 : 0, b = a ? 56 : 0;
                    if (fmt == QImage::Format_RGBA8888) {
                        auto* px = clean.scanLine(y) + qsizetype(x) * 4;
                        px[0] = quint8(r); px[1] = quint8(g); px[2] = quint8(b); px[3] = quint8(a);
                    } else {
                        clean.setPixel(x, y, qRgba(r, g, b, a));
                    }
                }
            }
            const QByteArray basePng = fastpng::encode(clean, {.scrubTransparentRgb = false});
            QCOMPARE(sanitizePngBytes(basePng, clean), basePng);

            // Ancillary chunk is stripped and output matches clean basePng byte-for-byte.
            const QByteArray withMeta = insertBeforeIend(basePng, pngChunk("tEXt", QByteArray("Comment\0secret", 14)));
            QCOMPARE(sanitizePngBytes(withMeta, clean), basePng);
            QCOMPARE(inspectSanitizedPng(withMeta).code, QString("edit_output_invalid"));

            // Bad CRC, trailing bytes, unexpected critical chunk all rejected.
            QByteArray badCrc = basePng;
            badCrc[badCrc.size() - 15] = char(badCrc[badCrc.size() - 15] ^ 0x01);
            QVERIFY(sanitizePngBytes(badCrc, clean).isEmpty());
            QCOMPARE(inspectSanitizedPng(badCrc).code, QString("edit_output_invalid"));
            QVERIFY(sanitizePngBytes(basePng + "x", clean).isEmpty());
            QVERIFY(sanitizePngBytes(insertBeforeIend(basePng, pngChunk("PLTE", QByteArray(3, '\0'))), clean).isEmpty());

            // Hidden RGB under alpha == 0 rejected at every lane position (0..14).
            for (const int badX : {0, 1, 2, 3, 4, 7, 11, 12, 13, 14}) {
                QImage dirty = clean.copy();
                if (fmt == QImage::Format_RGBA8888) {
                    auto* px = dirty.scanLine(3) + qsizetype(badX) * 4;
                    px[0] = 0; px[1] = 0; px[2] = 1; px[3] = 0;
                } else {
                    dirty.setPixel(badX, 3, qRgba(0, 0, 1, 0));
                }
                const QByteArray dirtyPng = fastpng::encode(dirty, {.scrubTransparentRgb = false});
                QVERIFY2(sanitizePngBytes(dirtyPng, dirty).isEmpty(),
                         qPrintable(QString("failed to reject hidden alpha at x=%1 fmt=%2").arg(badX).arg(int(fmt))));
            }
        }
    }

    void preservesNonSrgbIccProfileAndStripsWhenRequested() {
        QImage p3 = makePhotoTile(24, 16, QImage::Format_RGB32);
        p3.setColorSpace(QColorSpace(QColorSpace::DisplayP3));
        p3.setText("Comment", "CANARY-P3");

        // Default options preserve non-sRGB ICC profile via Qt fallback.
        const QByteArray preserved = fastpng::encode(p3);
        QVERIFY(!preserved.isEmpty());
        QVERIFY(preserved.contains("iCCP"));
        const QImage decPreserved = decodePng(preserved);
        QVERIFY(decPreserved.colorSpace().isValid());
        QVERIFY(decPreserved.colorSpace() != QColorSpace(QColorSpace::SRgb));
        QCOMPARE(decPreserved.colorSpace().primaries(), QColorSpace::Primaries::DciP3D65);
        const QImage a = decPreserved.convertToFormat(QImage::Format_RGB32);
        for (int y = 0; y < p3.height(); ++y) {
            QCOMPARE(std::memcmp(a.constScanLine(y), p3.constScanLine(y), size_t(p3.width()) * 4), 0);
        }

        // stripTextMetadata preserves Display P3 profile while stripping text chunks.
        const QByteArray noText = fastpng::encode(p3, {.stripTextMetadata = true});
        QVERIFY(!noText.isEmpty());
        QVERIFY(noText.contains("iCCP"));
        QVERIFY(!noText.contains("CANARY-P3"));
        const QImage decNoText = decodePng(noText);
        QVERIFY(decNoText.colorSpace().isValid());
        QCOMPARE(decNoText.colorSpace().primaries(), QColorSpace::Primaries::DciP3D65);
        QVERIFY(decNoText.textKeys().isEmpty());

        // stripColorProfile takes FastPng and emits only IHDR/IDAT/IEND.
        const QByteArray stripped = fastpng::encode(p3, {.stripColorProfile = true, .stripTextMetadata = true});
        QVERIFY(!stripped.isEmpty());
        QVERIFY(!stripped.contains("iCCP"));
        QVERIFY(!stripped.contains("CANARY-P3"));
        QVERIFY(!inspectSanitizedPng(stripped));
    }

    void preservesHighBitDepthFormats() {
        QImage rgba64(11, 9, QImage::Format_RGBA64);
        for (int y = 0; y < 9; ++y) {
            auto* row = reinterpret_cast<QRgba64*>(rgba64.scanLine(y));
            for (int x = 0; x < 11; ++x) {
                row[x] = qRgba64(quint16(0x1234 + x * 131), quint16(0x5678 + y * 257),
                                 quint16(0x9abc - x * 73), quint16(x == 0 && y == 0 ? 0xdef0 : 0xffff));
            }
        }
        const QByteArray png64 = fastpng::encode(rgba64);
        QVERIFY(!png64.isEmpty());
        const QImage dec64 = decodePng(png64);
        QCOMPARE(dec64.format(), QImage::Format_RGBA64);
        QCOMPARE(dec64.size(), rgba64.size());
        for (int y = 0; y < 9; ++y) {
            QCOMPARE(std::memcmp(dec64.constScanLine(y), rgba64.constScanLine(y), size_t(11) * sizeof(QRgba64)), 0);
        }

        QImage gray16(7, 5, QImage::Format_Grayscale16);
        for (int y = 0; y < 5; ++y) {
            auto* row = reinterpret_cast<quint16*>(gray16.scanLine(y));
            for (int x = 0; x < 7; ++x) row[x] = quint16(0x1234 + x * 419 + y * 1021);
        }
        const QByteArray png16 = fastpng::encode(gray16);
        QVERIFY(!png16.isEmpty());
        const QImage dec16 = decodePng(png16);
        QCOMPARE(dec16.format(), QImage::Format_Grayscale16);
        for (int y = 0; y < 5; ++y) {
            QCOMPARE(std::memcmp(dec16.constScanLine(y), gray16.constScanLine(y), size_t(7) * sizeof(quint16)), 0);
        }
    }

    void highDetailPreviewPreserves1280pxResolution() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ArtifactStore store(dir.filePath("spool"));
        // High-frequency 1600x900 PNG: High detail preview must keep 1280x720 resolution.
        QImage src(1600, 900, QImage::Format_RGB32);
        for (int y = 0; y < 900; ++y) {
            auto* row = reinterpret_cast<QRgb*>(src.scanLine(y));
            for (int x = 0; x < 1600; ++x) {
                const bool ink = ((x + y) % 3 == 0) || (x % 7 == 0 && y % 5 == 0);
                row[x] = ink ? qRgb((x * 13) & 255, (y * 7) & 255, 40) : qRgb(245, 246, 248);
            }
        }
        Artifact a;
        a.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        a.path = dir.filePath("compact-original");
        a.category = "images";
        QVERIFY(src.save(a.path, "PNG"));

        const QString thumb = store.preview(a, 16 * 1024 * 1024, 1600 * 900, true);
        QVERIFY(!thumb.isEmpty());
        QCOMPARE(QImage(thumb).size(), QSize(256, 144));
        const QString detail = dir.filePath("previews/detail/" + a.id + ".png");
        QVERIFY(QFileInfo::exists(detail));
        QCOMPARE(QImage(detail).size(), QSize(1280, 720));
    }

    void sixteenBitPreviewIsEncodedAsEightBit() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        ArtifactStore store(dir.filePath("spool"));

        QImage src(1280, 720, QImage::Format_RGBA64);
        for (int y = 0; y < 720; ++y) {
            auto* row = reinterpret_cast<QRgba64*>(src.scanLine(y));
            for (int x = 0; x < 1280; ++x) {
                row[x] = qRgba64(quint16((x * 51) & 0xffff), quint16((y * 89) & 0xffff),
                                 quint16(((x + y) * 37) & 0xffff), 0xffff);
            }
        }
        const QByteArray srcPng = fastpng::encode(src);
        QVERIFY(srcPng.size() > 25);
        QCOMPARE(quint8(srcPng[24]), quint8(16));

        Artifact a;
        a.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        a.path = dir.filePath("source-16bit");
        a.category = "images";
        QFile f(a.path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        QCOMPARE(f.write(srcPng), qint64(srcPng.size()));
        f.close();

        const QString thumb = store.preview(a, 16 * 1024 * 1024, 1280 * 720, true);
        QVERIFY(!thumb.isEmpty());
        const QString detail = dir.filePath("previews/detail/" + a.id + ".png");
        QVERIFY(QFileInfo::exists(detail));

        auto readBitDepth = [](const QString& path) -> int {
            QFile file(path);
            if (!file.open(QIODevice::ReadOnly)) return -1;
            const QByteArray hdr = file.read(29);
            return hdr.size() >= 25 ? int(quint8(hdr[24])) : -1;
        };
        QCOMPARE(readBitDepth(thumb), 8);
        QCOMPARE(readBitDepth(detail), 8);
        QVERIFY(QFileInfo(detail).size() > 0);
        QVERIFY(QFileInfo(detail).size() <= preview::maxBytes);
        QCOMPARE(QImage(detail).size(), QSize(1280, 720));

        // 16-bit Display P3 with forceEightBit keeps Display P3 iCCP while downconverting to 8-bit.
        QImage p3Sixteen = src.copy(0, 0, 16, 12);
        p3Sixteen.setColorSpace(QColorSpace(QColorSpace::DisplayP3));
        const QByteArray p3Eight = fastpng::encode(p3Sixteen, {.stripTextMetadata = true, .forceEightBit = true});
        QVERIFY(p3Eight.size() > 25);
        QCOMPARE(quint8(p3Eight[24]), quint8(8));
        QVERIFY(p3Eight.contains("iCCP"));
    }

    void magicFormatHintsAndFallbacks() {
        QCOMPARE(magicImageFormatHint(QByteArray("\x89PNG\r\n\x1a\n", 8)), QByteArray("png"));
        QCOMPARE(magicImageFormatHint(QByteArray("\xff\xd8\xff\xe0", 4)), QByteArray("jpeg"));
        QCOMPARE(magicImageFormatHint(QByteArray("RIFF\x12\x00\x00\x00WEBP", 12)), QByteArray("webp"));
        QCOMPARE(magicImageFormatHint(QByteArray("GIF89a", 6)), QByteArray("gif"));
        QCOMPARE(magicImageFormatHint(QByteArray("GIF87a", 6)), QByteArray("gif"));
        QCOMPARE(magicImageFormatHint(QByteArray("BM\x00\x00", 4)), QByteArray("bmp"));
        QVERIFY(magicImageFormatHint(QByteArray("RIFF\x12\x00\x00\x00WAVE", 12)).isEmpty());
        QVERIFY(magicImageFormatHint(QByteArray("P6\n2 2\n255\n", 11)).isEmpty());
        QVERIFY(magicImageFormatHint(QByteArray("<svg></svg>", 11)).isEmpty());
        QVERIFY(magicImageFormatHint(QByteArray()).isEmpty());
    }

    void sanitizedPngInspectorValidatesIhdr() {
        const auto makeRawPng = [](quint32 w, quint32 h, quint8 bitDepth, quint8 colorType,
                                   quint8 comp, quint8 filter, quint8 interlace,
                                   const QByteArray& beforeIdat = {}, const QByteArray& afterIdat = {}) {
            QByteArray ihdr(13, '\0');
            qToBigEndian<quint32>(w, ihdr.data());
            qToBigEndian<quint32>(h, ihdr.data() + 4);
            ihdr[8] = char(bitDepth);
            ihdr[9] = char(colorType);
            ihdr[10] = char(comp);
            ihdr[11] = char(filter);
            ihdr[12] = char(interlace);
            QByteArray out("\x89PNG\r\n\x1a\n", 8);
            out.append(pngChunk("IHDR", ihdr));
            out.append(beforeIdat);
            out.append(pngChunk("IDAT", QByteArray(1, '\0')));
            out.append(afterIdat);
            out.append(pngChunk("IEND", {}));
            return out;
        };

        // Valid 16-bit RGBA64, 1-bit grayscale, and indexed-color with PLTE pass.
        QSize size;
        QVERIFY(!inspectSanitizedPng(makeRawPng(11, 9, 16, 6, 0, 0, 0), &size));
        QCOMPARE(size, QSize(11, 9));
        QVERIFY(!inspectSanitizedPng(makeRawPng(8, 8, 1, 0, 0, 0, 0), &size));
        QCOMPARE(size, QSize(8, 8));
        QVERIFY(!inspectSanitizedPng(makeRawPng(4, 4, 4, 3, 0, 0, 1, pngChunk("PLTE", QByteArray(6, '\0'))), &size));
        QCOMPARE(size, QSize(4, 4));

        // Invalid compression, filter, interlace, (colorType, bitDepth) combinations,
        // missing/malformed PLTE, and pre-IDAT chunks placed after IDAT all fail.
        QCOMPARE(inspectSanitizedPng(makeRawPng(4, 4, 8, 6, 1, 0, 0)).code, QString("edit_output_invalid"));
        QCOMPARE(inspectSanitizedPng(makeRawPng(4, 4, 8, 6, 0, 1, 0)).code, QString("edit_output_invalid"));
        QCOMPARE(inspectSanitizedPng(makeRawPng(4, 4, 8, 6, 0, 0, 2)).code, QString("edit_output_invalid"));
        QCOMPARE(inspectSanitizedPng(makeRawPng(4, 4, 1, 6, 0, 0, 0)).code, QString("edit_output_invalid"));
        QCOMPARE(inspectSanitizedPng(makeRawPng(4, 4, 4, 2, 0, 0, 0)).code, QString("edit_output_invalid"));
        QCOMPARE(inspectSanitizedPng(makeRawPng(4, 4, 16, 3, 0, 0, 0, pngChunk("PLTE", QByteArray(3, '\0')))).code, QString("edit_output_invalid"));
        QCOMPARE(inspectSanitizedPng(makeRawPng(4, 4, 8, 5, 0, 0, 0)).code, QString("edit_output_invalid"));
        QCOMPARE(inspectSanitizedPng(makeRawPng(4, 4, 8, 3, 0, 0, 0)).code, QString("edit_output_invalid"));
        QCOMPARE(inspectSanitizedPng(makeRawPng(4, 4, 8, 3, 0, 0, 0, pngChunk("PLTE", QByteArray(4, '\0')))).code, QString("edit_output_invalid"));
        QCOMPARE(inspectSanitizedPng(makeRawPng(4, 4, 8, 6, 0, 0, 0, {}, pngChunk("sRGB", QByteArray(1, '\0')))).code, QString("edit_output_invalid"));
    }
};

QTEST_GUILESS_MAIN(FastPngTest)
#include "test_fast_png.moc"
