#include "record/ClipExporter.h"
#include <QFile>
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

}  // namespace
class FrameColorspaceTest : public QObject {
    Q_OBJECT
    QTemporaryDir dir_;

private slots:
    void initTestCase() { QVERIFY(dir_.isValid()); }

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
};

QTEST_GUILESS_MAIN(FrameColorspaceTest)
#include "test_frame_colorspace.moc"
