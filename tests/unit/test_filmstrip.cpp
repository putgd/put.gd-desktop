#include "fixtures/Waits.h"
#include "record/Annotation.h"
#include "record/Filmstrip.h"
#include <QColor>
#include <QFile>
#include <QImage>
#include <QSignalSpy>
#include <QSize>
#include <QTemporaryDir>
#include <QTest>
#include <algorithm>
#include <cmath>
#include <functional>
#include <utility>
#include <vector>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

using namespace putgd;
using namespace putgd::record;

namespace {

struct DecodedReply {
    qint64 requestedUs = -1;
    qint64 frameUs = -1;
    QImage image;
    quint64 revision = 0;
    bool exact = false;
};

qint64 frameTimeUs(int index, int fps) {
    return qint64(std::llround(double(index) * 1'000'000.0 / fps));
}

// Writes a synthetic Matroska or MP4 / MPEG-4 clip whose top half, bottom half,
// and U chroma encode the frame index `i`, so every frame up to 2048 has a
// distinct, compression-resilient pixel signature while encoding quickly even at 4K.
bool writeSyntheticClip(const QString& path, int width, int height, int fps,
                        int frameCount, int gopSize, int maxBFrames = 0,
                        const std::function<qint64(int)>& ptsMs = {},
                        int lumaBias = 0, int* keyframeCountOut = nullptr,
                        const char* formatName = "matroska") {
    if (keyframeCountOut) *keyframeCountOut = 0;
    AVFormatContext* out = nullptr;
    if (avformat_alloc_output_context2(&out, nullptr, formatName, QFile::encodeName(path).constData()) < 0 || !out)
        return false;
    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_MPEG4);
    AVStream* stream = avformat_new_stream(out, nullptr);
    AVCodecContext* c = codec ? avcodec_alloc_context3(codec) : nullptr;
    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    bool ok = codec && stream && c && packet && frame;
    if (ok) {
        c->width = width;
        c->height = height;
        c->time_base = ptsMs ? AVRational{1, 1000} : AVRational{1, fps};
        c->framerate = {fps, 1};
        c->pix_fmt = AV_PIX_FMT_YUV420P;
        c->gop_size = std::max(1, gopSize);
        c->max_b_frames = maxBFrames;
        c->thread_count = 0;
        c->flags |= AV_CODEC_FLAG_QSCALE;
        c->global_quality = FF_QP2LAMBDA * 3;
        if (out->oformat->flags & AVFMT_GLOBALHEADER) c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        ok = avcodec_open2(c, codec, nullptr) >= 0
            && avcodec_parameters_from_context(stream->codecpar, c) >= 0;
        if (ok) stream->time_base = c->time_base;
        ok = ok
            && avio_open(&out->pb, QFile::encodeName(path).constData(), AVIO_FLAG_WRITE) >= 0
            && avformat_write_header(out, nullptr) >= 0;
    }
    int keyframesWritten = 0;
    auto drain = [&] {
        while (c && packet && avcodec_receive_packet(c, packet) == 0) {
            if (packet->flags & AV_PKT_FLAG_KEY) ++keyframesWritten;
            av_packet_rescale_ts(packet, c->time_base, stream->time_base);
            packet->stream_index = stream->index;
            if (av_interleaved_write_frame(out, packet) < 0) ok = false;
        }
    };
    const int halfH = height / 2;
    for (int i = 0; ok && i < frameCount; ++i) {
        av_frame_unref(frame);
        frame->format = AV_PIX_FMT_YUV420P;
        frame->width = width;
        frame->height = height;
        ok = av_frame_get_buffer(frame, 0) >= 0;
        if (!ok) break;
        const uint8_t topY = uint8_t(std::clamp(32 + lumaBias + (i % 16) * 11, 20, 230));
        const uint8_t botY = uint8_t(std::clamp(32 + lumaBias + ((i / 16) % 16) * 11, 20, 230));
        const uint8_t uVal = uint8_t(std::clamp(92 + ((i / 256) % 8) * 12, 40, 220));
        for (int y = 0; y < halfH; ++y)
            std::fill_n(frame->data[0] + qint64(y) * frame->linesize[0], width, topY);
        for (int y = halfH; y < height; ++y)
            std::fill_n(frame->data[0] + qint64(y) * frame->linesize[0], width, botY);
        for (int y = 0; y < height / 2; ++y) {
            std::fill_n(frame->data[1] + qint64(y) * frame->linesize[1], width / 2, uVal);
            std::fill_n(frame->data[2] + qint64(y) * frame->linesize[2], width / 2, uint8_t(128));
        }
        frame->pts = ptsMs ? ptsMs(i) : i;
        if (gopSize > 0 && i % gopSize == 0) {
            frame->pict_type = AV_PICTURE_TYPE_I;
            frame->flags |= AV_FRAME_FLAG_KEY;
        } else {
            frame->pict_type = AV_PICTURE_TYPE_NONE;
            frame->flags = 0;
        }
        ok = avcodec_send_frame(c, frame) >= 0;
        drain();
    }
    if (ok) {
        avcodec_send_frame(c, nullptr);
        drain();
        ok = av_write_trailer(out) >= 0;
    }
    if (packet) av_packet_free(&packet);
    if (frame) av_frame_free(&frame);
    if (c) avcodec_free_context(&c);
    if (out) {
        if (out->pb) avio_closep(&out->pb);
        avformat_free_context(out);
    }
    if (keyframeCountOut) *keyframeCountOut = keyframesWritten;
    return ok;
}

bool fetchFrame(FrameSkimmer& skimmer, qint64 timeUs, const FrameOverlays& edit,
                int maxEdge, DecodedReply& out, int timeoutMs = 15000) {
    QSignalSpy ready(&skimmer, &FrameSkimmer::frameReady);
    QSignalSpy failed(&skimmer, &FrameSkimmer::frameFailed);
    skimmer.request(timeUs, edit, maxEdge);
    if (!putgd::test::waitFor([&] { return !ready.isEmpty() || !failed.isEmpty(); }, timeoutMs))
        return false;
    if (!failed.isEmpty() || ready.isEmpty()) return false;
    const auto args = ready.last();
    out.requestedUs = args.at(0).toLongLong();
    out.frameUs = args.at(1).toLongLong();
    out.image = args.at(2).value<QImage>();
    out.revision = args.at(3).toULongLong();
    out.exact = args.at(4).toBool();
    return true;
}

void configureSoftware(FrameSkimmer& skimmer) {
    HwDecodeHooks hooks;
    hooks.mode = HwDecodeMode::SoftwareOnly;
    skimmer.setDecodeHooksForTest(hooks);
}

}  // namespace

class FilmstripTest : public QObject {
    Q_OBJECT
    QTemporaryDir dir_;

private slots:
    void initTestCase() { QVERIFY(dir_.isValid()); }

    void backwardMatchesForwardMultiGop_data() {
        QTest::addColumn<QString>("name");
        QTest::addColumn<QSize>("size");
        QTest::addColumn<int>("fps");
        QTest::addColumn<int>("gop");
        QTest::addColumn<int>("frames");
        QTest::newRow("1080p60_multi_gop") << QStringLiteral("1080p60.mkv") << QSize(1920, 1080) << 60 << 30 << 60;
        QTest::newRow("4k60_multi_gop") << QStringLiteral("4k60.mkv") << QSize(3840, 2160) << 60 << 24 << 48;
    }

    void backwardMatchesForwardMultiGop() {
        QFETCH(QString, name);
        QFETCH(QSize, size);
        QFETCH(int, fps);
        QFETCH(int, gop);
        QFETCH(int, frames);

        const QString clip = dir_.filePath(name);
        QVERIFY(writeSyntheticClip(clip, size.width(), size.height(), fps, frames, gop));

        FrameSkimmer ref;
        configureSoftware(ref);
        ref.setGopCacheMaxBytes(0);
        ref.open(clip, size);

        FrameSkimmer cached;
        configureSoftware(cached);
        cached.open(clip, size);

        constexpr int maxEdge = 1280;
        std::vector<DecodedReply> forwardRef(static_cast<size_t>(frames));
        for (int i = 0; i < frames; ++i) {
            const qint64 t = frameTimeUs(i, fps);
            DecodedReply got;
            QVERIFY(fetchFrame(ref, t, {}, maxEdge, forwardRef[static_cast<size_t>(i)]));
            QVERIFY(fetchFrame(cached, t, {}, maxEdge, got));
            QVERIFY(got.exact);
            QCOMPARE(got.frameUs, forwardRef[static_cast<size_t>(i)].frameUs);
            QCOMPARE(got.image, forwardRef[static_cast<size_t>(i)].image);
        }

        // Step backward across both GOPs and verify exact timestamp + pixel equality.
        for (int i = frames - 1; i >= 0; --i) {
            const qint64 t = frameTimeUs(i, fps);
            DecodedReply got;
            QVERIFY(fetchFrame(cached, t, {}, maxEdge, got));
            QVERIFY(got.exact);
            QCOMPARE(got.frameUs, forwardRef[static_cast<size_t>(i)].frameUs);
            QCOMPARE(got.image, forwardRef[static_cast<size_t>(i)].image);
            QVERIFY(cached.stats().cacheBytes <= FrameSkimmer::defaultGopCacheBytes);
            QVERIFY(cached.stats().peakCacheBytes <= FrameSkimmer::defaultGopCacheBytes);
            QVERIFY(cached.stats().cachedFrames <= FrameSkimmer::maxGopCacheFrames);
            QCOMPARE(cached.stats().cachedHwFrames, 0);
        }

        // Applying a cover overlay on a cached frame must match uncached output
        // and leave the cached clean frame untouched for subsequent edits.
        RecordingEdit edit;
        edit.revision = 7;
        RecordingMask solid;
        solid.id = QStringLiteral("m-solid");
        solid.kind = QStringLiteral("solid");
        solid.rect = QRect(100, 100, 320, 180);
        solid.start = 0;
        solid.end = frameTimeUs(frames, fps);
        RecordingMask blur;
        blur.id = QStringLiteral("m-blur");
        blur.kind = QStringLiteral("blur");
        blur.rect = QRect(500, 200, 240, 160);
        blur.strength = 12;
        blur.start = 0;
        blur.end = frameTimeUs(frames, fps);
        edit.masks = {solid, blur};
        const FrameOverlays overlays(edit);

        const qint64 sampleT = frameTimeUs(5, fps);
        DecodedReply refMasked, cachedMasked, cachedCleanAgain;
        QVERIFY(fetchFrame(ref, sampleT, overlays, maxEdge, refMasked));
        QVERIFY(fetchFrame(cached, sampleT, overlays, maxEdge, cachedMasked));
        QCOMPARE(cachedMasked.frameUs, refMasked.frameUs);
        QCOMPARE(cachedMasked.image, refMasked.image);
        QCOMPARE(cachedMasked.revision, quint64(7));
        QVERIFY(cachedMasked.image != forwardRef[5].image);

        QVERIFY(fetchFrame(cached, sampleT, {}, maxEdge, cachedCleanAgain));
        QCOMPARE(cachedCleanAgain.image, forwardRef[5].image);
    }

    void forwardAndRandomSeeksScaleOnlyTargetFrame() {
        constexpr int width = 1920, height = 1080, fps = 60, gop = 60, frames = 120;
        const QString clip = dir_.filePath(QStringLiteral("forward_random_1080p60.mkv"));
        QVERIFY(writeSyntheticClip(clip, width, height, fps, frames, gop));

        FrameSkimmer ref;
        configureSoftware(ref);
        ref.setGopCacheMaxBytes(0);
        ref.open(clip, {width, height});

        FrameSkimmer skimmer;
        configureSoftware(skimmer);
        skimmer.open(clip, {width, height});

        // 1. Cold random seek to end of GOP 0: must scale ONLY the 1 target frame.
        DecodedReply got, expected;
        QVERIFY(fetchFrame(skimmer, frameTimeUs(59, fps), {}, 1280, got));
        QVERIFY(fetchFrame(ref, frameTimeUs(59, fps), {}, 1280, expected));
        QCOMPARE(got.image, expected.image);
        QCOMPARE(skimmer.stats().framesScaled, 1);
        QCOMPARE(skimmer.stats().cachedFrames, 1);

        // 2. Random forward jump to end of GOP 1: must scale ONLY 1 more frame.
        QVERIFY(fetchFrame(skimmer, frameTimeUs(119, fps), {}, 1280, got));
        QCOMPARE(skimmer.stats().framesScaled, 2);
        QCOMPARE(skimmer.stats().cachedFrames, 1);

        // 3. Random backward jump across GOPs (without prior backward stepping):
        // must scale ONLY 1 more frame (no speculative trailing-window fill).
        QVERIFY(fetchFrame(skimmer, frameTimeUs(40, fps), {}, 1280, got));
        QCOMPARE(skimmer.stats().framesScaled, 3);
        QCOMPARE(skimmer.stats().cachedFrames, 1);

        // 4. Sequential forward stepping (41..50): 0 seeks, 1 scale per step,
        // and populates the cache for free so stepping backward 49..45 hits cache!
        const auto beforeFwd = skimmer.stats();
        for (int i = 41; i <= 50; ++i) {
            QVERIFY(fetchFrame(skimmer, frameTimeUs(i, fps), {}, 1280, got));
        }
        const auto afterFwd = skimmer.stats();
        QCOMPARE(afterFwd.seeks - beforeFwd.seeks, 0);
        QCOMPARE(afterFwd.framesScaled - beforeFwd.framesScaled, 10);

        for (int i = 49; i >= 45; --i) {
            QVERIFY(fetchFrame(skimmer, frameTimeUs(i, fps), {}, 1280, got));
            QVERIFY(fetchFrame(ref, frameTimeUs(i, fps), {}, 1280, expected));
            QCOMPARE(got.image, expected.image);
        }
        const auto afterBack = skimmer.stats();
        QCOMPARE(afterBack.framesDecoded, afterFwd.framesDecoded);
        QCOMPARE(afterBack.framesScaled, afterFwd.framesScaled);
        QCOMPARE(afterBack.seeks, afterFwd.seeks);
        QCOMPARE(afterBack.cacheHits - afterFwd.cacheHits, 5);

        // 5. Same-playhead maxEdge switch (Fit <-> 100%) re-scales from `kept`
        // without re-decoding the GOP, while clearing stale-edge GOP cache images.
        QVERIFY(fetchFrame(skimmer, frameTimeUs(55, fps), {}, 1280, got));
        const auto beforeZoom = skimmer.stats();
        QVERIFY(fetchFrame(skimmer, frameTimeUs(55, fps), {}, 1920, got));
        QVERIFY(fetchFrame(ref, frameTimeUs(55, fps), {}, 1920, expected));
        QCOMPARE(got.image.size(), QSize(1920, 1080));
        QCOMPARE(got.image, expected.image);
        QCOMPARE(skimmer.stats().framesDecoded, beforeZoom.framesDecoded);
        QCOMPARE(skimmer.stats().seeks, beforeZoom.seeks);

        QVERIFY(fetchFrame(skimmer, frameTimeUs(55, fps), {}, 1280, got));
        QVERIFY(fetchFrame(ref, frameTimeUs(55, fps), {}, 1280, expected));
        QCOMPARE(got.image.size(), QSize(1280, 720));
        QCOMPARE(got.image, expected.image);
        QCOMPARE(skimmer.stats().framesDecoded, beforeZoom.framesDecoded);
        QCOMPARE(skimmer.stats().seeks, beforeZoom.seeks);
    }

    void backwardDecodeCountIsLinearAcrossGop() {
        constexpr int width = 640, height = 360, fps = 30, gop = 30, frames = 60;
        const QString clip = dir_.filePath(QStringLiteral("linear_gop.mkv"));
        QVERIFY(writeSyntheticClip(clip, width, height, fps, frames, gop));

        FrameSkimmer uncached;
        configureSoftware(uncached);
        uncached.setGopCacheMaxBytes(0);
        uncached.open(clip, {width, height});

        FrameSkimmer cached;
        configureSoftware(cached);
        cached.open(clip, {width, height});

        // Step backward across both 30-frame GOPs (59 -> 0) under the 12-frame
        // window cap: cold frame 59 + 3 trailing-window fills per GOP (~135
        // decodes across 7 seeks vs ~930 decodes across 60 seeks uncached).
        for (int i = frames - 1; i >= 0; --i) {
            const qint64 t = frameTimeUs(i, fps);
            DecodedReply u, c;
            QVERIFY(fetchFrame(uncached, t, {}, 1280, u));
            QVERIFY(fetchFrame(cached, t, {}, 1280, c));
            QCOMPARE(c.frameUs, u.frameUs);
            QCOMPARE(c.image, u.image);
            const auto st = cached.stats();
            QVERIFY(st.cachedFrames <= FrameSkimmer::maxGopCacheFrames);
            QCOMPARE(st.cachedHwFrames, 0);
        }

        const auto uStats = uncached.stats();
        const auto cStats = cached.stats();
        // Uncached decodes ~2 * (30 * 31 / 2) = 930 frames across 60 seeks.
        QVERIFY2(uStats.framesDecoded >= 850,
                 qPrintable(QStringLiteral("expected quadratic uncached decodes, got %1").arg(uStats.framesDecoded)));
        QCOMPARE(uStats.seeks, frames);
        // Cached stays bounded to 1 cold seek + ceil(30/12)=3 fills per GOP (<=7 seeks).
        QVERIFY2(cStats.framesDecoded <= 165,
                 qPrintable(QStringLiteral("expected bounded decodes (<=165), got %1").arg(cStats.framesDecoded)));
        QVERIFY2(cStats.seeks <= 7, qPrintable(QStringLiteral("expected <=7 seeks, got %1").arg(cStats.seeks)));
        QVERIFY2(cStats.cacheHits >= frames - 7,
                 qPrintable(QStringLiteral("expected >=%1 cache hits, got %2").arg(frames - 7).arg(cStats.cacheHits)));
        QVERIFY(cStats.peakCacheBytes <= FrameSkimmer::defaultGopCacheBytes);
        QCOMPARE(cStats.cachedHwFrames, 0);
    }

    void firmMemoryCapOnLongGop4k60AndWindowBoundaries() {
        // 5-second GOP at 4K60 = 300 frames in a single GOP.
        // At maxEdge=1280, each scaled RGB32 QImage is 1280*720*4 = 3,686,400 bytes (~3.52 MiB).
        // Unscaled 4K YUV420P (~12.5 MiB) is larger than RGB32, so pre-scaled QImages are
        // stored. The firm 32 MiB cap holds at most floor(33,554,432 / 3,686,400) = 9 frames
        // (33,177,600 bytes = 31.64 MiB), well within the 12-frame ceiling.
        QCOMPARE(FrameSkimmer::defaultGopCacheBytes, qint64(32) * 1024 * 1024);
        QCOMPARE(FrameSkimmer::maxGopCacheFrames, 12);
        constexpr int width = 3840, height = 2160, fps = 60, gop = 300, frames = 300;
        constexpr int maxEdge = 1280;
        constexpr qint64 expectedFrameBytes = 1280LL * 720LL * 4LL;
        constexpr int expectedMaxFrames = int(FrameSkimmer::defaultGopCacheBytes / expectedFrameBytes);
        QCOMPARE(expectedMaxFrames, 9);

        const QString clip = dir_.filePath(QStringLiteral("4k60_long_gop_300.mkv"));
        QVERIFY(writeSyntheticClip(clip, width, height, fps, frames, gop));

        FrameSkimmer cached;
        configureSoftware(cached);
        cached.open(clip, {width, height});

        FrameSkimmer ref;
        configureSoftware(ref);
        ref.setGopCacheMaxBytes(0);
        ref.open(clip, {width, height});

        // Step backward 50 frames (299 -> 250), crossing 6 trailing-window boundaries
        // inside the single 300-frame GOP.
        std::vector<DecodedReply> got4k(50u);
        for (int idx = 0; idx < 50; ++idx) {
            const int frameIndex = frames - 1 - idx;
            const qint64 t = frameTimeUs(frameIndex, fps);
            QVERIFY(fetchFrame(cached, t, {}, maxEdge, got4k[static_cast<size_t>(idx)], 30000));
            QVERIFY(got4k[static_cast<size_t>(idx)].exact);
            QCOMPARE(got4k[static_cast<size_t>(idx)].image.size(), QSize(1280, 720));
            QCOMPARE(qint64(got4k[static_cast<size_t>(idx)].image.sizeInBytes()), expectedFrameBytes);
            const auto st = cached.stats();
            if (idx == 0) {
                // Cold jump to frame 299 must scale only the 1 target frame.
                QCOMPARE(st.framesScaled, 1);
            }
            QVERIFY2(st.cacheBytes <= FrameSkimmer::defaultGopCacheBytes,
                     qPrintable(QStringLiteral("cacheBytes %1 exceeded cap %2").arg(st.cacheBytes).arg(FrameSkimmer::defaultGopCacheBytes)));
            QVERIFY2(st.peakCacheBytes <= FrameSkimmer::defaultGopCacheBytes,
                     qPrintable(QStringLiteral("peakCacheBytes %1 exceeded cap %2").arg(st.peakCacheBytes).arg(FrameSkimmer::defaultGopCacheBytes)));
            QVERIFY2(st.cachedFrames <= expectedMaxFrames,
                     qPrintable(QStringLiteral("cachedFrames %1 exceeded max %2").arg(st.cachedFrames).arg(expectedMaxFrames)));
            QCOMPARE(st.cachedHwFrames, 0);
        }

        const auto st4k = cached.stats();
        QCOMPARE(st4k.peakCacheBytes, qint64(expectedMaxFrames) * expectedFrameBytes);
        QVERIFY2(st4k.seeks <= 7, qPrintable(QStringLiteral("expected <=7 seeks, got %1").arg(st4k.seeks)));
        QVERIFY2(st4k.cacheHits >= 43, qPrintable(QStringLiteral("expected >=43 cache hits, got %1").arg(st4k.cacheHits)));

        // Verify exact parity with uncached reference across every window boundary.
        for (const int frameIndex : {299, 298, 290, 289, 281, 280, 272, 271, 250}) {
            DecodedReply r;
            QVERIFY(fetchFrame(ref, frameTimeUs(frameIndex, fps), {}, maxEdge, r, 30000));
            const auto& c = got4k[static_cast<size_t>(frames - 1 - frameIndex)];
            QCOMPARE(c.frameUs, r.frameUs);
            QCOMPARE(c.image, r.image);
        }

        // Tight cap proof: 2 RGB32 frames worth of bytes (~1.76 MiB) on a 30-frame
        // 640x360 GOP forces repeated byte-cap evictions even for compact lazy
        // software AVFrames, verifying exact parity and forward-after-backward oscillation.
        constexpr int smallW = 640, smallH = 360, smallFps = 30, smallFrames = 30;
        const QString smallClip = dir_.filePath(QStringLiteral("tight_cap_30.mkv"));
        QVERIFY(writeSyntheticClip(smallClip, smallW, smallH, smallFps, smallFrames, smallFrames));
        const qint64 tightCap = 2LL * qint64(smallW) * qint64(smallH) * 4LL;

        FrameSkimmer tightRef;
        configureSoftware(tightRef);
        tightRef.setGopCacheMaxBytes(0);
        tightRef.open(smallClip, {smallW, smallH});

        FrameSkimmer tight;
        configureSoftware(tight);
        tight.setGopCacheMaxBytes(tightCap);
        tight.open(smallClip, {smallW, smallH});

        std::vector<DecodedReply> smallExpected(static_cast<size_t>(smallFrames));
        for (int i = 0; i < smallFrames; ++i) {
            QVERIFY(fetchFrame(tightRef, frameTimeUs(i, smallFps), {}, 1280, smallExpected[static_cast<size_t>(i)]));
        }
        bool sawLazyFrames = false;
        for (int i = smallFrames - 1; i >= 0; --i) {
            DecodedReply c;
            QVERIFY(fetchFrame(tight, frameTimeUs(i, smallFps), {}, 1280, c));
            QCOMPARE(c.frameUs, smallExpected[static_cast<size_t>(i)].frameUs);
            QCOMPARE(c.image, smallExpected[static_cast<size_t>(i)].image);
            const auto st = tight.stats();
            if (st.cachedSwFrames > 0) sawLazyFrames = true;
            QVERIFY(st.cacheBytes <= tightCap);
            QVERIFY(st.peakCacheBytes <= tightCap);
            QVERIFY(st.cachedFrames <= FrameSkimmer::maxGopCacheFrames);
            QCOMPARE(st.cachedHwFrames, 0);
        }
        QVERIFY(sawLazyFrames);
        QVERIFY(tight.stats().peakCacheBytes > 0 && tight.stats().peakCacheBytes <= tightCap);

        // Oscillate forward then backward across cached & newly-decoded frames.
        for (const int idx : {10, 11, 12, 13, 14, 13, 12, 11, 10}) {
            DecodedReply c;
            QVERIFY(fetchFrame(tight, frameTimeUs(idx, smallFps), {}, 1280, c));
            QCOMPARE(c.frameUs, smallExpected[static_cast<size_t>(idx)].frameUs);
            QCOMPARE(c.image, smallExpected[static_cast<size_t>(idx)].image);
            QVERIFY(tight.stats().peakCacheBytes <= tightCap);
            QCOMPARE(tight.stats().cachedHwFrames, 0);
        }
    }

    void lazyScalingBitExactAndAdaptiveWindow() {
        // 1. Compact software AVFrames (1280x720 YUV420P <= 1280x720 RGB32):
        // backward refill skips sws_scale on non-target frames, stores up to
        // maxGopCacheFrames (12) frames with 0 HW frames pinned, and lazy cache
        // hits produce bit-identical QImages to direct uncached decode.
        {
            constexpr int w = 1280, h = 720, fps = 30, gop = 24, frames = 24;
            constexpr int maxEdge = 1280;
            const QString clip = dir_.filePath(QStringLiteral("lazy_720p.mkv"));
            QVERIFY(writeSyntheticClip(clip, w, h, fps, frames, gop));

            FrameSkimmer ref, cached;
            configureSoftware(ref);
            configureSoftware(cached);
            ref.setGopCacheMaxBytes(0);
            ref.open(clip, {w, h});
            cached.open(clip, {w, h});

            std::vector<DecodedReply> expected(static_cast<size_t>(frames));
            for (int i = 0; i < frames; ++i)
                QVERIFY(fetchFrame(ref, frameTimeUs(i, fps), {}, maxEdge, expected[static_cast<size_t>(i)]));

            // Cold jump to frame 23: scales only target frame 23.
            DecodedReply got;
            QVERIFY(fetchFrame(cached, frameTimeUs(23, fps), {}, maxEdge, got));
            QCOMPARE(got.image, expected[23].image);
            auto st = cached.stats();
            QCOMPARE(st.framesScaled, 1);
            QCOMPARE(st.cachedFrames, 1);
            QCOMPARE(st.cachedSwFrames, 0);
            QCOMPARE(st.cachedHwFrames, 0);

            // First backward step to frame 22 triggers a 12-frame trailing-window
            // refill (frames 11..22): ONLY target frame 22 is scaled eagerly; the
            // other 11 frames are stored as compact software AVFrames.
            QVERIFY(fetchFrame(cached, frameTimeUs(22, fps), {}, maxEdge, got));
            QCOMPARE(got.image, expected[22].image);
            st = cached.stats();
            QCOMPARE(st.framesScaled, 2);
            QCOMPARE(st.cachedFrames, FrameSkimmer::maxGopCacheFrames);
            QCOMPARE(st.cachedSwFrames, FrameSkimmer::maxGopCacheFrames - 1);
            QCOMPARE(st.cachedHwFrames, 0);
            const qint64 rgbWindowBytes = qint64(FrameSkimmer::maxGopCacheFrames) * qint64(w) * qint64(h) * 4LL;
            QVERIFY2(st.cacheBytes < rgbWindowBytes,
                     qPrintable(QStringLiteral("expected compact swFrame bytes < %1, got %2").arg(rgbWindowBytes).arg(st.cacheBytes)));
            QVERIFY(st.cacheBytes <= FrameSkimmer::defaultGopCacheBytes);

            // Step backward across the 11 lazily-cached frames (21 -> 11): zero
            // seeks, zero decodes, 11 cache hits, bit-identical QImages.
            const auto beforeHits = st;
            for (int i = 21; i >= 11; --i) {
                QVERIFY(fetchFrame(cached, frameTimeUs(i, fps), {}, maxEdge, got));
                QCOMPARE(got.frameUs, expected[static_cast<size_t>(i)].frameUs);
                QCOMPARE(got.image, expected[static_cast<size_t>(i)].image);
                QCOMPARE(cached.stats().cachedHwFrames, 0);
            }
            const auto afterHits = cached.stats();
            QCOMPARE(afterHits.seeks, beforeHits.seeks);
            QCOMPARE(afterHits.framesDecoded, beforeHits.framesDecoded);
            QCOMPARE(afterHits.cacheHits - beforeHits.cacheHits, 11);
            QCOMPARE(afterHits.framesScaled - beforeHits.framesScaled, 11);

            // Applying overlays on a lazily-cached frame matches direct decode
            // bit-for-bit and leaves the cached clean software AVFrame untouched.
            RecordingEdit edit;
            edit.revision = 19;
            RecordingMask mask;
            mask.id = QStringLiteral("m-lazy");
            mask.kind = QStringLiteral("solid");
            mask.rect = QRect(80, 60, 240, 140);
            mask.start = 0;
            mask.end = frameTimeUs(frames, fps);
            edit.masks = {mask};
            const FrameOverlays overlays(edit);

            DecodedReply refMasked, cachedMasked, cachedClean;
            QVERIFY(fetchFrame(ref, frameTimeUs(15, fps), overlays, maxEdge, refMasked));
            QVERIFY(fetchFrame(cached, frameTimeUs(15, fps), overlays, maxEdge, cachedMasked));
            QCOMPARE(cachedMasked.image, refMasked.image);
            QCOMPARE(cachedMasked.revision, quint64(19));
            QVERIFY(fetchFrame(cached, frameTimeUs(15, fps), {}, maxEdge, cachedClean));
            QCOMPARE(cachedClean.image, expected[15].image);
        }

        // 2. Adaptive window cap W = clamp(int(60 / lastTransferMs), 4, 12):
        // SimulatedHardware with simulatedTransferMs = 13 ms (below the 14 ms
        // slow-hardware fallback threshold) clamps refill to W = 4 frames.
        {
            constexpr int w = 640, h = 360, fps = 30, gop = 24, frames = 24;
            const QString clip = dir_.filePath(QStringLiteral("adaptive_window.mkv"));
            QVERIFY(writeSyntheticClip(clip, w, h, fps, frames, gop));

            FrameSkimmer ref, sim;
            configureSoftware(ref);
            ref.setGopCacheMaxBytes(0);
            ref.open(clip, {w, h});

            HwDecodeHooks hooks;
            hooks.mode = HwDecodeMode::SimulatedHardware;
            hooks.simulatedTransferMs = 13;
            sim.setDecodeHooksForTest(hooks);
            sim.open(clip, {w, h});

            DecodedReply u, c;
            QVERIFY(fetchFrame(sim, frameTimeUs(23, fps), {}, 1280, c));
            QVERIFY(sim.decoder().endsWith(QStringLiteral("/simulated")));
            QCOMPARE(sim.stats().cachedFrames, 1);
            QCOMPARE(sim.stats().cachedHwFrames, 0);

            // First backward step (22): lastTransferMs=13 -> W = int(60/13) = 4.
            QVERIFY(fetchFrame(sim, frameTimeUs(22, fps), {}, 1280, c));
            QVERIFY(fetchFrame(ref, frameTimeUs(22, fps), {}, 1280, u));
            QCOMPARE(c.image, u.image);
            QVERIFY(sim.decoder().endsWith(QStringLiteral("/simulated")));
            QCOMPARE(sim.stats().cachedFrames, 4);
            QCOMPARE(sim.stats().cachedSwFrames, 3);
            QCOMPARE(sim.stats().cachedHwFrames, 0);

            // Next 3 backward steps (21..19) hit the 4-frame window without seeking.
            const int seeksAfterFill = sim.stats().seeks;
            for (const int idx : {21, 20, 19}) {
                QVERIFY(fetchFrame(sim, frameTimeUs(idx, fps), {}, 1280, c));
                QVERIFY(fetchFrame(ref, frameTimeUs(idx, fps), {}, 1280, u));
                QCOMPARE(c.image, u.image);
            }
            QCOMPARE(sim.stats().seeks, seeksAfterFill);

            // Stepping past the window (18) refills another 4-frame window.
            QVERIFY(fetchFrame(sim, frameTimeUs(18, fps), {}, 1280, c));
            QVERIFY(fetchFrame(ref, frameTimeUs(18, fps), {}, 1280, u));
            QCOMPARE(c.image, u.image);
            QCOMPARE(sim.stats().seeks, seeksAfterFill + 1);
            QCOMPARE(sim.stats().cachedFrames, 4);
            QCOMPARE(sim.stats().cachedHwFrames, 0);
        }
    }

    void badConditionsSingleFrameVfrBFramesBoundariesMaxEdgeReopen() {
        // 1. Single-frame clip: start, negative time, and repeated past-EOF seeks all
        // return the single frame cleanly with EOF cached after the first EOF probe.
        {
            const QString oneFrame = dir_.filePath(QStringLiteral("one_frame.mkv"));
            QVERIFY(writeSyntheticClip(oneFrame, 320, 180, 30, 1, 1));
            FrameSkimmer ref, cached;
            configureSoftware(ref);
            configureSoftware(cached);
            ref.setGopCacheMaxBytes(0);
            ref.open(oneFrame, {320, 180});
            cached.open(oneFrame, {320, 180});
            for (const qint64 t : {qint64(0), qint64(-500'000), qint64(5'000'000), qint64(8'000'000), qint64(0)}) {
                DecodedReply u, c;
                QVERIFY(fetchFrame(ref, t, {}, 1280, u));
                QVERIFY(fetchFrame(cached, t, {}, 1280, c));
                QCOMPARE(c.frameUs, u.frameUs);
                QCOMPARE(c.image, u.image);
            }
            QCOMPARE(cached.stats().framesDecoded, 1);
            QCOMPARE(cached.stats().seeks, 1);
            QVERIFY2(cached.stats().cacheHits >= 3,
                     qPrintable(QStringLiteral("expected >=3 hits on 1-frame clip, got %1").arg(cached.stats().cacheHits)));
        }

        // 2. B-frames clip (max_b_frames = 2) across BOTH Matroska and MP4:
        // verifies keyPos exact same-GOP identity, forward key-packet tracking
        // across B-frame reordering without DTS corruption, and isFirstKeyframe()
        // handling for positive first-keyframe PTS.
        for (const auto& spec : {std::pair{"matroska", QStringLiteral("bframes.mkv")},
                                 std::pair{"mp4", QStringLiteral("bframes.mp4")}}) {
            constexpr int w = 320, h = 180, fps = 30, gop = 24, frames = 48;
            const QString bClip = dir_.filePath(spec.second);
            int bKeyframes = 0;
            QVERIFY2(writeSyntheticClip(bClip, w, h, fps, frames, gop, /*maxBFrames=*/2, {}, 0, &bKeyframes, spec.first),
                     qPrintable(QStringLiteral("failed to write %1").arg(spec.second)));
            QVERIFY2(bKeyframes >= 2, qPrintable(QStringLiteral("%1: expected >=2 keyframes, got %2").arg(spec.second).arg(bKeyframes)));

            FrameSkimmer ref, coldBack, fwdThenBack;
            configureSoftware(ref);
            configureSoftware(coldBack);
            configureSoftware(fwdThenBack);
            ref.setGopCacheMaxBytes(0);
            ref.open(bClip, {w, h});
            coldBack.open(bClip, {w, h});
            fwdThenBack.open(bClip, {w, h});

            std::vector<DecodedReply> expected(static_cast<size_t>(frames));
            for (int i = 0; i < frames; ++i)
                QVERIFY(fetchFrame(ref, frameTimeUs(i, fps), {}, 1280, expected[static_cast<size_t>(i)]));

            // 2a. Cold backward sweep across all GOPs (47 -> 0).
            const int windowsPerGop = (gop + FrameSkimmer::maxGopCacheFrames - 1) / FrameSkimmer::maxGopCacheFrames;
            const int maxSeeks = 1 + bKeyframes * windowsPerGop;
            for (int i = frames - 1; i >= 0; --i) {
                DecodedReply c;
                QVERIFY(fetchFrame(coldBack, frameTimeUs(i, fps), {}, 1280, c));
                QCOMPARE(c.frameUs, expected[static_cast<size_t>(i)].frameUs);
                QCOMPARE(c.image, expected[static_cast<size_t>(i)].image);
                QVERIFY(coldBack.stats().cachedFrames <= FrameSkimmer::maxGopCacheFrames);
                QCOMPARE(coldBack.stats().cachedHwFrames, 0);
            }
            QVERIFY2(coldBack.stats().seeks <= maxSeeks,
                     qPrintable(QStringLiteral("%1: expected <=%2 seeks for %3 keyframes, got %4 (decoded=%5, hits=%6)")
                                    .arg(spec.second).arg(maxSeeks).arg(bKeyframes)
                                    .arg(coldBack.stats().seeks)
                                    .arg(coldBack.stats().framesDecoded)
                                    .arg(coldBack.stats().cacheHits)));
            QVERIFY2(coldBack.stats().framesDecoded <= 140,
                     qPrintable(QStringLiteral("%1: expected bounded decodes <=140, got %2")
                                    .arg(spec.second).arg(coldBack.stats().framesDecoded)));

            // Querying before start right after reaching frame 0 must hit cache
            // (proves isFirstKeyframe recognized keyPos even with B-frame PTS).
            const auto beforePreStart = coldBack.stats();
            DecodedReply preStart;
            QVERIFY(fetchFrame(coldBack, -250'000, {}, 1280, preStart));
            QCOMPARE(preStart.frameUs, expected[0].frameUs);
            QCOMPARE(preStart.image, expected[0].image);
            QCOMPARE(coldBack.stats().seeks, beforePreStart.seeks);
            QCOMPARE(coldBack.stats().cacheHits, beforePreStart.cacheHits + 1);

            // 2b. Forward walk across the GOP boundary (0 -> 47), followed
            // immediately by full backward sweep (47 -> 0) and boundary oscillation.
            for (int i = 0; i < frames; ++i) {
                DecodedReply c;
                QVERIFY(fetchFrame(fwdThenBack, frameTimeUs(i, fps), {}, 1280, c));
                QCOMPARE(c.frameUs, expected[static_cast<size_t>(i)].frameUs);
                QCOMPARE(c.image, expected[static_cast<size_t>(i)].image);
            }
            const auto afterFwdWalk = fwdThenBack.stats();
            for (int i = frames - 1; i >= 0; --i) {
                DecodedReply c;
                QVERIFY(fetchFrame(fwdThenBack, frameTimeUs(i, fps), {}, 1280, c));
                QCOMPARE(c.frameUs, expected[static_cast<size_t>(i)].frameUs);
                QCOMPARE(c.image, expected[static_cast<size_t>(i)].image);
                QVERIFY(fwdThenBack.stats().cachedFrames <= FrameSkimmer::maxGopCacheFrames);
                QCOMPARE(fwdThenBack.stats().cachedHwFrames, 0);
            }
            QVERIFY2(fwdThenBack.stats().seeks - afterFwdWalk.seeks <= maxSeeks,
                     qPrintable(QStringLiteral("%1: forward-then-backward seeks %2 exceeded %3")
                                    .arg(spec.second)
                                    .arg(fwdThenBack.stats().seeks - afterFwdWalk.seeks)
                                    .arg(maxSeeks)));

            for (const int idx : {20, 21, 22, 23, 24, 25, 26, 25, 24, 23, 22, 21, 20}) {
                DecodedReply c;
                QVERIFY(fetchFrame(fwdThenBack, frameTimeUs(idx, fps), {}, 1280, c));
                QCOMPARE(c.frameUs, expected[static_cast<size_t>(idx)].frameUs);
                QCOMPARE(c.image, expected[static_cast<size_t>(idx)].image);
                QCOMPARE(fwdThenBack.stats().cachedHwFrames, 0);
            }
        }

        // 3. Variable frame rate / gapped timeline (simulates adaptive-rate static pauses).
        {
            const std::vector<qint64> ptsTableMs{
                0, 33, 67, 250, 283, 800, 833, 867, 1500, 1533, 2200, 2233, 2900, 2933, 3500
            };
            const QString vfrClip = dir_.filePath(QStringLiteral("vfr_gaps.mkv"));
            QVERIFY(writeSyntheticClip(vfrClip, 320, 180, 30, int(ptsTableMs.size()), int(ptsTableMs.size()), 0,
                                       [&](int i) { return ptsTableMs[static_cast<size_t>(i)]; }));
            FrameSkimmer ref, cached;
            configureSoftware(ref);
            configureSoftware(cached);
            ref.setGopCacheMaxBytes(0);
            ref.open(vfrClip, {320, 180});
            cached.open(vfrClip, {320, 180});

            // Query exact frame timestamps, mid-gap timestamps, before start, and past EOF in reverse.
            const std::vector<qint64> queriesUs{
                5'000'000, 3'500'000, 3'200'000, 2'933'000, 2'900'000, 2'500'000,
                2'233'000, 2'200'000, 1'800'000, 1'533'000, 1'500'000, 1'100'000,
                867'000, 833'000, 800'000, 500'000, 283'000, 250'000, 100'000,
                67'000, 33'000, 0, -250'000
            };
            for (const qint64 t : queriesUs) {
                DecodedReply u, c;
                QVERIFY(fetchFrame(ref, t, {}, 1280, u));
                QVERIFY(fetchFrame(cached, t, {}, 1280, c));
                QCOMPARE(c.frameUs, u.frameUs);
                QCOMPARE(c.image, u.image);
            }
        }

        // 4. maxEdge changes invalidate the GOP cache and return exact resized frames.
        {
            const QString clip = dir_.filePath(QStringLiteral("max_edge.mkv"));
            QVERIFY(writeSyntheticClip(clip, 1920, 1080, 30, 15, 15));
            FrameSkimmer ref, cached;
            configureSoftware(ref);
            configureSoftware(cached);
            ref.setGopCacheMaxBytes(0);
            ref.open(clip, {1920, 1080});
            cached.open(clip, {1920, 1080});

            const qint64 t = frameTimeUs(10, 30);
            for (const int edge : {1280, 640, 1280, 1920, 960}) {
                DecodedReply u, c;
                QVERIFY(fetchFrame(ref, t, {}, edge, u));
                QVERIFY(fetchFrame(cached, t, {}, edge, c));
                QCOMPARE(c.frameUs, u.frameUs);
                QCOMPARE(c.image.size(), u.image.size());
                QCOMPARE(c.image, u.image);
                QVERIFY(cached.stats().cacheBytes <= FrameSkimmer::defaultGopCacheBytes);
            }
        }

        // 5. Reopen another clip clears the GOP cache completely; opening a missing clip fails cleanly.
        {
            const QString clipA = dir_.filePath(QStringLiteral("reopen_a.mkv"));
            const QString clipB = dir_.filePath(QStringLiteral("reopen_b.mkv"));
            QVERIFY(writeSyntheticClip(clipA, 320, 180, 30, 15, 15, 0, {}, /*lumaBias=*/0));
            QVERIFY(writeSyntheticClip(clipB, 320, 180, 30, 15, 15, 0, {}, /*lumaBias=*/45));

            FrameSkimmer refB, cached;
            configureSoftware(refB);
            configureSoftware(cached);
            refB.setGopCacheMaxBytes(0);
            refB.open(clipB, {320, 180});

            cached.open(clipA, {320, 180});
            DecodedReply a10;
            QVERIFY(fetchFrame(cached, frameTimeUs(10, 30), {}, 1280, a10));
            QVERIFY(cached.stats().cachedFrames > 0);

            cached.open(clipB, {320, 180});
            DecodedReply bRef10, bGot10, bRef9, bGot9;
            QVERIFY(fetchFrame(refB, frameTimeUs(10, 30), {}, 1280, bRef10));
            QVERIFY(fetchFrame(cached, frameTimeUs(10, 30), {}, 1280, bGot10));
            QCOMPARE(bGot10.image, bRef10.image);
            QVERIFY(bGot10.image != a10.image);

            QVERIFY(fetchFrame(refB, frameTimeUs(9, 30), {}, 1280, bRef9));
            QVERIFY(fetchFrame(cached, frameTimeUs(9, 30), {}, 1280, bGot9));
            QCOMPARE(bGot9.image, bRef9.image);

            // Reopen nonexistent clip -> failed(), cache emptied.
            QSignalSpy openFailed(&cached, &FrameSkimmer::failed);
            cached.open(dir_.filePath(QStringLiteral("does_not_exist.mkv")), {320, 180});
            QVERIFY(putgd::test::waitForSignal(openFailed, 1, 5000));
            QVERIFY(cached.failedToOpen());
            QCOMPARE(cached.stats().cachedFrames, 0);
            QCOMPARE(cached.stats().cacheBytes, qint64(0));
        }

        // 6. Simulated hardware transfer failure mid-GOP falls back cleanly to software.
        {
            const QString clip = dir_.filePath(QStringLiteral("hw_fallback.mkv"));
            QVERIFY(writeSyntheticClip(clip, 640, 360, 30, 20, 20));
            FrameSkimmer ref, fallback;
            configureSoftware(ref);
            ref.setGopCacheMaxBytes(0);
            ref.open(clip, {640, 360});

            HwDecodeHooks hooks;
            hooks.mode = HwDecodeMode::SimulatedHardware;
            hooks.failHardwareAt = 2;
            fallback.setDecodeHooksForTest(hooks);
            fallback.open(clip, {640, 360});

            for (const int idx : {19, 18, 17, 16, 15}) {
                DecodedReply u, c;
                QVERIFY(fetchFrame(ref, frameTimeUs(idx, 30), {}, 1280, u));
                QVERIFY(fetchFrame(fallback, frameTimeUs(idx, 30), {}, 1280, c));
                QCOMPARE(c.frameUs, u.frameUs);
                QCOMPARE(c.image, u.image);
            }
            QVERIFY(fallback.decoder().endsWith(QStringLiteral("/software")));
        }
    }
};

QTEST_GUILESS_MAIN(FilmstripTest)
#include "test_filmstrip.moc"
