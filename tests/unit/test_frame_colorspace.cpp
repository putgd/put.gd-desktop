#include "record/ClipExporter.h"
#include "record/Filmstrip.h"
#include "record/FrameScaler.h"
#include "record/Poster.h"
#include <QColor>
#include <QFile>
#include <QSignalSpy>
#include <QSize>
#include <QTemporaryDir>
#include <QTest>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <functional>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/frame.h>
}

using namespace putgd::record;

namespace {

constexpr int kWidth = 256;
constexpr int kHeight = 64;
constexpr int kFps = 15;
constexpr int kFrames = 15;
constexpr int kTolerance = 5;

struct Swatch {
    const char* name;
    int r, g, b;
};

constexpr std::array<Swatch, 4> kSwatches{{
    {"red", 255, 0, 0},
    {"green", 0, 255, 0},
    {"blue", 0, 0, 255},
    {"grey", 128, 128, 128},
}};

struct Yuv {
    uint8_t y, u, v;
};

// Direct ITU-R RGB -> YCbCr conversion, independent of libswscale.
Yuv rgbToYuv(const Swatch& s, bool bt709, bool fullRange) {
    const double kr = bt709 ? 0.2126 : 0.299;
    const double kb = bt709 ? 0.0722 : 0.114;
    const double kg = 1.0 - kr - kb;
    const double r = s.r / 255.0;
    const double g = s.g / 255.0;
    const double b = s.b / 255.0;
    const double y = kr * r + kg * g + kb * b;
    const double cb = (b - y) / (2.0 * (1.0 - kb));
    const double cr = (r - y) / (2.0 * (1.0 - kr));
    auto byte = [](double v) { return uint8_t(std::clamp(int(std::lround(v)), 0, 255)); };
    if (fullRange) return {byte(255.0 * y), byte(128.0 + 255.0 * cb), byte(128.0 + 255.0 * cr)};
    return {byte(16.0 + 219.0 * y), byte(128.0 + 224.0 * cb), byte(128.0 + 224.0 * cr)};
}

void fillSwatches(AVFrame* frame, bool bt709, bool fullRange) {
    const int bandW = frame->width / int(kSwatches.size());
    const int cw = (frame->width + 1) / 2;
    const int ch = (frame->height + 1) / 2;
    for (int i = 0; i < int(kSwatches.size()); ++i) {
        const Yuv c = rgbToYuv(kSwatches[size_t(i)], bt709, fullRange);
        const int x0 = i * bandW;
        const int x1 = (i + 1 == int(kSwatches.size())) ? frame->width : (i + 1) * bandW;
        for (int y = 0; y < frame->height; ++y)
            std::fill(frame->data[0] + qint64(y) * frame->linesize[0] + x0,
                      frame->data[0] + qint64(y) * frame->linesize[0] + x1, c.y);
        const int cx0 = x0 / 2;
        const int cx1 = (i + 1 == int(kSwatches.size())) ? cw : (x1 + 1) / 2;
        for (int y = 0; y < ch; ++y) {
            std::fill(frame->data[1] + qint64(y) * frame->linesize[1] + cx0,
                      frame->data[1] + qint64(y) * frame->linesize[1] + cx1, c.u);
            std::fill(frame->data[2] + qint64(y) * frame->linesize[2] + cx0,
                      frame->data[2] + qint64(y) * frame->linesize[2] + cx1, c.v);
        }
    }
}

bool writeClip(const QString& path, AVCodecID codecId, AVPixelFormat pixFmt,
               AVColorSpace tagSpace, AVColorRange tagRange,
               bool encodeBt709, bool encodeFullRange, const QSize& size = {kWidth, kHeight},
               AVColorPrimaries tagPrimaries = AVCOL_PRI_UNSPECIFIED,
               AVColorTransferCharacteristic tagTransfer = AVCOL_TRC_UNSPECIFIED) {
    AVFormatContext* out = nullptr;
    if (avformat_alloc_output_context2(&out, nullptr, "matroska", QFile::encodeName(path).constData()) < 0 || !out)
        return false;
    struct Closer {
        AVFormatContext*& f;
        ~Closer() {
            if (f && !(f->oformat->flags & AVFMT_NOFILE) && f->pb) avio_closep(&f->pb);
            avformat_free_context(f);
        }
    } closer{out};

    const AVCodec* codec = avcodec_find_encoder(codecId);
    AVStream* stream = avformat_new_stream(out, nullptr);
    AVCodecContext* ctx = codec ? avcodec_alloc_context3(codec) : nullptr;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    struct Owned {
        AVCodecContext*& c;
        AVPacket*& p;
        AVFrame*& f;
        ~Owned() { av_frame_free(&f); av_packet_free(&p); avcodec_free_context(&c); }
    } owned{ctx, packet, frame};
    if (!codec || !stream || !ctx || !packet || !frame) return false;

    ctx->width = size.width();
    ctx->height = size.height();
    ctx->time_base = {1, kFps};
    ctx->framerate = {kFps, 1};
    ctx->pix_fmt = pixFmt;
    ctx->colorspace = tagSpace;
    ctx->color_range = tagRange;
    ctx->color_primaries = tagPrimaries;
    ctx->color_trc = tagTransfer;
    if (codecId == AV_CODEC_ID_MJPEG) {
        ctx->strict_std_compliance = FF_COMPLIANCE_UNOFFICIAL;
        ctx->flags |= AV_CODEC_FLAG_QSCALE;
        ctx->global_quality = FF_QP2LAMBDA * 2;
    }
    if (out->oformat->flags & AVFMT_GLOBALHEADER) ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (avcodec_open2(ctx, codec, nullptr) < 0) return false;
    if (avcodec_parameters_from_context(stream->codecpar, ctx) < 0) return false;
    stream->codecpar->color_space = tagSpace;
    stream->codecpar->color_range = tagRange;
    stream->codecpar->color_primaries = tagPrimaries;
    stream->codecpar->color_trc = tagTransfer;
    stream->time_base = ctx->time_base;

    if (avio_open(&out->pb, QFile::encodeName(path).constData(), AVIO_FLAG_WRITE) < 0) return false;
    if (avformat_write_header(out, nullptr) < 0) return false;

    auto drain = [&] {
        while (avcodec_receive_packet(ctx, packet) == 0) {
            av_packet_rescale_ts(packet, ctx->time_base, stream->time_base);
            packet->stream_index = stream->index;
            if (av_interleaved_write_frame(out, packet) < 0) return false;
        }
        return true;
    };

    for (int i = 0; i < kFrames; ++i) {
        av_frame_unref(frame);
        frame->format = pixFmt;
        frame->width = size.width();
        frame->height = size.height();
        frame->colorspace = tagSpace;
        frame->color_range = tagRange;
        frame->color_primaries = tagPrimaries;
        frame->color_trc = tagTransfer;
        if (av_frame_get_buffer(frame, 0) < 0) return false;
        fillSwatches(frame, encodeBt709, encodeFullRange);
        frame->pts = i;
        if (avcodec_send_frame(ctx, frame) < 0 || !drain()) return false;
    }
    return avcodec_send_frame(ctx, nullptr) >= 0 && drain() && av_write_trailer(out) >= 0;
}

// One picture of an exported file, turned into RGB with the matrix and range the
// file declares, and with its own arithmetic: libswscale takes an untagged file
// for BT.601, where a browser takes it for BT.709.
struct Exported {
    AVColorSpace space = AVCOL_SPC_UNSPECIFIED;
    AVColorPrimaries primaries = AVCOL_PRI_UNSPECIFIED;
    AVColorTransferCharacteristic transfer = AVCOL_TRC_UNSPECIFIED;
    AVColorRange range = AVCOL_RANGE_UNSPECIFIED;
    QImage image;
};

QImage yuv420pLimitedToRgb(const AVFrame* frame, bool bt709) {
    const double kr = bt709 ? 0.2126 : 0.299, kb = bt709 ? 0.0722 : 0.114;
    QImage image(frame->width, frame->height, QImage::Format_RGB32);
    auto byte = [](double v) { return std::clamp(int(std::lround(255.0 * v)), 0, 255); };
    for (int y = 0; y < frame->height; ++y) {
        auto* line = reinterpret_cast<QRgb*>(image.scanLine(y));
        for (int x = 0; x < frame->width; ++x) {
            const double luma = (frame->data[0][qint64(y) * frame->linesize[0] + x] - 16) / 219.0;
            const double cb = (frame->data[1][qint64(y / 2) * frame->linesize[1] + x / 2] - 128) / 224.0;
            const double cr = (frame->data[2][qint64(y / 2) * frame->linesize[2] + x / 2] - 128) / 224.0;
            const double r = luma + 2.0 * (1.0 - kr) * cr, b = luma + 2.0 * (1.0 - kb) * cb;
            line[x] = qRgb(byte(r), byte((luma - kr * r - kb * b) / (1.0 - kr - kb)), byte(b));
        }
    }
    return image;
}

bool readExport(const QString& path, Exported& out) {
    AVFormatContext* format = nullptr;
    AVCodecContext* decoder = nullptr;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    struct Owned {
        AVFormatContext*& f;
        AVCodecContext*& c;
        AVPacket*& p;
        AVFrame*& i;
        ~Owned() { av_frame_free(&i); av_packet_free(&p); avcodec_free_context(&c); avformat_close_input(&f); }
    } owned{format, decoder, packet, frame};
    if (avformat_open_input(&format, QFile::encodeName(path).constData(), nullptr, nullptr) < 0
        || avformat_find_stream_info(format, nullptr) < 0) return false;
    const AVCodec* codec = nullptr;
    const int video = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
    if (video < 0 || !codec) return false;
    const auto* declared = format->streams[video]->codecpar;
    decoder = avcodec_alloc_context3(codec);
    if (!decoder || avcodec_parameters_to_context(decoder, declared) < 0 || avcodec_open2(decoder, codec, nullptr) < 0) return false;
    bool got = false;
    while (!got) {
        const int rc = av_read_frame(format, packet);
        if (rc >= 0 && packet->stream_index != video) { av_packet_unref(packet); continue; }
        const int sent = avcodec_send_packet(decoder, rc < 0 ? nullptr : packet);
        av_packet_unref(packet);
        got = avcodec_receive_frame(decoder, frame) == 0;
        if (!got && (rc < 0 || sent < 0)) return false;
    }
    out.space = frame->colorspace;
    out.range = frame->color_range;
    out.primaries = declared->color_primaries;
    out.transfer = declared->color_trc;
    if (frame->format != AV_PIX_FMT_YUV420P) return false;
    const bool bt709 = out.space == AVCOL_SPC_BT709 || (out.space == AVCOL_SPC_UNSPECIFIED && frame->height >= 720);
    out.image = yuv420pLimitedToRgb(frame, bt709);
    return true;
}

bool readFirstWebpFrame(const QString& path, QImage& out) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return false;
    const QByteArray file = f.readAll();
    if (file.size() < 12 || !file.startsWith("RIFF") || file.mid(8, 4) != "WEBP") return false;
    auto u32 = [&](qsizetype at) {
        return quint32(uchar(file[at])) | (quint32(uchar(file[at + 1])) << 8)
             | (quint32(uchar(file[at + 2])) << 16) | (quint32(uchar(file[at + 3])) << 24);
    };
    QByteArray riff;
    for (qsizetype at = 12; at + 8 <= file.size();) {
        const QByteArray fourcc = file.mid(at, 4);
        const qsizetype size = qsizetype(u32(at + 4)), body = at + 8;
        if (body + size > file.size()) return false;
        at = body + size + (size % 2);
        if (fourcc == "VP8 " || fourcc == "VP8L") { riff = file; break; }
        if (fourcc == "ANMF" && size >= 16) {
            const QByteArray chunks = file.mid(body + 16, size - 16);
            riff = "RIFF";
            const quint32 riffSize = quint32(chunks.size() + 4);
            for (int i = 0; i < 4; ++i) riff += char((riffSize >> (8 * i)) & 0xff);
            riff += "WEBP" + chunks;
            break;
        }
    }
    if (riff.isEmpty()) return false;
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_WEBP);
    AVCodecContext* decoder = codec ? avcodec_alloc_context3(codec) : nullptr;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    struct Owned {
        AVCodecContext*& c;
        AVPacket*& p;
        AVFrame*& f;
        ~Owned() { av_frame_free(&f); av_packet_free(&p); avcodec_free_context(&c); }
    } owned{decoder, packet, frame};
    if (!decoder || !packet || !frame || avcodec_open2(decoder, codec, nullptr) < 0) return false;
    if (av_new_packet(packet, int(riff.size())) < 0) return false;
    std::memcpy(packet->data, riff.constData(), size_t(riff.size()));
    if (avcodec_send_packet(decoder, packet) < 0 || avcodec_receive_frame(decoder, frame) < 0) return false;
    if (frame->format != AV_PIX_FMT_YUV420P) return false;
    out = yuv420pLimitedToRgb(frame, false);
    return true;
}

void verifySwatches(const QImage& image, const QString& label, double height = 0.5, int tolerance = kTolerance) {
    QVERIFY2(!image.isNull(), qPrintable(label + ": image is null"));
    QVERIFY2(image.width() >= 16 && image.height() >= 4, qPrintable(label + ": image too small"));
    const int y = int(image.height() * height);
    for (int i = 0; i < int(kSwatches.size()); ++i) {
        const auto& expected = kSwatches[size_t(i)];
        const int x = (2 * i + 1) * image.width() / (2 * int(kSwatches.size()));
        const QColor actual(image.pixel(x, y));
        const int dr = std::abs(actual.red() - expected.r);
        const int dg = std::abs(actual.green() - expected.g);
        const int db = std::abs(actual.blue() - expected.b);
        const int delta = std::max({dr, dg, db});
        QVERIFY2(delta <= tolerance,
                 qPrintable(QStringLiteral("%1 %2: got (%3,%4,%5) expected (%6,%7,%8) delta=%9")
                                .arg(label, QLatin1String(expected.name))
                                .arg(actual.red()).arg(actual.green()).arg(actual.blue())
                                .arg(expected.r).arg(expected.g).arg(expected.b)
                                .arg(delta)));
    }
}

}  // namespace

// #3683: every libswscale preview/playback/filmstrip/skimmer/poster path
// respects AVFrame::colorspace and AVFrame::color_range, and stays consistent
// with libavfilter export.
class FrameColorspaceTest : public QObject {
    Q_OBJECT
    QTemporaryDir dir_;

private slots:
    void initTestCase() { QVERIFY(dir_.isValid()); }

    void allPathsMatchClipColorspace_data() {
        QTest::addColumn<QString>("name");
        QTest::addColumn<int>("codecId");
        QTest::addColumn<int>("pixFmt");
        QTest::addColumn<int>("tagSpace");
        QTest::addColumn<int>("tagRange");
        QTest::addColumn<bool>("encodeBt709");
        QTest::addColumn<bool>("encodeFullRange");

        QTest::newRow("bt709_limited")
            << QStringLiteral("bt709") << int(AV_CODEC_ID_FFV1) << int(AV_PIX_FMT_YUV420P)
            << int(AVCOL_SPC_BT709) << int(AVCOL_RANGE_MPEG) << true << false;
        QTest::newRow("bt601_limited")
            << QStringLiteral("bt601") << int(AV_CODEC_ID_FFV1) << int(AV_PIX_FMT_YUV420P)
            << int(AVCOL_SPC_SMPTE170M) << int(AVCOL_RANGE_MPEG) << false << false;
        QTest::newRow("untagged_bt601")
            << QStringLiteral("untagged") << int(AV_CODEC_ID_FFV1) << int(AV_PIX_FMT_YUV420P)
            << int(AVCOL_SPC_UNSPECIFIED) << int(AVCOL_RANGE_UNSPECIFIED) << false << false;
        QTest::newRow("full_range_bt709")
            << QStringLiteral("full_bt709") << int(AV_CODEC_ID_FFV1) << int(AV_PIX_FMT_YUV420P)
            << int(AVCOL_SPC_BT709) << int(AVCOL_RANGE_JPEG) << true << true;
        QTest::newRow("full_range_mjpeg")
            << QStringLiteral("full_mjpeg") << int(AV_CODEC_ID_MJPEG) << int(AV_PIX_FMT_YUVJ420P)
            << int(AVCOL_SPC_SMPTE170M) << int(AVCOL_RANGE_JPEG) << false << true;
    }

    void allPathsMatchClipColorspace() {
        QFETCH(QString, name);
        QFETCH(int, codecId);
        QFETCH(int, pixFmt);
        QFETCH(int, tagSpace);
        QFETCH(int, tagRange);
        QFETCH(bool, encodeBt709);
        QFETCH(bool, encodeFullRange);

        const QString clip = dir_.filePath(name + ".mkv");
        QVERIFY(writeClip(clip, AVCodecID(codecId), AVPixelFormat(pixFmt),
                          AVColorSpace(tagSpace), AVColorRange(tagRange),
                          encodeBt709, encodeFullRange));

        // 1. previewFrame (ClipExporter::frameToImage)
        {
            QImage img;
            const auto err = previewFrame(clip, {}, {}, 200'000, 1280, {kWidth, kHeight}, img);
            QVERIFY2(!err, qPrintable(err.message));
            verifySwatches(img, name + "/previewFrame");
        }

        // 2. FrameSequence::next (ClipExporter playback)
        {
            FrameSequence seq;
            HwDecodeHooks hooks;
            hooks.mode = HwDecodeMode::SoftwareOnly;
            seq.setDecodeHooksForTest(hooks);
            const auto err = seq.open(clip, 0);
            QVERIFY2(!err, qPrintable(err.message));
            QImage img;
            qint64 pts = 0;
            putgd::Error nextErr;
            QVERIFY(seq.next({}, 1280, {kWidth, kHeight}, img, pts, &nextErr));
            QVERIFY2(!nextErr, qPrintable(nextErr.message));
            verifySwatches(img, name + "/FrameSequence");
        }

        // 3. Filmstrip timeline tiles (Filmstrip::Private::run)
        {
            Filmstrip strip;
            HwDecodeHooks hooks;
            hooks.mode = HwDecodeMode::SoftwareOnly;
            strip.setDecodeHooksForTest(hooks);
            QSignalSpy ready(&strip, &Filmstrip::tileReady);
            strip.open(clip, 1'000'000, {kWidth, kHeight});
            strip.request({200'000}, {128, 32});
            QVERIFY2(ready.wait(5000), qPrintable(name + ": filmstrip tileReady timed out"));
            verifySwatches(ready.first().at(2).value<QImage>(), name + "/Filmstrip");
        }

        // 4. FrameSkimmer review/skim frames (Filmstrip::FrameSkimmer::renderScaled)
        {
            FrameSkimmer skimmer;
            HwDecodeHooks hooks;
            hooks.mode = HwDecodeMode::SoftwareOnly;
            skimmer.setDecodeHooksForTest(hooks);
            QSignalSpy ready(&skimmer, &FrameSkimmer::frameReady);
            skimmer.open(clip, {kWidth, kHeight});
            skimmer.request(200'000, {}, 1280);
            QVERIFY2(ready.wait(5000), qPrintable(name + ": skimmer frameReady timed out"));
            verifySwatches(ready.first().at(2).value<QImage>(), name + "/FrameSkimmer");
        }

        // 5. History poster (Poster::renderPoster)
        {
            Poster poster;
            const auto err = renderPoster(clip, 256, 100'000'000, poster);
            QVERIFY2(!err, qPrintable(err.message));
            verifySwatches(poster.image, name + "/Poster");
        }
    }

    void scalerUpdatesWhenOnlyColorspaceOrRangeChanges() {
        AVFrame* frame = av_frame_alloc();
        QVERIFY(frame);
        frame->format = AV_PIX_FMT_YUV420P;
        frame->width = kWidth;
        frame->height = kHeight;
        QCOMPARE(av_frame_get_buffer(frame, 0), 0);

        FrameScaler scaler;
        QImage out;

        // First frame: BT.601 limited range
        frame->colorspace = AVCOL_SPC_SMPTE170M;
        frame->color_range = AVCOL_RANGE_MPEG;
        fillSwatches(frame, false, false);
        QVERIFY(scaler.scale(frame, {kWidth, kHeight}, ScaleFilter::Point, out));
        verifySwatches(out, "reuse/bt601");

        // Second frame: identical geometry/format/filter, switched to BT.709 limited range
        frame->colorspace = AVCOL_SPC_BT709;
        frame->color_range = AVCOL_RANGE_MPEG;
        fillSwatches(frame, true, false);
        QVERIFY(scaler.scale(frame, {kWidth, kHeight}, ScaleFilter::Point, out));
        verifySwatches(out, "reuse/bt709");

        // Third frame: identical geometry/format/filter/matrix, switched to full range
        frame->colorspace = AVCOL_SPC_BT709;
        frame->color_range = AVCOL_RANGE_JPEG;
        fillSwatches(frame, true, true);
        QVERIFY(scaler.scale(frame, {kWidth, kHeight}, ScaleFilter::Point, out));
        verifySwatches(out, "reuse/bt709_full");

        // Fourth frame: untagged range restores libswscale's default (limited for YUV420P)
        frame->colorspace = AVCOL_SPC_UNSPECIFIED;
        frame->color_range = AVCOL_RANGE_UNSPECIFIED;
        fillSwatches(frame, false, false);
        QVERIFY(scaler.scale(frame, {kWidth, kHeight}, ScaleFilter::Point, out));
        verifySwatches(out, "reuse/untagged_default");

        av_frame_free(&frame);
    }

    // #4290: an MP4 or WebM shows the clip's colors when it is read with the color
    // tags it carries, whatever the clip, the size, the encoder and the edit.
    void exportsShowTheClipsColorsAsTagged_data() {
        QTest::addColumn<QString>("format");
        QTest::addColumn<QString>("codec");
        QTest::addColumn<QSize>("size");
        QTest::addColumn<int>("maxEdge");
        QTest::addColumn<int>("tagSpace");
        QTest::addColumn<bool>("encodeBt709");
        QTest::addColumn<bool>("covers");
        QTest::addColumn<bool>("drawing");
        const QSize small(640, 360), hd(1280, 720);
        const int bt709 = AVCOL_SPC_BT709, bt601 = AVCOL_SPC_SMPTE170M, none = AVCOL_SPC_UNSPECIFIED;
        const QString mp4 = "mp4", h264 = "h264";
        QTest::newRow("h264 small") << mp4 << h264 << small << 0 << bt709 << true << false << false;
        QTest::newRow("h264 hd") << mp4 << h264 << hd << 0 << bt709 << true << false << false;
        QTest::newRow("h264 from a BT.601 clip") << mp4 << h264 << small << 0 << bt601 << false << false << false;
        QTest::newRow("h264 from an untagged hd clip") << mp4 << h264 << hd << 0 << none << true << false << false;
        QTest::newRow("h264 from an untagged small clip") << mp4 << h264 << small << 0 << none << false << false << false;
        QTest::newRow("h264 covers") << mp4 << h264 << small << 0 << bt709 << true << true << false;
        QTest::newRow("h264 covers, scaled down") << mp4 << h264 << hd << 640 << bt709 << true << true << false;
        QTest::newRow("h264 drawing") << mp4 << h264 << hd << 0 << bt709 << true << false << true;
        QTest::newRow("h264 covers and drawing") << mp4 << h264 << small << 0 << bt709 << true << true << true;
        QTest::newRow("h265 small") << mp4 << QStringLiteral("h265") << small << 0 << bt709 << true << false << false;
        // An AMD card opens its encoder for these sizes and then refuses the pictures (#4575).
        QTest::newRow("h264 120 lines high") << mp4 << h264 << QSize(640, 120) << 0 << bt709 << true << false << false;
        QTest::newRow("h265 124 lines high") << mp4 << QStringLiteral("h265") << QSize(640, 124) << 0 << bt709 << true << false << false;
        QTest::newRow("webm small") << QStringLiteral("webm") << QStringLiteral("vp9") << small << 0 << bt709 << true << false << false;
        QTest::newRow("webm covers and drawing") << QStringLiteral("webm") << QStringLiteral("vp9") << small << 0 << bt709 << true << true << true;
    }

    void exportsShowTheClipsColorsAsTagged() {
        QFETCH(QString, format);
        QFETCH(QString, codec);
        QFETCH(QSize, size);
        QFETCH(int, maxEdge);
        QFETCH(int, tagSpace);
        QFETCH(bool, encodeBt709);
        QFETCH(bool, covers);
        QFETCH(bool, drawing);
        const QString clip = dir_.filePath("tagged.mkv");
        QVERIFY(writeClip(clip, AV_CODEC_ID_FFV1, AV_PIX_FMT_YUV420P, AVColorSpace(tagSpace),
                          tagSpace == AVCOL_SPC_UNSPECIFIED ? AVCOL_RANGE_UNSPECIFIED : AVCOL_RANGE_MPEG, encodeBt709, false, size));

        ExportRequest req;
        req.input = clip;
        req.output = dir_.filePath("tagged." + format);
        req.durationUs = 1'000'000;
        req.canvas = size;
        req.config.format = format;
        req.config.codec = codec;
        req.config.fps = kFps;
        if (maxEdge > 0) req.config.maxEdge = maxEdge;
        req.config.audio.system = false;
        const int w = size.width(), h = size.height(), band = w / int(kSwatches.size());
        if (covers) {
            // A blur inside each of two bands leaves its flat color as it was. Two of them, so
            // the second reads the YUV the first one's overlay wrote.
            for (int i : {0, 1}) {
                putgd::RecordingMask blur;
                blur.id = QStringLiteral("blur%1").arg(i);
                blur.kind = QStringLiteral("blur");
                blur.rect = QRect(i * band + band / 4, h / 2, band / 2, h / 4);
                blur.strength = 8;
                blur.end = 1'000'000;
                req.edit.masks.append(blur);
            }
            putgd::RecordingMask solid;
            solid.id = QStringLiteral("solid");
            solid.kind = QStringLiteral("solid");
            solid.rect = QRect(w - band, h * 3 / 4, band, h / 4);
            solid.end = 1'000'000;
            req.edit.masks.append(solid);
        }
        if (drawing) {
            putgd::RecordingMask mark;
            mark.id = QStringLiteral("highlight");
            mark.kind = QStringLiteral("highlighter");
            mark.rect = QRect(0, 0, w / 8, h / 8);
            mark.end = 1'000'000;
            mark.mark.color = QStringLiteral("#ff0000");
            mark.mark.size = 6;
            req.edit.masks.append(mark);
        }
        ExportResult result;
        std::atomic_bool cancelled{false};
        const auto error = exportClip(req, result, cancelled);
        if (error.code == QLatin1String("recording_unsupported")) QSKIP(qPrintable(error.message));
        QVERIFY2(!error, qPrintable(error.message));

        Exported exported;
        QVERIFY(readExport(req.output, exported));
        QCOMPARE(int(exported.space), int(AVCOL_SPC_SMPTE170M));
        QCOMPARE(int(exported.primaries), int(AVCOL_PRI_BT709));
        QCOMPARE(int(exported.transfer), int(AVCOL_TRC_BT709));
        QCOMPARE(int(exported.range), int(AVCOL_RANGE_MPEG));
        // The encoders are lossy; a wrong matrix is off by 20 to 40.
        constexpr int lossy = 8;
        verifySwatches(exported.image, result.videoEncoder + "/plain", 0.3, lossy);
        verifySwatches(exported.image, result.videoEncoder + "/blurred", 0.62, lossy);
        if (covers) {
            const QColor hidden(exported.image.pixel(exported.image.width() * 7 / 8, exported.image.height() * 7 / 8));
            QVERIFY2(std::max({hidden.red(), hidden.green(), hidden.blue()}) <= lossy, qPrintable(hidden.name()));
        }
    }

    void aCardThatRefusesEveryPictureIsLeftOut_data() {
        QTest::addColumn<QString>("format");
        QTest::addColumn<int>("refusesAt");
        QTest::addColumn<bool>("saved");
        QTest::newRow("mp4, the first picture") << "mp4" << 0 << true;
        QTest::newRow("gif, the first picture") << "gif" << 0 << true;
        // The gif encoder returns every picture at once, so five are in the file by then.
        QTest::newRow("gif, after five good pictures") << "gif" << 5 << false;
    }

    // #4575: the export starts over in software when the graphics card encodes
    // nothing. A card that fails later ends the export and leaves no half file.
    void aCardThatRefusesEveryPictureIsLeftOut() {
        QFETCH(QString, format);
        QFETCH(int, refusesAt);
        QFETCH(bool, saved);
        const QString clip = dir_.filePath("refused.mkv");
        const QSize size(640, 120);
        QVERIFY(writeClip(clip, AV_CODEC_ID_FFV1, AV_PIX_FMT_YUV420P, AVCOL_SPC_BT709, AVCOL_RANGE_MPEG, true, false, size));
        QFile source(clip);
        QVERIFY(source.open(QIODevice::ReadOnly));
        const auto before = source.readAll();

        ExportRequest req;
        req.input = clip;
        req.output = dir_.filePath(QStringLiteral("refused-%1.%2").arg(refusesAt).arg(format));
        req.durationUs = 1'000'000;
        req.canvas = size;
        req.config.format = format;
        req.config.codec = QStringLiteral("h264");
        req.config.fps = kFps;
        req.config.audio.system = false;
        req.simulatedCardRefusesAt = refusesAt;
        ExportResult result;
        std::atomic_bool cancelled{false};
        QList<double> progress;
        const auto error = exportClip(req, result, cancelled, [&](double fraction) { progress.append(fraction); });
        if (error.code == QLatin1String("recording_unsupported")) QSKIP(qPrintable(error.message));
        QVERIFY2(bool(error) != saved, qPrintable(error.message));
        QCOMPARE(QFileInfo::exists(req.output), saved);
        if (saved) {
            QCOMPARE(result.frames, kFrames);
            QVERIFY2(!result.videoEncoder.endsWith("_vaapi") && !result.videoEncoder.endsWith("_nvenc"), qPrintable(result.videoEncoder));
            QVERIFY(std::adjacent_find(progress.cbegin(), progress.cend(), std::greater_equal<>()) == progress.cend());
            QCOMPARE(progress.last(), 1.0);
            qint64 durationUs = 0;
            QSize canvas;
            QVERIFY(!putgd::record::probeClip(req.output, durationUs, canvas));
            QCOMPARE(canvas, size);
        }
        QVERIFY(source.seek(0));
        QCOMPARE(source.readAll(), before);
    }

    void previewBlurAndExportMatchForBt709() {
        const QString clip = dir_.filePath("bt709_blur.mkv");
        QVERIFY(writeClip(clip, AV_CODEC_ID_FFV1, AV_PIX_FMT_YUV420P,
                          AVCOL_SPC_BT709, AVCOL_RANGE_MPEG, true, false));

        putgd::RecordingEdit edit;
        putgd::RecordingMask blur;
        blur.kind = QStringLiteral("blur");
        blur.rect = QRect(0, 0, kWidth / 2, kHeight);  // spans red + green seam
        blur.strength = 8;
        blur.start = 0;
        blur.end = 1'000'000;
        edit.masks.append(blur);

        putgd::RecordingMask solid;
        solid.kind = QStringLiteral("solid");
        solid.rect = QRect(kWidth * 3 / 4, 0, kWidth / 4, kHeight);  // covers grey band
        solid.start = 0;
        solid.end = 1'000'000;
        edit.masks.append(solid);

        QImage preview;
        QVERIFY(!previewFrame(clip, edit, {}, 200'000, 1280, {kWidth, kHeight}, preview));

        ExportRequest req;
        req.input = clip;
        req.output = dir_.filePath("bt709_blur.gif");
        req.durationUs = 1'000'000;
        req.canvas = {kWidth, kHeight};
        req.edit = edit;
        req.config.format = QStringLiteral("gif");
        req.config.fps = kFps;
        req.config.audio.system = false;
        ExportResult result;
        std::atomic_bool cancelled{false};
        const auto expErr = exportClip(req, result, cancelled);
        QVERIFY2(!expErr, qPrintable(expErr.message));

        QImage exported(req.output);
        QVERIFY(!exported.isNull());
        QCOMPARE(exported.size(), preview.size());

        // Compare blurred red center, blurred red/green seam, blurred green center, unblurred blue, and solid black.
        for (const QPoint& pt : {QPoint(16, kHeight / 2), QPoint(64, kHeight / 2),
                                 QPoint(112, kHeight / 2), QPoint(160, kHeight / 2),
                                 QPoint(224, kHeight / 2)}) {
            const QColor p(preview.pixel(pt));
            const QColor e(exported.pixel(pt));
            const int delta = std::max({std::abs(p.red() - e.red()),
                                        std::abs(p.green() - e.green()),
                                        std::abs(p.blue() - e.blue())});
            QVERIFY2(delta <= 8,
                     qPrintable(QStringLiteral("point (%1,%2): preview=(%3,%4,%5) export=(%6,%7,%8) delta=%9")
                                    .arg(pt.x()).arg(pt.y())
                                    .arg(p.red()).arg(p.green()).arg(p.blue())
                                    .arg(e.red()).arg(e.green()).arg(e.blue())
                                    .arg(delta)));
        }
    }

    void colorspaceFastPathMeasuredBt709_data() {
        QTest::addColumn<QString>("format");
        QTest::addColumn<QString>("codec");
        QTest::addColumn<int>("space");
        QTest::addColumn<int>("range");
        QTest::addColumn<int>("primaries");
        QTest::addColumn<int>("transfer");
        QTest::addColumn<QSize>("size");
        QTest::addColumn<bool>("withCut");
        QTest::addColumn<int>("maxEdge");
        QTest::addColumn<bool>("expectColorspace");

        const QSize small(640, 360), hd(1280, 720), nonMod16Even(638, 358), odd(639, 359);
        const int spc709 = AVCOL_SPC_BT709, spcNone = AVCOL_SPC_UNSPECIFIED;
        const int tv = AVCOL_RANGE_MPEG, rangeNone = AVCOL_RANGE_UNSPECIFIED;
        const int pri709 = AVCOL_PRI_BT709, priNone = AVCOL_PRI_UNSPECIFIED;
        const int srgb = AVCOL_TRC_IEC61966_2_1, trc709 = AVCOL_TRC_BT709,
                  gamma22 = AVCOL_TRC_GAMMA22, trcNone = AVCOL_TRC_UNSPECIFIED;
        const QString mp4 = QStringLiteral("mp4"), h264 = QStringLiteral("h264");
        const QString webm = QStringLiteral("webm"), vp9 = QStringLiteral("vp9");
        // Real put.gd VA-API working.mkv tags: AMD tags iec61966-2-1, Intel tags bt470m.
        QTest::newRow("mp4 iec61966-2-1") << mp4 << h264 << spc709 << tv << pri709 << srgb << small << false << 0 << true;
        QTest::newRow("mp4 bt470m trc") << mp4 << h264 << spc709 << tv << pri709 << gamma22 << small << false << 0 << true;
        QTest::newRow("mp4 bt709 trc") << mp4 << h264 << spc709 << tv << pri709 << trc709 << small << false << 0 << true;
        QTest::newRow("mp4 untagged primaries and trc") << mp4 << h264 << spc709 << tv << priNone << trcNone << small << false << 0 << true;
        QTest::newRow("webm iec61966-2-1") << webm << vp9 << spc709 << tv << pri709 << srgb << small << false << 0 << true;
        QTest::newRow("webp iec61966-2-1") << QStringLiteral("webp") << QString() << spc709 << tv << pri709 << srgb << small << false << 0 << true;
        QTest::newRow("mp4 iec61966-2-1 with cut") << mp4 << h264 << spc709 << tv << pri709 << srgb << small << true << 0 << true;
        QTest::newRow("mp4 even non-mod16") << mp4 << h264 << spc709 << tv << pri709 << srgb << nonMod16Even << false << 0 << true;
        // Guard exclusions stay on scale cleanly
        QTest::newRow("mp4 untagged matrix hd") << mp4 << h264 << spcNone << tv << pri709 << trc709 << hd << false << 0 << false;
        QTest::newRow("mp4 untagged range") << mp4 << h264 << spc709 << rangeNone << pri709 << trc709 << small << false << 0 << false;
        QTest::newRow("webm odd dimensions") << webm << vp9 << spc709 << tv << pri709 << srgb << odd << false << 0 << false;
        QTest::newRow("mp4 resized") << mp4 << h264 << spc709 << tv << pri709 << srgb << small << false << 320 << false;
        QTest::newRow("gif excluded") << QStringLiteral("gif") << QString() << spc709 << tv << pri709 << srgb << small << false << 0 << false;
    }

    void colorspaceFastPathMeasuredBt709() {
        QFETCH(QString, format);
        QFETCH(QString, codec);
        QFETCH(int, space);
        QFETCH(int, range);
        QFETCH(int, primaries);
        QFETCH(int, transfer);
        QFETCH(QSize, size);
        QFETCH(bool, withCut);
        QFETCH(int, maxEdge);
        QFETCH(bool, expectColorspace);

        const QString clip = dir_.filePath(QStringLiteral("measured_%1x%2_%3_%4_%5_%6.mkv")
                                               .arg(size.width()).arg(size.height())
                                               .arg(space).arg(range).arg(primaries).arg(transfer));
        QVERIFY(writeClip(clip, AV_CODEC_ID_FFV1, AV_PIX_FMT_YUV420P,
                          AVColorSpace(space), AVColorRange(range), true, false, size,
                          AVColorPrimaries(primaries), AVColorTransferCharacteristic(transfer)));

        ExportRequest req;
        req.input = clip;
        req.output = dir_.filePath(QStringLiteral("measured_%1.%2").arg(QString::fromLatin1(QTest::currentDataTag()).replace(' ', '_'), format));
        req.durationUs = 1'000'000;
        req.canvas = size;
        req.config.format = format;
        req.config.codec = codec;
        req.config.fps = kFps;
        if (maxEdge > 0) req.config.maxEdge = maxEdge;
        req.config.audio.system = false;
        if (withCut) req.edit.cuts.append({QStringLiteral("c1"), 400'000, 600'000});

        ExportResult result;
        std::atomic_bool cancelled{false};
        const auto error = exportClip(req, result, cancelled);
        if (error.code == QLatin1String("recording_unsupported")) QSKIP(qPrintable(error.message));
        QVERIFY2(!error, qPrintable(error.message));
        QCOMPARE(result.frames, withCut ? 12 : kFrames);
#ifdef PUTGD_TESTING_HOOKS
        QCOMPARE(result.usedColorspaceFilter, expectColorspace);
#endif
        constexpr int lossy = 8;
        QImage image;
        if (format == QLatin1String("gif")) {
            image = QImage(req.output);
            QVERIFY(!image.isNull());
            verifySwatches(image, QStringLiteral("gif"), 0.5, lossy);
            return;
        }
        if (format == QLatin1String("webp")) {
            QVERIFY(readFirstWebpFrame(req.output, image));
        } else {
            Exported exported;
            QVERIFY(readExport(req.output, exported));
            QCOMPARE(int(exported.space), int(AVCOL_SPC_SMPTE170M));
            QCOMPARE(int(exported.primaries), int(AVCOL_PRI_BT709));
            QCOMPARE(int(exported.transfer), int(AVCOL_TRC_BT709));
            QCOMPARE(int(exported.range), int(AVCOL_RANGE_MPEG));
            image = exported.image;
        }
        verifySwatches(image, result.videoEncoder + "/" + format, 0.5, lossy);
        // Verify neutral grey stays accurate without an unintended sRGB->BT.709 gamma lift (which shifts 128->135).
        if (expectColorspace) {
            const QColor grey(image.pixel(image.width() * 7 / 8, image.height() / 2));
            const int greyDelta = std::max({std::abs(grey.red() - 128), std::abs(grey.green() - 128), std::abs(grey.blue() - 128)});
            QVERIFY2(greyDelta <= 3,
                     qPrintable(QStringLiteral("%1 grey=(%2,%3,%4) delta=%5")
                                    .arg(format).arg(grey.red()).arg(grey.green()).arg(grey.blue()).arg(greyDelta)));
        }
    }

#ifdef PUTGD_TESTING_HOOKS
    void colorspaceFallbackToScale_data() {
        QTest::addColumn<bool>("missingFilter");
        QTest::addColumn<bool>("graphFailure");
        QTest::newRow("missing colorspace filter") << true << false;
        QTest::newRow("colorspace graph build failure") << false << true;
    }

    void colorspaceFallbackToScale() {
        QFETCH(bool, missingFilter);
        QFETCH(bool, graphFailure);

        const QSize size(640, 360);
        const QString clip = dir_.filePath(QStringLiteral("fallback_src.mkv"));
        QVERIFY(writeClip(clip, AV_CODEC_ID_FFV1, AV_PIX_FMT_YUV420P,
                          AVCOL_SPC_BT709, AVCOL_RANGE_MPEG, true, false, size,
                          AVCOL_PRI_BT709, AVCOL_TRC_IEC61966_2_1));

        ExportRequest req;
        req.input = clip;
        req.output = dir_.filePath(QStringLiteral("fallback_%1_%2.mp4").arg(int(missingFilter)).arg(int(graphFailure)));
        req.durationUs = 1'000'000;
        req.canvas = size;
        req.config.format = QStringLiteral("mp4");
        req.config.codec = QStringLiteral("h264");
        req.config.fps = kFps;
        req.config.audio.system = false;
        req.simulateColorspaceMissing = missingFilter;
        req.simulateColorspaceGraphFailure = graphFailure;

        ExportResult result;
        std::atomic_bool cancelled{false};
        const auto error = exportClip(req, result, cancelled);
        if (error.code == QLatin1String("recording_unsupported")) QSKIP(qPrintable(error.message));
        QVERIFY2(!error, qPrintable(error.message));
        QCOMPARE(result.frames, kFrames);
        QVERIFY(!result.usedColorspaceFilter);

        Exported exported;
        QVERIFY(readExport(req.output, exported));
        QCOMPARE(int(exported.space), int(AVCOL_SPC_SMPTE170M));
        QCOMPARE(int(exported.primaries), int(AVCOL_PRI_BT709));
        QCOMPARE(int(exported.transfer), int(AVCOL_TRC_BT709));
        QCOMPARE(int(exported.range), int(AVCOL_RANGE_MPEG));
        verifySwatches(exported.image, QStringLiteral("fallback"), 0.5, 8);
    }

    // All four transfers seen on BT.709 limited-range yuv420p clips (Intel bt470m,
    // untagged, bt709, AMD iec61966-2-1) take the matrix-only colorspace filter,
    // decode to identical pixels and tags, and match or beat scale on every swatch.
    void colorspaceAllTransfersMatchIdentically() {
        struct TransferCase {
            const char* name;
            AVColorPrimaries primaries;
            AVColorTransferCharacteristic transfer;
        };
        const std::array<TransferCase, 4> cases{{
            {"bt470m", AVCOL_PRI_BT709, AVCOL_TRC_GAMMA22},
            {"untagged", AVCOL_PRI_UNSPECIFIED, AVCOL_TRC_UNSPECIFIED},
            {"bt709", AVCOL_PRI_BT709, AVCOL_TRC_BT709},
            {"iec61966-2-1", AVCOL_PRI_BT709, AVCOL_TRC_IEC61966_2_1},
        }};
        auto swatchMaxErr = [](const QImage& image, int index) {
            const auto& expected = kSwatches[size_t(index)];
            const int x = (2 * index + 1) * image.width() / (2 * int(kSwatches.size()));
            const QColor actual(image.pixel(x, image.height() / 2));
            return std::max({std::abs(actual.red() - expected.r),
                             std::abs(actual.green() - expected.g),
                             std::abs(actual.blue() - expected.b)});
        };

        const QSize size(640, 360);
        QImage referenceImage;
        QString referenceEncoder;

        for (const auto& tc : cases) {
            const QString label = QString::fromLatin1(tc.name);
            const QString clip = dir_.filePath(QStringLiteral("trc_%1.mkv").arg(label));
            QVERIFY(writeClip(clip, AV_CODEC_ID_FFV1, AV_PIX_FMT_YUV420P,
                              AVCOL_SPC_BT709, AVCOL_RANGE_MPEG, true, false, size,
                              tc.primaries, tc.transfer));

            ExportRequest req;
            req.input = clip;
            req.output = dir_.filePath(QStringLiteral("trc_%1_colorspace.mp4").arg(label));
            req.durationUs = 1'000'000;
            req.canvas = size;
            req.softwareOnly = true;
            req.config.format = QStringLiteral("mp4");
            req.config.codec = QStringLiteral("h264");
            req.config.fps = kFps;
            req.config.audio.system = false;

            ExportResult csResult;
            std::atomic_bool cancelled{false};
            const auto csErr = exportClip(req, csResult, cancelled);
            if (csErr.code == QLatin1String("recording_unsupported")) QSKIP(qPrintable(csErr.message));
            QVERIFY2(!csErr, qPrintable(csErr.message));
            QCOMPARE(csResult.frames, kFrames);
            QVERIFY2(csResult.usedColorspaceFilter, tc.name);

            Exported csExported;
            QVERIFY(readExport(req.output, csExported));
            QCOMPARE(int(csExported.space), int(AVCOL_SPC_SMPTE170M));
            QCOMPARE(int(csExported.primaries), int(AVCOL_PRI_BT709));
            QCOMPARE(int(csExported.transfer), int(AVCOL_TRC_BT709));
            QCOMPARE(int(csExported.range), int(AVCOL_RANGE_MPEG));
            verifySwatches(csExported.image, QStringLiteral("colorspace/%1").arg(label), 0.5, 8);

            if (referenceImage.isNull()) {
                referenceImage = csExported.image;
                referenceEncoder = csResult.videoEncoder;
            } else {
                QCOMPARE(csResult.videoEncoder, referenceEncoder);
                QVERIFY2(csExported.image == referenceImage,
                         qPrintable(QStringLiteral("decoded pixels differed for transfer %1").arg(label)));
            }

            req.output = dir_.filePath(QStringLiteral("trc_%1_scale.mp4").arg(label));
            req.simulateColorspaceMissing = true;
            ExportResult scaleResult;
            const auto scaleErr = exportClip(req, scaleResult, cancelled);
            QVERIFY2(!scaleErr, qPrintable(scaleErr.message));
            QCOMPARE(scaleResult.frames, kFrames);
            QVERIFY2(!scaleResult.usedColorspaceFilter, tc.name);
            QCOMPARE(scaleResult.videoEncoder, referenceEncoder);

            Exported scaleExported;
            QVERIFY(readExport(req.output, scaleExported));
            QCOMPARE(int(scaleExported.space), int(AVCOL_SPC_SMPTE170M));
            QCOMPARE(int(scaleExported.primaries), int(AVCOL_PRI_BT709));
            QCOMPARE(int(scaleExported.transfer), int(AVCOL_TRC_BT709));
            QCOMPARE(int(scaleExported.range), int(AVCOL_RANGE_MPEG));
            verifySwatches(scaleExported.image, QStringLiteral("scale/%1").arg(label), 0.5, 8);

            for (int i = 0; i < int(kSwatches.size()); ++i) {
                const int csErrSwatch = swatchMaxErr(csExported.image, i);
                const int scaleErrSwatch = swatchMaxErr(scaleExported.image, i);
                QVERIFY2(csErrSwatch <= scaleErrSwatch,
                         qPrintable(QStringLiteral("%1 %2: colorspace err=%3 > scale err=%4")
                                        .arg(label, QLatin1String(kSwatches[size_t(i)].name))
                                        .arg(csErrSwatch).arg(scaleErrSwatch)));
            }
        }
    }
#endif
};

QTEST_GUILESS_MAIN(FrameColorspaceTest)
#include "test_frame_colorspace.moc"
