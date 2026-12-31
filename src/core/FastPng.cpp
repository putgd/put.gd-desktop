#include "FastPng.h"
#include "ImageFormat.h"
#include <QBuffer>
#include <QColorSpace>
#include <QImageWriter>
#include <QPixelFormat>
#include <QPoint>
#include <QString>
#include <QStringList>
#include <QtEndian>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <new>
#include <system_error>
#include <thread>
#include <vector>
#include <zlib.h>

namespace putgd::fastpng {
namespace {

constexpr char pngSignature[8] = {'\x89', 'P', 'N', 'G', '\r', '\n', '\x1a', '\n'};
constexpr std::size_t idatChunkPayload = 65536;
constexpr std::int64_t parallelMinPixels = 4'000'000;
constexpr int maxParallelThreads = 4;
constexpr int minRowsPerChunk = 64;
constexpr std::size_t dictWindowBytes = 32768;

std::atomic<int> gMaxThreadsForTesting{0};

int effectiveMaxThreads() {
    const int forced = gMaxThreadsForTesting.load(std::memory_order_relaxed);
    if (forced > 0) return std::clamp(forced, 1, maxParallelThreads);
    const unsigned hw = std::thread::hardware_concurrency();
    return hw <= 1U ? 1 : int(std::min<unsigned>(hw, unsigned(maxParallelThreads)));
}

struct CompressedChunk {
    std::vector<std::uint8_t> compressed;
    uLong adler = 1UL;
    std::uint64_t uncompressedLen = 0;
};

struct ZStreamGuard {
    z_stream zs{};
    bool active = false;
    ~ZStreamGuard() {
        if (active) deflateEnd(&zs);
    }
    ZStreamGuard() = default;
    ZStreamGuard(const ZStreamGuard&) = delete;
    ZStreamGuard& operator=(const ZStreamGuard&) = delete;
};

struct ThreadJoiner {
    std::vector<std::thread> threads;
    ~ThreadJoiner() {
        for (auto& t : threads) {
            if (t.joinable()) t.join();
        }
    }
};

std::array<std::uint8_t, 2> makeZlibHeader(int zlibLevel) {
    const unsigned flevel = (zlibLevel <= 1) ? 0U
                          : (zlibLevel <= 5) ? 1U
                          : (zlibLevel == 6) ? 2U
                                             : 3U;
    unsigned hdr = (0x78U << 8) | (flevel << 6);
    hdr += 31U - (hdr % 31U);
    return {std::uint8_t(hdr >> 8), std::uint8_t(hdr & 0xffU)};
}

enum class Filter : std::uint8_t {
    None = 0,
    Sub = 1,
    Up = 2,
    Average = 3,
};

struct EncodingPlan {
    Filter filter = Filter::Up;
    int zlibLevel = 1;
    int zlibStrategy = Z_DEFAULT_STRATEGY;
};

struct SourceSpec {
    QImage converted;
    const QImage* view = nullptr;
    QImage::Format format = QImage::Format_Invalid;
    std::uint8_t colorType = 2;
    int bpp = 3;
};

bool isHighBitDepth(const QImage& image) {
    const QPixelFormat pf = image.pixelFormat();
    const int maxChannel = std::max({
        int(pf.redSize()), int(pf.greenSize()), int(pf.blueSize()),
        int(pf.cyanSize()), int(pf.magentaSize()), int(pf.yellowSize()), int(pf.blackSize()),
        int(pf.alphaSize()), int(pf.brightnessSize()),
    });
    if (maxChannel > 8) return true;
    if (pf.typeInterpretation() == QPixelFormat::FloatingPoint) return true;
    switch (image.format()) {
        case QImage::Format_RGB30:
        case QImage::Format_A2RGB30_Premultiplied:
        case QImage::Format_BGR30:
        case QImage::Format_A2BGR30_Premultiplied:
        case QImage::Format_RGBX64:
        case QImage::Format_RGBA64:
        case QImage::Format_RGBA64_Premultiplied:
        case QImage::Format_Grayscale16:
        case QImage::Format_RGBX16FPx4:
        case QImage::Format_RGBA16FPx4:
        case QImage::Format_RGBA16FPx4_Premultiplied:
        case QImage::Format_RGBX32FPx4:
        case QImage::Format_RGBA32FPx4:
        case QImage::Format_RGBA32FPx4_Premultiplied:
            return true;
        default:
            return false;
    }
}

bool hasNonSrgbProfile(const QImage& image) {
    const QColorSpace cs = image.colorSpace();
    return cs.isValid() && cs != QColorSpace(QColorSpace::SRgb);
}

bool hasPreservedMetadata(const QImage& image, Options options) {
    if (!options.stripTextMetadata && !image.textKeys().isEmpty()) return true;
    if (!options.stripColorProfile && image.colorSpace().isValid()) return true;
    if (image.offset() != QPoint()) return true;
    const QImage defaults(1, 1, QImage::Format_RGB32);
    return image.dotsPerMeterX() != defaults.dotsPerMeterX()
        || image.dotsPerMeterY() != defaults.dotsPerMeterY();
}

bool writeViaQtFallback(QIODevice& device, const QImage& image, Options options, bool* outOfMemory) {
    QImage source = image;
    if (options.forceEightBit && isHighBitDepth(source)) {
        const auto target = source.hasAlphaChannel() ? QImage::Format_ARGB32 : QImage::Format_RGB32;
        source = source.convertToFormat(target);
        if (source.isNull()) {
            if (outOfMemory) *outOfMemory = true;
            return false;
        }
    }
    if (options.scrubTransparentRgb && source.hasAlphaChannel()) {
        source = source.convertToFormat(QImage::Format_ARGB32);
        if (source.isNull()) {
            if (outOfMemory) *outOfMemory = true;
            return false;
        }
        for (int y = 0; y < source.height(); ++y) {
            auto* row = reinterpret_cast<QRgb*>(source.scanLine(y));
            for (int x = 0; x < source.width(); ++x) {
                if (qAlpha(row[x]) == 0) row[x] = 0;
            }
        }
    }
    QImageWriter writer(&device, "png");
    if (!options.preserveMetadata) writer.setQuality(capturePngQuality);
    if (options.stripTextMetadata || options.stripColorProfile) {
        QImage view(source.constBits(), source.width(), source.height(), source.bytesPerLine(), source.format());
        if (source.colorCount() > 0) view.setColorTable(source.colorTable());
        if (!options.stripColorProfile && source.colorSpace().isValid()) view.setColorSpace(source.colorSpace());
        if (options.preserveMetadata) {
            if (source.dotsPerMeterX() > 0) view.setDotsPerMeterX(source.dotsPerMeterX());
            if (source.dotsPerMeterY() > 0) view.setDotsPerMeterY(source.dotsPerMeterY());
            view.setOffset(source.offset());
            if (!options.stripTextMetadata) {
                for (const QString& key : source.textKeys()) view.setText(key, source.text(key));
            }
        }
        return writer.write(view);
    }
    return writer.write(source);
}

bool prepareSource(const QImage& image, SourceSpec& spec, bool* outOfMemory) {
    if (image.isNull() || image.width() < 1 || image.height() < 1) return false;
    switch (image.format()) {
        case QImage::Format_RGB32:
        case QImage::Format_RGBX8888:
        case QImage::Format_RGB888:
            spec.view = &image;
            spec.format = image.format();
            spec.colorType = 2;
            spec.bpp = 3;
            return true;
        case QImage::Format_ARGB32:
        case QImage::Format_RGBA8888:
            spec.view = &image;
            spec.format = image.format();
            spec.colorType = 6;
            spec.bpp = 4;
            return true;
        case QImage::Format_Grayscale8:
            spec.view = &image;
            spec.format = image.format();
            spec.colorType = 0;
            spec.bpp = 1;
            return true;
        default: {
            const auto target = image.hasAlphaChannel() ? QImage::Format_ARGB32 : QImage::Format_RGB32;
            spec.converted = image.convertToFormat(target);
            if (spec.converted.isNull()) {
                if (outOfMemory) *outOfMemory = true;
                return false;
            }
            spec.view = &spec.converted;
            spec.format = target;
            spec.colorType = target == QImage::Format_ARGB32 ? 6 : 2;
            spec.bpp = target == QImage::Format_ARGB32 ? 4 : 3;
            return true;
        }
    }
}

void extractRow(const SourceSpec& spec, int y, bool scrubTransparentRgb, std::uint8_t* dst) {
    const int w = spec.view->width();
    const uchar* raw = spec.view->constScanLine(y);
    switch (spec.format) {
        case QImage::Format_RGB32: {
            const auto* src = reinterpret_cast<const QRgb*>(raw);
            for (int x = 0; x < w; ++x) {
                const QRgb px = src[x];
                dst[0] = std::uint8_t(qRed(px));
                dst[1] = std::uint8_t(qGreen(px));
                dst[2] = std::uint8_t(qBlue(px));
                dst += 3;
            }
            return;
        }
        case QImage::Format_ARGB32: {
            const auto* src = reinterpret_cast<const QRgb*>(raw);
            if (scrubTransparentRgb) {
                for (int x = 0; x < w; ++x) {
                    const QRgb px = src[x];
                    const int a = qAlpha(px);
                    if (a == 0) {
                        dst[0] = 0;
                        dst[1] = 0;
                        dst[2] = 0;
                        dst[3] = 0;
                    } else {
                        dst[0] = std::uint8_t(qRed(px));
                        dst[1] = std::uint8_t(qGreen(px));
                        dst[2] = std::uint8_t(qBlue(px));
                        dst[3] = std::uint8_t(a);
                    }
                    dst += 4;
                }
            } else {
                for (int x = 0; x < w; ++x) {
                    const QRgb px = src[x];
                    dst[0] = std::uint8_t(qRed(px));
                    dst[1] = std::uint8_t(qGreen(px));
                    dst[2] = std::uint8_t(qBlue(px));
                    dst[3] = std::uint8_t(qAlpha(px));
                    dst += 4;
                }
            }
            return;
        }
        case QImage::Format_RGBA8888: {
            if (!scrubTransparentRgb) {
                std::memcpy(dst, raw, std::size_t(w) * 4);
                return;
            }
            for (int x = 0; x < w; ++x) {
                const uchar* p = raw + std::size_t(x) * 4;
                if (p[3] == 0) {
                    dst[0] = 0;
                    dst[1] = 0;
                    dst[2] = 0;
                    dst[3] = 0;
                } else {
                    dst[0] = p[0];
                    dst[1] = p[1];
                    dst[2] = p[2];
                    dst[3] = p[3];
                }
                dst += 4;
            }
            return;
        }
        case QImage::Format_RGBX8888: {
            for (int x = 0; x < w; ++x) {
                const uchar* p = raw + std::size_t(x) * 4;
                dst[0] = p[0];
                dst[1] = p[1];
                dst[2] = p[2];
                dst += 3;
            }
            return;
        }
        case QImage::Format_RGB888:
            std::memcpy(dst, raw, std::size_t(w) * 3);
            return;
        case QImage::Format_Grayscale8:
            std::memcpy(dst, raw, std::size_t(w));
            return;
        default:
            return;
    }
}

// Samples up to 6 scanlines (<0.15 ms even at 4K) to separate flat UI captures
// (where PNG_FILTER_NONE is both faster and 12-20% smaller) from continuous-tone
// photographic/gradient images (where the lowest-residual predictive filter —
// typically PNG_FILTER_AVERAGE on photos — stays faster and smaller than Qt q=80).
EncodingPlan choosePlan(const SourceSpec& spec, bool scrubTransparentRgb,
                        std::vector<std::uint8_t>& rowBuf, std::vector<std::uint8_t>& prevBuf) {
    const int w = spec.view->width();
    const int h = spec.view->height();
    const int bpp = spec.bpp;
    if (w < 2 || h < 2) {
        return {Filter::None, 1, Z_DEFAULT_STRATEGY};
    }

    const int sampleCount = std::min(h - 1, 6);
    std::uint64_t totalPixels = 0;
    std::uint64_t flatPixels = 0;
    std::uint64_t smoothDeltaPixels = 0;
    std::uint64_t subEnergy = 0;
    std::uint64_t upEnergy = 0;
    std::uint64_t avgEnergy = 0;

    for (int s = 0; s < sampleCount; ++s) {
        const int y = 1 + int((qint64(s + 1) * qint64(h - 1)) / qint64(sampleCount + 1));
        extractRow(spec, y - 1, scrubTransparentRgb, prevBuf.data());
        extractRow(spec, y, scrubTransparentRgb, rowBuf.data());

        for (int x = 1; x < w; ++x) {
            const std::size_t off = std::size_t(x) * std::size_t(bpp);
            bool eqLeft = true;
            bool eqUp = true;
            int dLeft = 0;
            int dUp = 0;
            int dAvg = 0;
            for (int c = 0; c < bpp; ++c) {
                const int cur = rowBuf[off + std::size_t(c)];
                const int lft = rowBuf[off - std::size_t(bpp) + std::size_t(c)];
                const int up = prevBuf[off + std::size_t(c)];
                if (cur != lft) eqLeft = false;
                if (cur != up) eqUp = false;
                dLeft += std::abs(cur - lft);
                dUp += std::abs(cur - up);
                dAvg += std::abs(cur - ((lft + up) >> 1));
            }
            subEnergy += std::uint64_t(dLeft);
            upEnergy += std::uint64_t(dUp);
            avgEnergy += std::uint64_t(dAvg);
            ++totalPixels;
            if (eqLeft || eqUp) {
                ++flatPixels;
            } else if (std::min(dLeft, dUp) <= 8 * bpp) {
                ++smoothDeltaPixels;
            }
        }
    }

    // Flat UI screenshots have high exact-neighbor repetition and sharp text edges
    // rather than low-amplitude continuous-tone gradients/grain.
    if (totalPixels > 0 && flatPixels * 2 >= totalPixels && smoothDeltaPixels * 4 < totalPixels) {
        return {Filter::None, 1, Z_DEFAULT_STRATEGY};
    }

    // Continuous-tone or photographic image: pick the lowest-residual single filter.
    Filter pred = Filter::Average;
    std::uint64_t bestEnergy = avgEnergy;
    if (upEnergy < bestEnergy) {
        bestEnergy = upEnergy;
        pred = Filter::Up;
    }
    if (subEnergy < bestEnergy) {
        pred = Filter::Sub;
    }
    return {pred, 1, Z_DEFAULT_STRATEGY};
}

void applyFilter(Filter filter, const std::uint8_t* curr, const std::uint8_t* prev,
                 std::size_t stride, int bpp, std::uint8_t* out) {
    out[0] = static_cast<std::uint8_t>(filter);
    std::uint8_t* dst = out + 1;
    switch (filter) {
        case Filter::None:
            std::memcpy(dst, curr, stride);
            return;
        case Filter::Sub: {
            for (int i = 0; i < bpp; ++i) dst[i] = curr[i];
            const std::size_t b = std::size_t(bpp);
            for (std::size_t i = b; i < stride; ++i) dst[i] = std::uint8_t(curr[i] - curr[i - b]);
            return;
        }
        case Filter::Up:
            for (std::size_t i = 0; i < stride; ++i) dst[i] = std::uint8_t(curr[i] - prev[i]);
            return;
        case Filter::Average: {
            const std::size_t b = std::size_t(bpp);
            for (std::size_t i = 0; i < b; ++i) dst[i] = std::uint8_t(curr[i] - (prev[i] >> 1));
            for (std::size_t i = b; i < stride; ++i) {
                dst[i] = std::uint8_t(curr[i] - ((int(curr[i - b]) + int(prev[i])) >> 1));
            }
            return;
        }
    }
}

bool writeAll(QIODevice& device, const char* data, qint64 len) {
    qint64 written = 0;
    while (written < len) {
        const qint64 n = device.write(data + written, len - written);
        if (n <= 0) return false;
        written += n;
    }
    return true;
}

bool writeSmallChunk(QIODevice& device, const char (&type)[5], const std::uint8_t* payload, std::size_t len) {
    std::array<char, 64> buf{};
    if (len + 12 > buf.size()) return false;
    qToBigEndian<quint32>(quint32(len), buf.data());
    std::memcpy(buf.data() + 4, type, 4);
    if (len > 0) std::memcpy(buf.data() + 8, payload, len);
    uLong c = ::crc32(0L, Z_NULL, 0);
    c = ::crc32(c, reinterpret_cast<const Bytef*>(buf.data() + 4), uInt(len + 4));
    qToBigEndian<quint32>(quint32(c), buf.data() + 8 + len);
    return writeAll(device, buf.data(), qint64(len + 12));
}

// Writes one IDAT chunk framed directly inside `chunkBuf` (8-byte header + payload + 4-byte CRC)
// in a single device.write() call so QIODevice::Unbuffered targets stay fast.
bool writeFramedIdat(QIODevice& device, std::vector<std::uint8_t>& chunkBuf, std::size_t payloadLen) {
    if (payloadLen == 0) return true;
    qToBigEndian<quint32>(quint32(payloadLen), chunkBuf.data());
    std::memcpy(chunkBuf.data() + 4, "IDAT", 4);
    uLong c = ::crc32(0L, Z_NULL, 0);
    c = ::crc32(c, reinterpret_cast<const Bytef*>(chunkBuf.data() + 4), uInt(payloadLen + 4));
    qToBigEndian<quint32>(quint32(c), chunkBuf.data() + 8 + payloadLen);
    return writeAll(device, reinterpret_cast<const char*>(chunkBuf.data()), qint64(payloadLen + 12));
}

// Parallelizes row extraction, PNG filtering, Adler-32 and raw RFC 1951 deflate
// across dynamic work-stealing chunks (2*T chunks, up to 4 threads), seeding each
// non-initial chunk's 32 KiB LZ77 window with the exact prior filtered scanlines
// so compression stays within <=1% of single-threaded while assembling one standard
// RFC 1950 zlib stream with deterministic byte output.
bool writeParallelIdatAndIend(QIODevice& device, const SourceSpec& spec, const EncodingPlan& plan,
                              Options options, int zlibLevel, int maxThreads, bool* outOfMemory) {
    const int w = spec.view->width();
    const int h = spec.view->height();
    const std::size_t stride = std::size_t(w) * std::size_t(spec.bpp);
    const std::size_t filteredLen = stride + 1;
    const int maxChunksByHeight = h / minRowsPerChunk;
    const int numChunks = std::min(maxThreads * 2, maxChunksByHeight);
    const int activeThreads = std::min(maxThreads, numChunks);
    if (numChunks < 2 || activeThreads < 2) return false;

    std::vector<CompressedChunk> chunks;
    try {
        chunks.resize(std::size_t(numChunks));
    } catch (const std::bad_alloc&) {
        if (outOfMemory) *outOfMemory = true;
        return false;
    }

    auto chunkRowStart = [h, numChunks](int idx) -> int {
        return int((std::int64_t(h) * std::int64_t(idx)) / std::int64_t(numChunks));
    };

    std::atomic<int> nextChunk{0};
    std::atomic<bool> failed{false};
    std::atomic<bool> oom{false};

    auto workerLoop = [&]() {
        try {
            std::vector<std::uint8_t> prevRow(stride);
            std::vector<std::uint8_t> currRow(stride);
            std::vector<std::uint8_t> filteredRow(filteredLen);
            std::vector<std::uint8_t> dictBuf;
            dictBuf.reserve(dictWindowBytes);
            std::vector<std::uint8_t> outScratch(idatChunkPayload);

            ZStreamGuard guard;
            bool streamInitialized = false;

            for (;;) {
                if (failed.load(std::memory_order_relaxed)) return;
                const int idx = nextChunk.fetch_add(1, std::memory_order_relaxed);
                if (idx >= numChunks) return;

                if (!streamInitialized) {
                    const int initRc = deflateInit2(
                        &guard.zs, zlibLevel, Z_DEFLATED, -15, 8, plan.zlibStrategy);
                    if (initRc != Z_OK) {
                        if (initRc == Z_MEM_ERROR) oom.store(true, std::memory_order_relaxed);
                        failed.store(true, std::memory_order_relaxed);
                        return;
                    }
                    guard.active = true;
                    streamInitialized = true;
                } else {
                    if (deflateReset(&guard.zs) != Z_OK) {
                        failed.store(true, std::memory_order_relaxed);
                        return;
                    }
                }

                const int r0 = chunkRowStart(idx);
                const int r1 = chunkRowStart(idx + 1);
                const bool isLastChunk = (idx == numChunks - 1);

                // Prepare prevRow and seed the raw deflate sliding window with the
                // exact trailing <= 32 KiB of filtered scanlines immediately before row r0.
                if (r0 == 0) {
                    std::fill(prevRow.begin(), prevRow.end(), std::uint8_t{0});
                } else {
                    const std::size_t dictRows = (dictWindowBytes + filteredLen - 1) / filteredLen;
                    const int dictStart = (std::size_t(r0) > dictRows) ? (r0 - int(dictRows)) : 0;
                    const std::size_t totalDictBytes = std::size_t(r0 - dictStart) * filteredLen;
                    const std::size_t skipFirst =
                        (totalDictBytes > dictWindowBytes) ? (totalDictBytes - dictWindowBytes) : 0;

                    if (dictStart == 0) {
                        std::fill(prevRow.begin(), prevRow.end(), std::uint8_t{0});
                    } else {
                        extractRow(spec, dictStart - 1, options.scrubTransparentRgb, prevRow.data());
                    }

                    dictBuf.clear();
                    for (int y = dictStart; y < r0; ++y) {
                        extractRow(spec, y, options.scrubTransparentRgb, currRow.data());
                        applyFilter(plan.filter, currRow.data(), prevRow.data(),
                                    stride, spec.bpp, filteredRow.data());
                        std::swap(prevRow, currRow);
                        const std::size_t startOff = (y == dictStart) ? skipFirst : 0;
                        dictBuf.insert(dictBuf.end(),
                                       filteredRow.data() + startOff,
                                       filteredRow.data() + filteredLen);
                    }
                    // After the loop, prevRow holds the exact unfiltered row (r0 - 1).
                    if (!dictBuf.empty()) {
                        const int dictRc = deflateSetDictionary(
                            &guard.zs,
                            reinterpret_cast<const Bytef*>(dictBuf.data()),
                            uInt(dictBuf.size()));
                        if (dictRc != Z_OK) {
                            failed.store(true, std::memory_order_relaxed);
                            return;
                        }
                    }
                }

                CompressedChunk& chunk = chunks[std::size_t(idx)];
                auto& out = chunk.compressed;
                const std::size_t chunkRawBytes = std::size_t(r1 - r0) * filteredLen;
                out.reserve(std::clamp<std::size_t>(chunkRawBytes / 32, 16384, 262144));

                uLong chunkAdler = adler32(0L, Z_NULL, 0);
                std::uint64_t chunkUncompressedLen = 0;

                for (int y = r0; y < r1; ++y) {
                    if ((y & 31) == 0 && failed.load(std::memory_order_relaxed)) return;

                    extractRow(spec, y, options.scrubTransparentRgb, currRow.data());
                    applyFilter(plan.filter, currRow.data(), prevRow.data(),
                                stride, spec.bpp, filteredRow.data());
                    std::swap(prevRow, currRow);

                    const std::uint8_t* inPtr = filteredRow.data();
                    std::size_t inRem = filteredLen;
                    while (inRem > 0) {
                        const uInt step = uInt(std::min<std::size_t>(inRem, 0x40000000));
                        chunkAdler = adler32(chunkAdler, reinterpret_cast<const Bytef*>(inPtr), step);
                        chunkUncompressedLen += step;
                        guard.zs.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(inPtr));
                        guard.zs.avail_in = step;
                        while (guard.zs.avail_in > 0) {
                            guard.zs.next_out = reinterpret_cast<Bytef*>(outScratch.data());
                            guard.zs.avail_out = uInt(outScratch.size());
                            const int rc = deflate(&guard.zs, Z_NO_FLUSH);
                            if (rc != Z_OK && rc != Z_BUF_ERROR) {
                                failed.store(true, std::memory_order_relaxed);
                                return;
                            }
                            const std::size_t produced = outScratch.size() - std::size_t(guard.zs.avail_out);
                            if (produced > 0) {
                                out.insert(out.end(), outScratch.data(), outScratch.data() + produced);
                            }
                            if (rc == Z_BUF_ERROR && guard.zs.avail_in > 0 && produced == 0) {
                                failed.store(true, std::memory_order_relaxed);
                                return;
                            }
                        }
                        inPtr += step;
                        inRem -= step;
                    }
                }

                guard.zs.next_in = Z_NULL;
                guard.zs.avail_in = 0;
                if (isLastChunk) {
                    for (;;) {
                        guard.zs.next_out = reinterpret_cast<Bytef*>(outScratch.data());
                        guard.zs.avail_out = uInt(outScratch.size());
                        const int rc = deflate(&guard.zs, Z_FINISH);
                        if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) {
                            failed.store(true, std::memory_order_relaxed);
                            return;
                        }
                        const std::size_t produced = outScratch.size() - std::size_t(guard.zs.avail_out);
                        if (produced > 0) {
                            out.insert(out.end(), outScratch.data(), outScratch.data() + produced);
                        }
                        if (rc == Z_STREAM_END) break;
                        if (rc == Z_BUF_ERROR && produced == 0) {
                            failed.store(true, std::memory_order_relaxed);
                            return;
                        }
                    }
                } else {
                    for (;;) {
                        guard.zs.next_out = reinterpret_cast<Bytef*>(outScratch.data());
                        guard.zs.avail_out = uInt(outScratch.size());
                        const int rc = deflate(&guard.zs, Z_SYNC_FLUSH);
                        if (rc != Z_OK && rc != Z_BUF_ERROR) {
                            failed.store(true, std::memory_order_relaxed);
                            return;
                        }
                        const std::size_t produced = outScratch.size() - std::size_t(guard.zs.avail_out);
                        if (produced > 0) {
                            out.insert(out.end(), outScratch.data(), outScratch.data() + produced);
                        }
                        if (guard.zs.avail_out > 0 || rc == Z_BUF_ERROR) break;
                    }
                }

                chunk.adler = chunkAdler;
                chunk.uncompressedLen = chunkUncompressedLen;
            }
        } catch (const std::bad_alloc&) {
            oom.store(true, std::memory_order_relaxed);
            failed.store(true, std::memory_order_relaxed);
        } catch (...) {
            failed.store(true, std::memory_order_relaxed);
        }
    };

    {
        ThreadJoiner joiner;
        try {
            joiner.threads.reserve(std::size_t(activeThreads - 1));
            for (int t = 1; t < activeThreads; ++t) {
                joiner.threads.emplace_back(workerLoop);
            }
        } catch (const std::system_error&) {
            // Proceed with whatever helper threads spawned plus the calling thread.
        } catch (const std::bad_alloc&) {
            // Proceed with whatever helper threads spawned plus the calling thread.
        }
        workerLoop();
    }

    if (failed.load(std::memory_order_relaxed)) {
        if (oom.load(std::memory_order_relaxed) && outOfMemory) *outOfMemory = true;
        return false;
    }

    std::vector<std::uint8_t> idatBuf;
    try {
        idatBuf.resize(idatChunkPayload + 12);
    } catch (const std::bad_alloc&) {
        if (outOfMemory) *outOfMemory = true;
        return false;
    }

    std::size_t pending = 0;
    auto emitIdatBytes = [&](const std::uint8_t* src, std::size_t len) -> bool {
        std::size_t off = 0;
        while (off < len) {
            const std::size_t room = idatChunkPayload - pending;
            const std::size_t take = std::min(room, len - off);
            std::memcpy(idatBuf.data() + 8 + pending, src + off, take);
            pending += take;
            off += take;
            if (pending == idatChunkPayload) {
                if (!writeFramedIdat(device, idatBuf, pending)) return false;
                pending = 0;
            }
        }
        return true;
    };

    const auto hdr = makeZlibHeader(zlibLevel);
    if (!emitIdatBytes(hdr.data(), hdr.size())) return false;

    uLong combinedAdler = chunks[0].adler;
    for (int idx = 0; idx < numChunks; ++idx) {
        CompressedChunk& chunk = chunks[std::size_t(idx)];
        if (idx > 0) {
            if (chunk.uncompressedLen > static_cast<std::uint64_t>(std::numeric_limits<z_off_t>::max())) {
                return false;
            }
            combinedAdler = adler32_combine(
                combinedAdler, chunk.adler, static_cast<z_off_t>(chunk.uncompressedLen));
        }
        if (!chunk.compressed.empty()) {
            if (!emitIdatBytes(chunk.compressed.data(), chunk.compressed.size())) return false;
        }
        std::vector<std::uint8_t>().swap(chunk.compressed);
    }

    std::array<std::uint8_t, 4> trailer{};
    qToBigEndian<quint32>(quint32(combinedAdler), trailer.data());
    if (!emitIdatBytes(trailer.data(), trailer.size())) return false;
    if (pending > 0 && !writeFramedIdat(device, idatBuf, pending)) return false;
    return writeSmallChunk(device, "IEND", nullptr, 0);
}

}  // namespace

bool write(QIODevice& device, const QImage& image, Options options, bool* outOfMemory) {
    if (outOfMemory) *outOfMemory = false;
    if (!device.isWritable() || image.isNull() || image.width() < 1 || image.height() < 1) return false;

    // Preserve >8-bit channel precision, non-sRGB ICC color profiles, and
    // caller-requested PNG metadata via Qt's PNG writer.
    const bool preserveBitDepth = !options.scrubTransparentRgb && !options.forceEightBit && isHighBitDepth(image);
    const bool preserveProfile = !options.stripColorProfile && hasNonSrgbProfile(image);
    const bool preserveMeta = options.preserveMetadata && hasPreservedMetadata(image, options);
    if (preserveBitDepth || preserveProfile || preserveMeta) {
        return writeViaQtFallback(device, image, options, outOfMemory);
    }

    SourceSpec spec;
    if (!prepareSource(image, spec, outOfMemory)) return false;

    const int w = spec.view->width();
    const int h = spec.view->height();
    const std::size_t stride = std::size_t(w) * std::size_t(spec.bpp);

    std::vector<std::uint8_t> prevRow;
    std::vector<std::uint8_t> currRow;
    try {
        prevRow.assign(stride, 0);
        currRow.resize(stride);
    } catch (const std::bad_alloc&) {
        if (outOfMemory) *outOfMemory = true;
        return false;
    }

    const EncodingPlan plan = choosePlan(spec, options.scrubTransparentRgb, currRow, prevRow);

    // Write PNG signature + IHDR together in one write call (8 + 25 = 33 bytes).
    std::array<std::uint8_t, 33> preamble{};
    std::memcpy(preamble.data(), pngSignature, 8);
    qToBigEndian<quint32>(13U, preamble.data() + 8);
    std::memcpy(preamble.data() + 12, "IHDR", 4);
    qToBigEndian<quint32>(quint32(w), preamble.data() + 16);
    qToBigEndian<quint32>(quint32(h), preamble.data() + 20);
    preamble[24] = 8;               // bit depth
    preamble[25] = spec.colorType;  // 0=gray, 2=RGB, 6=RGBA
    preamble[26] = 0;               // deflate compression
    preamble[27] = 0;               // adaptive filter method
    preamble[28] = 0;               // non-interlaced
    uLong ihdrCrc = ::crc32(0L, Z_NULL, 0);
    ihdrCrc = ::crc32(ihdrCrc, reinterpret_cast<const Bytef*>(preamble.data() + 12), 17);
    qToBigEndian<quint32>(quint32(ihdrCrc), preamble.data() + 29);
    if (!writeAll(device, reinterpret_cast<const char*>(preamble.data()), qint64(preamble.size()))) return false;

    const int zlibLevel = options.zlibLevel > 0 ? std::clamp(options.zlibLevel, 1, 9) : plan.zlibLevel;

    const std::int64_t pixels = std::int64_t(w) * std::int64_t(h);
    const int maxThreads = effectiveMaxThreads();
    if (pixels >= parallelMinPixels && maxThreads >= 2 && (h / minRowsPerChunk) >= 2) {
        prevRow = {};
        currRow = {};
        return writeParallelIdatAndIend(device, spec, plan, options, zlibLevel, maxThreads, outOfMemory);
    }

    std::vector<std::uint8_t> filteredRow;
    std::vector<std::uint8_t> idatBuf;
    try {
        filteredRow.resize(stride + 1);
        idatBuf.resize(idatChunkPayload + 12);
    } catch (const std::bad_alloc&) {
        if (outOfMemory) *outOfMemory = true;
        return false;
    }

    std::fill(prevRow.begin(), prevRow.end(), std::uint8_t{0});

    z_stream zs{};
    const int initRc = deflateInit2(&zs, zlibLevel, Z_DEFLATED, 15, 8, plan.zlibStrategy);
    if (initRc != Z_OK) {
        if (initRc == Z_MEM_ERROR && outOfMemory) *outOfMemory = true;
        return false;
    }

    std::size_t pending = 0;
    bool streamEnded = false;

    for (int y = 0; y < h; ++y) {
        extractRow(spec, y, options.scrubTransparentRgb, currRow.data());
        applyFilter(plan.filter, currRow.data(), prevRow.data(), stride, spec.bpp, filteredRow.data());
        std::swap(prevRow, currRow);

        const std::uint8_t* inPtr = filteredRow.data();
        std::size_t inRem = stride + 1;
        const bool lastRow = (y == h - 1);

        while (inRem > 0 || lastRow) {
            const uInt step = uInt(std::min<std::size_t>(inRem, 0x40000000));
            zs.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(inPtr));
            zs.avail_in = step;
            const int flush = (lastRow && step == inRem) ? Z_FINISH : Z_NO_FLUSH;

            for (;;) {
                zs.next_out = reinterpret_cast<Bytef*>(idatBuf.data() + 8 + pending);
                zs.avail_out = uInt(idatChunkPayload - pending);
                const int rc = deflate(&zs, flush);
                if (rc != Z_OK && rc != Z_STREAM_END && rc != Z_BUF_ERROR) {
                    deflateEnd(&zs);
                    return false;
                }

                pending = idatChunkPayload - std::size_t(zs.avail_out);
                if (pending == idatChunkPayload) {
                    if (!writeFramedIdat(device, idatBuf, pending)) {
                        deflateEnd(&zs);
                        return false;
                    }
                    pending = 0;
                }
                if (rc == Z_STREAM_END) {
                    streamEnded = true;
                    break;
                }
                if (flush == Z_NO_FLUSH && zs.avail_in == 0) break;
                if (rc == Z_BUF_ERROR && zs.avail_in == 0 && zs.avail_out > 0) break;
            }
            inPtr += step;
            inRem -= step;
            if (lastRow && inRem == 0) break;
        }
    }

    const int endRc = deflateEnd(&zs);
    if (!streamEnded || endRc != Z_OK) return false;
    if (pending > 0 && !writeFramedIdat(device, idatBuf, pending)) return false;
    return writeSmallChunk(device, "IEND", nullptr, 0);
}

QByteArray encode(const QImage& image, Options options, bool* outOfMemory) {
    if (outOfMemory) *outOfMemory = false;
    if (image.isNull() || image.width() < 1 || image.height() < 1) return {};
    QByteArray out;
    try {
        const qint64 rawBytes = qint64(image.width()) * qint64(image.height()) * (image.hasAlphaChannel() ? 4 : 3);
        out.reserve(qsizetype(std::clamp<qint64>(rawBytes / 8 + 4096, 4096, 16 * 1024 * 1024)));
    } catch (const std::bad_alloc&) {
        if (outOfMemory) *outOfMemory = true;
        return {};
    }
    QBuffer buffer(&out);
    if (!buffer.open(QIODevice::WriteOnly)) return {};
    if (!write(buffer, image, options, outOfMemory)) return {};
    return out;
}

void setMaxThreadsForTesting(int maxThreads) {
    gMaxThreadsForTesting.store(maxThreads > 0 ? std::clamp(maxThreads, 1, maxParallelThreads) : 0,
                                std::memory_order_relaxed);
}

}  // namespace putgd::fastpng
