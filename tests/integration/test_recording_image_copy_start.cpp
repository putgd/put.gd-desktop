#include "record/ClipExporter.h"
#include "record/ImageCopySource.h"
#include "record/PipeWireSource.h"
#include "record/RecordingPipeline.h"
#include "fixtures/Waits.h"
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/base/gstbasesrc.h>
#include <gst/video/video.h>
#include <mutex>
#include <vector>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
}

// #3100: the start of a recording whose frames the recorder fetches itself (Hyprland, Budgie). The
// pipeline is the real one; this ImageCopySource stands in for the compositor's and pushes a new
// picture every 20 ms from its own thread, as the real one does.
namespace putgd::record {
struct ImageCopySource::Impl {
    GstElement* appsrc = nullptr;
    std::thread thread;
    std::atomic_bool stopping{false};
    std::atomic_int pushed{0};
    int attached = 0;
    std::atomic_bool gateOpen{true};
    bool colorChart = false;
    qint64 clipTimeAtAttach = -1;  // how long the clip had been running when the pictures started
    void run() {
        while (!gateOpen && !stopping) g_usleep(5000);
        for (guint8 shade = 0; !stopping; shade += 7) {
            GstBuffer* buffer = gst_buffer_new_allocate(nullptr, 320 * 240 * 4, nullptr);
            if (colorChart) {
                GstMapInfo map{};
                if (gst_buffer_map(buffer, &map, GST_MAP_WRITE)) {
                    // 4 vertical BGRx patches (black, gray, red, green) + 1 moving top strip so frames stay distinct.
                    static constexpr std::array<std::array<guint8, 4>, 4> patches{{
                        {0, 0, 0, 255}, {128, 128, 128, 255}, {0, 0, 255, 255}, {0, 255, 0, 255},
                    }};
                    for (int y = 0; y < 240; ++y) {
                        auto* row = map.data + y * 320 * 4;
                        for (int x = 0; x < 320; ++x) {
                            const auto& c = patches[x / 80];
                            row[x * 4 + 0] = (y < 8) ? shade : c[0];
                            row[x * 4 + 1] = (y < 8) ? shade : c[1];
                            row[x * 4 + 2] = (y < 8) ? shade : c[2];
                            row[x * 4 + 3] = 255;
                        }
                    }
                    gst_buffer_unmap(buffer, &map);
                }
            } else {
                gst_buffer_memset(buffer, 0, shade, 320 * 240 * 4);
            }
            GST_BUFFER_PTS(buffer) = GstClockTime(g_get_monotonic_time()) * 1000;
            if (gst_app_src_push_buffer(GST_APP_SRC(appsrc), buffer) != GST_FLOW_OK) return;
            ++pushed;
            g_usleep(20000);
        }
    }
};
ImageCopySource::ImageCopySource() : d_(std::make_unique<Impl>()) {}
ImageCopySource::~ImageCopySource() { stop(); if (d_->appsrc) gst_object_unref(d_->appsrc); }
QString ImageCopySource::caps() const { return QStringLiteral("video/x-raw,format=BGRx,width=320,height=240,framerate=0/1"); }
void ImageCopySource::attach(GstElement* appsrc, std::function<void(Error)>) {
    if (d_->thread.joinable()) return;
    if (d_->appsrc) gst_object_unref(d_->appsrc);
    d_->appsrc = GST_ELEMENT(gst_object_ref(appsrc));
    d_->stopping = false;
    d_->pushed = 0;
    ++d_->attached;
    d_->clipTimeAtAttach = qint64(g_get_monotonic_time()) * 1000 - qint64(gst_element_get_base_time(appsrc));
    d_->thread = std::thread([d = d_.get()] { d->run(); });
}
void ImageCopySource::stop() { d_->stopping = true; if (d_->thread.joinable()) d_->thread.join(); }

// #4553: a stand-in for PipeWire's source, whose frames have the size the desktop chose. It takes the
// real one's properties and ignores them.
static std::atomic<QSize> streamed;
static GTypeClass* testPictures = nullptr;
static GstCaps* fixateStreamed(GstBaseSrc* source, GstCaps* caps) {
    const QSize size = streamed;
    // A desktop takes whichever of the offered formats has its size, not only the first one.
    GstCaps* own = gst_caps_new_simple("video/x-raw", "width", G_TYPE_INT, size.width(), "height", G_TYPE_INT, size.height(), nullptr);
    if (GstCaps* fits = gst_caps_intersect_full(own, caps, GST_CAPS_INTERSECT_FIRST); !gst_caps_is_empty(fits)) { gst_caps_unref(caps); caps = fits; }
    else gst_caps_unref(fits);
    gst_caps_unref(own);
    caps = gst_caps_make_writable(caps);
    GstStructure* format = gst_caps_get_structure(caps, 0);
    gst_structure_fixate_field_nearest_int(format, "width", size.width());
    gst_structure_fixate_field_nearest_int(format, "height", size.height());
    return GST_BASE_SRC_CLASS(testPictures)->fixate(source, caps);
}
// Once it runs, a desktop doesn't ask which size is wanted: it sends another one.
static gboolean negotiateStreamed(GstBaseSrc* source) {
    GstCaps* now = gst_pad_get_current_caps(GST_BASE_SRC_PAD(source));
    if (!now) return GST_BASE_SRC_CLASS(testPictures)->negotiate(source);
    const QSize size = streamed;
    now = gst_caps_make_writable(now);
    gst_caps_set_simple(now, "width", G_TYPE_INT, size.width(), "height", G_TYPE_INT, size.height(), nullptr);
    const gboolean sent = gst_base_src_set_caps(source, now);
    gst_caps_unref(now);
    return sent;
}
QString noSyncPipeWireSource() {
    static const QString name = QStringLiteral("putgdteststream");
    if (testPictures) return name;
    GstElementFactory* factory = gst_element_factory_find("videotestsrc");
    if (!factory) return {};
    gst_object_unref(gst_element_factory_create(factory, nullptr));
    const GType parent = gst_element_factory_get_element_type(factory);
    gst_object_unref(factory);
    testPictures = static_cast<GTypeClass*>(g_type_class_ref(parent));
    GTypeQuery query{};
    g_type_query(parent, &query);
    const GTypeInfo info{guint16(query.class_size), nullptr, nullptr, [](gpointer klass, gpointer) {
        G_OBJECT_CLASS(klass)->set_property = [](GObject*, guint, const GValue*, GParamSpec*) {};
        guint id = 0;
        for (const char* number : {"fd", "path", "min-buffers", "keepalive-time"}) g_object_class_install_property(G_OBJECT_CLASS(klass), ++id, g_param_spec_int(number, number, number, 0, G_MAXINT, 0, G_PARAM_WRITABLE));
        for (const char* yesNo : {"always-copy", "resend-last"}) g_object_class_install_property(G_OBJECT_CLASS(klass), ++id, g_param_spec_boolean(yesNo, yesNo, yesNo, false, G_PARAM_WRITABLE));
        GST_BASE_SRC_CLASS(klass)->fixate = fixateStreamed;
        GST_BASE_SRC_CLASS(klass)->negotiate = negotiateStreamed;
    }, nullptr, nullptr, guint16(query.instance_size), 0, [](GTypeInstance* instance, gpointer) { gst_base_src_set_live(GST_BASE_SRC(instance), true); }, nullptr};
    const GType type = g_type_register_static(parent, "PutgdTestStream", &info, GTypeFlags(0));
    return gst_element_register(nullptr, "putgdteststream", GST_RANK_NONE, type) ? name : QString();
}

// Stands in for a graphics card: a software encoder that states, as AMD's does, that it takes nothing below 128.
static QString cardEncoder(const QString& software) {
    static const QString name = QStringLiteral("putgdtestcard");
    if (GstElementFactory* known = gst_element_factory_find("putgdtestcard")) { gst_object_unref(known); return name; }
    GstElementFactory* factory = gst_element_factory_find(software.toUtf8().constData());
    gst_object_unref(gst_element_factory_create(factory, nullptr));
    const GType parent = gst_element_factory_get_element_type(factory);
    gst_object_unref(factory);
    GTypeQuery query{};
    g_type_query(parent, &query);
    const GTypeInfo info{guint16(query.class_size), nullptr, nullptr, [](gpointer klass, gpointer) {
        GstCaps* caps = gst_caps_from_string("video/x-raw,format=I420,width=[128,4096],height=[128,4096],framerate=[0/1,240/1]");
        gst_element_class_add_pad_template(GST_ELEMENT_CLASS(klass), gst_pad_template_new("sink", GST_PAD_SINK, GST_PAD_ALWAYS, caps));
        gst_caps_unref(caps);
    }, nullptr, nullptr, guint16(query.instance_size), 0, nullptr, nullptr};
    const GType type = g_type_register_static(parent, "PutgdTestCard", &info, GTypeFlags(0));
    return gst_element_register(nullptr, "putgdtestcard", GST_RANK_NONE, type) ? name : QString();
}

class RecordingImageCopyStart : public QObject {
    Q_OBJECT
    QTemporaryDir dir_;
    QString encoder_, failing_;
    QString clip() const { return dir_.filePath(QString::fromLatin1(QTest::currentTestFunction()) + ".mkv"); }
    RecordingPipeline::Options options(ImageCopySource& source, const QStringList& encoders) {
        RecordingPipeline::Options options;
        options.imageCopy = &source;
        options.rect = QRect(0, 0, 320, 240);
        options.output = clip();
        options.encoders = encoders;
        return options;
    }
    static qint64 framesIn(const QString& path) {
        GstElement* reader = gst_parse_launch(("filesrc location=\"" + path + "\" ! matroskademux ! fakesink name=sink sync=false").toUtf8().constData(), nullptr);
        GstElement* sink = gst_bin_get_by_name(GST_BIN(reader), "sink");
        std::atomic<qint64> frames{0};
        GstPad* pad = gst_element_get_static_pad(sink, "sink");
        gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, [](GstPad*, GstPadProbeInfo*, gpointer count) { ++*static_cast<std::atomic<qint64>*>(count); return GST_PAD_PROBE_OK; }, &frames, nullptr);
        gst_element_set_state(reader, GST_STATE_PLAYING);
        GstBus* bus = gst_element_get_bus(reader);
        GstMessage* end = gst_bus_timed_pop_filtered(bus, 10 * GST_SECOND, GstMessageType(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
        const bool whole = end && GST_MESSAGE_TYPE(end) == GST_MESSAGE_EOS;
        if (end) gst_message_unref(end);
        gst_element_set_state(reader, GST_STATE_NULL);
        for (gpointer object : {gpointer(bus), gpointer(pad), gpointer(sink), gpointer(reader)}) gst_object_unref(object);
        return whole ? frames.load() : -1;
    }
    // Decode one frame honoring its declared H.264 VUI colorspace and range
    // (previewFrame currently uses libswscale's default BT.601 matrix).
    static bool decodeFrameRespectingColorimetry(const QString& path, QImage& out, AVColorSpace& colorspace, AVColorRange& range) {
        AVFormatContext* format = nullptr;
        if (avformat_open_input(&format, path.toUtf8().constData(), nullptr, nullptr) < 0) return false;
        const auto closeFmt = qScopeGuard([&] { avformat_close_input(&format); });
        if (avformat_find_stream_info(format, nullptr) < 0) return false;
        int streamIndex = -1;
        for (unsigned i = 0; i < format->nb_streams; ++i)
            if (format->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) { streamIndex = int(i); break; }
        if (streamIndex < 0) return false;
        const AVCodecParameters* par = format->streams[streamIndex]->codecpar;
        const AVCodec* codec = avcodec_find_decoder(par->codec_id);
        if (!codec) return false;
        AVCodecContext* dec = avcodec_alloc_context3(codec);
        if (!dec) return false;
        const auto closeDec = qScopeGuard([&] { avcodec_free_context(&dec); });
        if (avcodec_parameters_to_context(dec, par) < 0 || avcodec_open2(dec, codec, nullptr) < 0) return false;
        AVPacket* pkt = av_packet_alloc();
        AVFrame* frame = av_frame_alloc();
        const auto freeMedia = qScopeGuard([&] { av_packet_free(&pkt); av_frame_free(&frame); });
        bool got = false;
        while (!got && av_read_frame(format, pkt) >= 0) {
            if (pkt->stream_index == streamIndex && avcodec_send_packet(dec, pkt) >= 0)
                got = avcodec_receive_frame(dec, frame) == 0;
            av_packet_unref(pkt);
        }
        if (!got) {
            avcodec_send_packet(dec, nullptr);
            got = avcodec_receive_frame(dec, frame) == 0;
        }
        if (!got) return false;
        colorspace = frame->colorspace;
        range = frame->color_range;
        int swsCs = SWS_CS_DEFAULT;
        if (colorspace == AVCOL_SPC_BT709) swsCs = SWS_CS_ITU709;
        else if (colorspace == AVCOL_SPC_SMPTE170M || colorspace == AVCOL_SPC_BT470BG) swsCs = SWS_CS_ITU601;
        const int srcRange = (range == AVCOL_RANGE_JPEG) ? 1 : 0;
        SwsContext* sws = sws_getContext(frame->width, frame->height, AVPixelFormat(frame->format),
                                         frame->width, frame->height, AV_PIX_FMT_BGRA, SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!sws) return false;
        const auto freeSws = qScopeGuard([&] { sws_freeContext(sws); });
        const int* table = sws_getCoefficients(swsCs);
        sws_setColorspaceDetails(sws, table, srcRange, table, 1, 0, 1 << 16, 1 << 16);
        AVFrame* rgb = av_frame_alloc();
        const auto freeRgb = qScopeGuard([&] { av_frame_free(&rgb); });
        rgb->format = AV_PIX_FMT_BGRA;
        rgb->width = frame->width;
        rgb->height = frame->height;
        if (av_frame_get_buffer(rgb, 64) < 0) return false;
        sws_scale(sws, frame->data, frame->linesize, 0, frame->height, rgb->data, rgb->linesize);
        out = QImage(frame->width, frame->height, QImage::Format_RGB32);
        for (int y = 0; y < frame->height; ++y)
            std::memcpy(out.scanLine(y), rgb->data[0] + qint64(y) * rgb->linesize[0], size_t(frame->width) * 4);
        return true;
    }
private slots:
    void initTestCase() {
        gst_init(nullptr, nullptr);
        for (const char* name : {"x264enc", "openh264enc"}) if (GstElementFactory* factory = encoder_.isEmpty() ? gst_element_factory_find(name) : nullptr) { encoder_ = name; gst_object_unref(factory); }
        if (encoder_.isEmpty()) {
            for (const char* name : {"vah264lpenc", "vah264enc"}) if (GstElementFactory* factory = encoder_.isEmpty() ? gst_element_factory_find(name) : nullptr) { encoder_ = name; gst_object_unref(factory); }
        }
        QVERIFY2(!encoder_.isEmpty(), "no H.264 encoder");
        // Starts like any other, then fails on its first picture.
        failing_ = encoder_.startsWith("va") ? QString() : ("identity error-after=1 ! " + encoder_);
    }
    // The first picture was fetched only after the start's wait of 1.5 s, which nothing but a picture
    // can end sooner: every clip began with a still picture of that length.
    void thePicturesStartWithTheClip() {
        ImageCopySource source;
        RecordingPipeline pipeline;
        const auto error = pipeline.start(options(source, {encoder_}));
        QVERIFY2(!error, qPrintable(error.message));
        QVERIFY2(source.d_->clipTimeAtAttach < 1'000'000'000, qPrintable(QStringLiteral("the pictures started %1 ms into the clip").arg(source.d_->clipTimeAtAttach / 1000000)));
        QVERIFY(source.d_->pushed > 0);
        // A slow machine's encoder may give its first picture only after the start's own wait.
        PUTGD_TRY_VERIFY(gst_element_get_state(pipeline.pipeline_, nullptr, nullptr, 0) != GST_STATE_CHANGE_ASYNC);
        pipeline.cancel();
        QVERIFY(!source.d_->thread.joinable());
    }
    void theNextEncoderStartsWithItsOwnPictures() {
        if (failing_.isEmpty()) QSKIP("software encoder required for synthetic failing encoder chain");
        ImageCopySource source;
        RecordingPipeline pipeline;
        const auto error = pipeline.start(options(source, {failing_, encoder_}));
        QVERIFY2(!error, qPrintable(error.message));
        QCOMPARE(pipeline.encoder_, encoder_); QCOMPARE(source.d_->attached, 2);
        // The clip's time is the second attempt's own, from its first picture.
        QVERIFY(source.d_->clipTimeAtAttach < 1'000'000'000);
        const int before = source.d_->pushed;
        PUTGD_TRY_VERIFY(source.d_->pushed > before + 10);
        qint64 durationUs = 0; bool stopped = false;
        pipeline.stop([&](Error e, qint64 us) { stopped = !e; durationUs = us; });
        PUTGD_TRY_VERIFY(stopped);
        QVERIFY(durationUs > 0); QVERIFY(QFileInfo(clip()).size() > 0);
        QVERIFY(!source.d_->thread.joinable());
    }
    void nothingFetchesOnAfterEveryEncoderFailed() {
        if (failing_.isEmpty()) QSKIP("software encoder required for synthetic failing encoder chain");
        ImageCopySource source;
        RecordingPipeline pipeline;
        QVERIFY(pipeline.start(options(source, {failing_})));
        QCOMPARE(source.d_->attached, 1); QVERIFY(!source.d_->thread.joinable());
        QVERIFY(!QFileInfo::exists(clip())); QVERIFY(!pipeline.frameClock_.lastKept);
    }
    // #3333: a frame may be stamped up to one period ahead, so the encoder can have one from after the
    // pause already. The first frame after the resume then had the same time, and the muxer threw it
    // away after it was encoded: a decoder that needs it shows nothing until the next key frame.
    void aPauseBehindTheLastFrameLosesNoEncodedFrame() {
        ImageCopySource source;
        RecordingPipeline pipeline;
        const auto error = pipeline.start(options(source, {encoder_}));
        QVERIFY2(!error, qPrintable(error.message));
        PUTGD_TRY_VERIFY(pipeline.video_.passed > 10);
        const auto last = pipeline.video_.lastPassed.load();
        // Exactly 30 frames long, so the first frame after it gets the last one's time to the nanosecond.
        pipeline.timeline_.pause(last);
        pipeline.timeline_.resume(last + GST_SECOND);
        const auto before = pipeline.video_.passed.load();
        PUTGD_TRY_VERIFY(pipeline.video_.passed > before + 10);
        bool stopped = false;
        pipeline.stop([&](Error e, qint64) { stopped = !e; });
        PUTGD_TRY_VERIFY(stopped);
        QCOMPARE(framesIn(clip()), pipeline.video_.passed.load());
    }
    // #4553: a scaled GNOME display sends more pixels than the desktop units the recording was asked for
    // in. The clip had the size of the frames, everything after it went by the units, and nothing could be saved.
    void aStreamIsRecordedAtTheSizeItArrivesWith_data() {
        QTest::addColumn<QSize>("stated"); QTest::addColumn<QRect>("part"); QTest::addColumn<QSize>("arrives"); QTest::addColumn<QSize>("recorded");
        QTest::newRow("a region at 100 %") << QSize(780, 420) << QRect() << QSize(780, 420) << QSize(780, 420);
        QTest::newRow("a region at 125 %, without the odd last column") << QSize(780, 420) << QRect() << QSize(975, 525) << QSize(974, 524);
        QTest::newRow("a region at 150 %") << QSize(780, 420) << QRect() << QSize(1170, 630) << QSize(1170, 630);
        QTest::newRow("a region of a shared display at 150 %") << QSize(1280, 720) << QRect(100, 51, 640, 360) << QSize(1920, 1080) << QSize(960, 540);
    }
    void aStreamIsRecordedAtTheSizeItArrivesWith() {
        QFETCH(QSize, stated); QFETCH(QRect, part); QFETCH(QSize, arrives); QFETCH(QSize, recorded);
        streamed = arrives;
        RecordingPipeline::Options options;
        options.pipewireNode = 42;
        QFile connection("/dev/null");   // only passed on, to the stand-in
        QVERIFY(connection.open(QIODevice::ReadOnly));
        options.pipewireFd = connection.handle();
        options.rect = QRect(QPoint(0, 0), stated);
        options.crop = part;
        options.followSize = true;
        options.output = clip();
        options.encoders = QStringList{encoder_};
        RecordingPipeline pipeline;
        const auto error = pipeline.start(options);
        QVERIFY2(!error, qPrintable(error.message));
        PUTGD_TRY_VERIFY(pipeline.video_.passed > 5);
        QCOMPARE(pipeline.pictureSize(), recorded);
        // The display's scale changes while it records: the clip keeps its size.
        for (const QSize& later : {arrives * 2, arrives / 2}) {
            streamed = later;
            GstElement* source = gst_bin_get_by_name(GST_BIN(pipeline.pipeline_), "src");
            GstPad* pad = gst_element_get_static_pad(source, "src");
            gst_pad_mark_reconfigure(pad);
            const auto now = [pad] {
                int width = 0;
                GstCaps* caps = gst_pad_get_current_caps(pad);
                if (caps) { gst_structure_get_int(gst_caps_get_structure(caps, 0), "width", &width); gst_caps_unref(caps); }
                return width;
            };
            PUTGD_TRY_COMPARE(now(), later.width());
            const auto before = pipeline.video_.passed.load();
            PUTGD_TRY_VERIFY(pipeline.video_.passed > before + 20);
            gst_object_unref(pad); gst_object_unref(source);
            QCOMPARE(pipeline.pictureSize(), recorded);
        }
        bool stopped = false;
        pipeline.stop([&](Error e, qint64) { stopped = !e; });
        PUTGD_TRY_VERIFY(stopped);
        qint64 durationUs = 0; QSize inClip;
        const auto unreadable = probeClip(clip(), durationUs, inClip);
        QVERIFY2(!unreadable, qPrintable(unreadable.message));
        QCOMPARE(inClip, recorded);
    }
    // Frames so small that nothing of the chosen part is left: without margins the clip would show all of a shared display.
    void aPartThatIsNotInTheFramesIsNotRecorded() {
        streamed = QSize(160, 90);
        RecordingPipeline::Options options;
        options.pipewireNode = 42;
        QFile connection("/dev/null");
        QVERIFY(connection.open(QIODevice::ReadOnly));
        options.pipewireFd = connection.handle();
        options.rect = QRect(0, 0, 1920, 1080);
        options.crop = QRect(1900, 0, 16, 16);
        options.followSize = true;
        options.output = clip();
        options.encoders = QStringList{encoder_};
        RecordingPipeline pipeline;
        const auto error = pipeline.start(options);
        QCOMPARE(error.details["reason"].toString(), QStringLiteral("stream_size_mismatch"));
        QCOMPARE(pipeline.video_.passed.load(), 0);
        QVERIFY(!QFileInfo::exists(clip()));
    }
    // The size of the frames changes with the display's scale. A ring kept to the first frame's size: it was cut
    // off in larger frames, and written behind the end of smaller ones.
    void aRingIsDrawnInFramesOfEverySize() {
        RecordingPipeline pipeline;
        pipeline.clicks().add(QPointF(280, 200), ClickOverlay::Left, 0);
        GstPad* pad = gst_pad_new("src", GST_PAD_SRC);
        const QScopeGuard cleanup([pad] { gst_object_unref(pad); });
        gst_pad_set_active(pad, TRUE);
        gst_pad_push_event(pad, gst_event_new_stream_start("rings"));
        for (const auto& [size, shown] : {std::pair(QSize(160, 120), false), std::pair(QSize(320, 240), true), std::pair(QSize(160, 120), false)}) {
            GstVideoInfo video;
            gst_video_info_set_format(&video, GST_VIDEO_FORMAT_I420, guint(size.width()), guint(size.height()));
            GstCaps* caps = gst_video_info_to_caps(&video);
            gst_pad_set_caps(pad, caps);
            gst_caps_unref(caps);
            GstBuffer* buffer = gst_buffer_new_allocate(nullptr, GST_VIDEO_INFO_SIZE(&video), nullptr);
            gst_buffer_memset(buffer, 0, 16, GST_VIDEO_INFO_SIZE(&video));
            buffer = RecordingPipeline::drawClicks(&pipeline, pad, buffer, 100'000'000);
            GstMapInfo map;
            QVERIFY(gst_buffer_map(buffer, &map, GST_MAP_READ));
            const bool ring = std::any_of(map.data, map.data + size.width() * size.height(), [](guint8 p) { return p != 16; });
            gst_buffer_unmap(buffer, &map);
            gst_buffer_unref(buffer);
            QCOMPARE(ring, shown);
        }
    }
    // #3519: modern VA encoders map to vapostproc; legacy vaapih264enc and CPU encoders stay on videoconvert.
    void gpuConverterMatchesHardwareEncoders() {
        QCOMPARE(RecordingPipeline::gpuConverterFor(QStringLiteral("vah264lpenc")), QStringLiteral("vapostproc"));
        QCOMPARE(RecordingPipeline::gpuConverterFor(QStringLiteral("vah264enc")), QStringLiteral("vapostproc"));
        QCOMPARE(RecordingPipeline::gpuConverterFor(QStringLiteral("vaapih264enc")), QString());
        QCOMPARE(RecordingPipeline::gpuConverterFor(QStringLiteral("x264enc")), QString());
        QCOMPARE(RecordingPipeline::gpuConverterFor(QStringLiteral("openh264enc")), QString());
    }
    void vaReferenceFrameBudgetUsesEncoderCaps_data() {
        QTest::addColumn<QSize>("pixels");
        QTest::addColumn<int>("fps");
        QTest::addColumn<bool>("aboveUhd30");
        QTest::newRow("1080p60") << QSize(1920, 1080) << 60 << false;
        QTest::newRow("4K30 boundary") << QSize(3840, 2160) << 30 << false;
        QTest::newRow("near-4K60") << QSize(3600, 2000) << 60 << true;
        QTest::newRow("4K60") << QSize(3840, 2160) << 60 << true;
        QTest::newRow("very large canvas") << QSize(8192, 8192) << 60 << true;
    }
    void vaReferenceFrameBudgetUsesEncoderCaps() {
        QFETCH(QSize, pixels);
        QFETCH(int, fps);
        QFETCH(bool, aboveUhd30);
        GstCaps* caps = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "NV12",
                                            "width", G_TYPE_INT, pixels.width(), "height", G_TYPE_INT, pixels.height(),
                                            "framerate", GST_TYPE_FRACTION, fps, 1, nullptr);
        const QScopeGuard cleanup([caps] { gst_caps_unref(caps); });
        QCOMPARE(RecordingPipeline::aboveUhd30(caps), aboveUhd30);
    }
    void vaEncoderDescriptionUsesBoundedVbrOnlyForAmdVah264enc() {
        // AMD GPU + VBR-capable vah264enc -> bounded VBR with min-qp=24.
        QCOMPARE(RecordingPipeline::videoEncoderDescription(QStringLiteral("vah264enc"), 6220, 30, QSize(1920, 1080), false, true, true),
                 QStringLiteral("vah264enc rate-control=vbr bitrate=6220 min-qp=24 key-int-max=60 b-frames=0"));
        QCOMPARE(RecordingPipeline::videoEncoderDescription(QStringLiteral("vah264enc"), 20000, 60, QSize(3840, 2160), false, true, true),
                 QStringLiteral("vah264enc rate-control=vbr bitrate=20000 min-qp=24 key-int-max=120 b-frames=0"));
        // Intel / non-AMD / unknown GPU + VBR-capable vah264enc -> unchanged legacy CBR.
        QCOMPARE(RecordingPipeline::videoEncoderDescription(QStringLiteral("vah264enc"), 6220, 30, QSize(1920, 1080), false, false, true),
                 QStringLiteral("vah264enc bitrate=6220 key-int-max=60 b-frames=0"));
        // AMD GPU without VBR support -> unchanged legacy CBR.
        QCOMPARE(RecordingPipeline::videoEncoderDescription(QStringLiteral("vah264enc"), 6220, 30, QSize(1920, 1080), false, true, false),
                 QStringLiteral("vah264enc bitrate=6220 key-int-max=60 b-frames=0"));
        // Intel low-power and legacy VA encoders stay untouched even when flags are true.
        QCOMPARE(RecordingPipeline::videoEncoderDescription(QStringLiteral("vah264lpenc"), 6220, 30, QSize(1920, 1080), false, true, true),
                 QStringLiteral("vah264lpenc bitrate=6220 key-int-max=60 b-frames=0"));
        QCOMPARE(RecordingPipeline::videoEncoderDescription(QStringLiteral("vaapih264enc"), 6220, 30, QSize(1920, 1080), false, true, true),
                 QStringLiteral("vaapih264enc rate-control=cqp init-qp=24 keyframe-period=60"));
    }
    void isAmdDrmNodeMatchesOnlyPciVendor1002() {
        QTemporaryDir sysfs;
        QVERIFY(sysfs.isValid());
        auto writeVendor = [&](const QString& node, const QByteArray& vendor) {
            const QString devDir = sysfs.path() + QLatin1Char('/') + node + QLatin1String("/device");
            QVERIFY(QDir().mkpath(devDir));
            QFile f(devDir + QLatin1String("/vendor"));
            QVERIFY(f.open(QIODevice::WriteOnly));
            QCOMPARE(f.write(vendor), qint64(vendor.size()));
        };
        // Simulate multi-GPU sysfs: Intel on renderD128, AMD on renderD129, NVIDIA on renderD130.
        writeVendor(QStringLiteral("renderD128"), "0x8086\n");
        writeVendor(QStringLiteral("renderD129"), "0x1002\n");
        writeVendor(QStringLiteral("renderD130"), "0x10de\n");
        writeVendor(QStringLiteral("renderD131"), "0X1002\n");

        QVERIFY(!RecordingPipeline::isAmdDrmNode(QStringLiteral("/dev/dri/renderD128"), sysfs.path()));
        QVERIFY(RecordingPipeline::isAmdDrmNode(QStringLiteral("/dev/dri/renderD129"), sysfs.path()));
        QVERIFY(!RecordingPipeline::isAmdDrmNode(QStringLiteral("/dev/dri/renderD130"), sysfs.path()));
        QVERIFY(RecordingPipeline::isAmdDrmNode(QStringLiteral("/dev/dri/renderD131"), sysfs.path()));
        QCOMPARE(RecordingPipeline::drmVendor(QStringLiteral("/dev/dri/renderD128"), sysfs.path()), QByteArray("0x8086"));
        QVERIFY(RecordingPipeline::drmVendor(QStringLiteral("/dev/dri/renderD132"), sysfs.path()).isEmpty());
        // Missing vendor file / unknown / malformed paths fail closed.
        QVERIFY(!RecordingPipeline::isAmdDrmNode(QStringLiteral("/dev/dri/renderD132"), sysfs.path()));
        QVERIFY(!RecordingPipeline::isAmdDrmNode(QStringLiteral("/dev/dri/"), sysfs.path()));
        QVERIFY(!RecordingPipeline::isAmdDrmNode(QString(), sysfs.path()));
        QVERIFY(!RecordingPipeline::isAmdDrmNode(QStringLiteral("."), sysfs.path()));
        QVERIFY(!RecordingPipeline::isAmdDrmNode(QStringLiteral(".."), sysfs.path()));
    }
    // #4569: Intel's converter garbles BGRx at about half of all widths, and takes the same bytes as BGRA. It refuses a
    // frame whose own description names another format than the caps, and prefers the format it is asked for buffers in.
    void intelIsGivenBgrxAsBgra() {
        struct Seen { int frames = 0, readable = 0, cropped = 0; QStringList formats; };
        const auto seen = [](const char* format, const char* through) {
            Seen result;
            GError* error = nullptr;
            GstElement* pipeline = gst_parse_launch(QStringLiteral("videotestsrc num-buffers=3 ! video/x-raw,format=%1,width=933,height=425 ! %2 ! fakesink name=vconv signal-handoffs=true")
                                                        .arg(QLatin1String(format), QLatin1String(through)).toUtf8().constData(), &error);
            if (error) { QTest::qFail(error->message, __FILE__, __LINE__); g_error_free(error); return result; }
            GstElement* sink = gst_bin_get_by_name(GST_BIN(pipeline), "vconv");
            GstPad* pad = gst_element_get_static_pad(sink, "sink");
            gst_pad_add_probe(pad, RecordingPipeline::bgrxProbes, &RecordingPipeline::nameBgrxAsBgra, nullptr, nullptr);
            g_signal_connect(sink, "handoff", G_CALLBACK(+[](GstElement*, GstBuffer* buffer, GstPad* at, gpointer data) {
                auto* out = static_cast<Seen*>(data);
                ++out->frames;
                GstCaps* caps = gst_pad_get_current_caps(at);
                GstVideoInfo video;
                GstVideoFrame frame;
                if (caps && gst_video_info_from_caps(&video, caps)) {
                    out->formats << QString::fromUtf8(gst_video_format_to_string(GST_VIDEO_INFO_FORMAT(&video)));
                    if (gst_video_frame_map(&frame, &video, buffer, GST_MAP_READ)) { ++out->readable; gst_video_frame_unmap(&frame); }
                }
                if (caps) gst_caps_unref(caps);
                out->cropped += gst_buffer_get_video_crop_meta(buffer) != nullptr;
            }), &result);
            gst_element_set_state(pipeline, GST_STATE_PLAYING);
            GstBus* bus = gst_element_get_bus(pipeline);
            if (GstMessage* ended = gst_bus_timed_pop_filtered(bus, 10 * GST_SECOND, GstMessageType(GST_MESSAGE_EOS | GST_MESSAGE_ERROR))) gst_message_unref(ended);
            gst_object_unref(bus);
            gst_element_set_state(pipeline, GST_STATE_NULL);
            gst_object_unref(pad);
            gst_object_unref(sink);
            gst_object_unref(pipeline);
            result.formats.removeDuplicates();
            return result;
        };
        // A window of an odd size: videocrop leaves the frame as it is and describes the part that counts.
        const auto window = seen("BGRx", "videocrop right=1 bottom=1");
        QCOMPARE(window.formats, QStringList{"BGRA"});
        QCOMPARE(window.frames, 3);
        QCOMPARE(window.readable, 3);
        QCOMPARE(window.cropped, 3);
        // A picture that is scaled on its way.
        const auto scaled = seen("BGRx", "videoscale ! video/x-raw,width=780,height=420");
        QCOMPARE(scaled.formats, QStringList{"BGRA"});
        QCOMPARE(scaled.readable, 3);
        for (const char* other : {"BGRA", "RGBx"}) {
            const auto same = seen(other, "queue");
            QCOMPARE(same.formats, QStringList{other});
            QCOMPARE(same.readable, 3);
        }
    }
    // vapostproc offers buffers in the format it is asked for, so it must never be asked for BGRx.
    void intelOffersNoBuffersForBgrx() {
        GstElement* sink = gst_element_factory_make("fakesink", nullptr);
        gst_object_ref_sink(sink);
        GstPad* pad = gst_element_get_static_pad(sink, "sink");
        static int asked;
        asked = 0;
        gst_pad_set_query_function(pad, [](GstPad*, GstObject*, GstQuery*) -> gboolean { ++asked; return TRUE; });
        gst_pad_add_probe(pad, RecordingPipeline::bgrxProbes, &RecordingPipeline::nameBgrxAsBgra, nullptr, nullptr);
        const auto ask = [&](const char* format) {
            GstCaps* caps = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, format, "width", G_TYPE_INT, 780, "height", G_TYPE_INT, 420,
                                                "framerate", GST_TYPE_FRACTION, 0, 1, nullptr);
            GstQuery* query = gst_query_new_allocation(caps, TRUE);
            const bool answered = gst_pad_query(pad, query);
            const bool takesCrop = gst_query_find_allocation_meta(query, GST_VIDEO_CROP_META_API_TYPE, nullptr);
            gst_query_unref(query);
            gst_caps_unref(caps);
            return answered && takesCrop;
        };
        QVERIFY(ask("BGRx"));
        QCOMPARE(asked, 0);
        ask("BGRA");
        QCOMPARE(asked, 1);
        gst_object_unref(pad);
        gst_object_unref(sink);
    }
    // #3519: when the GPU converter refuses the stream's format (not-negotiated), the pipeline
    // falls back to CPU videoconvert on the same encoder rather than failing or skipping it.
    void refusedGpuConverterFallsBackToCpuVideoconvert() {
        ImageCopySource source;
        RecordingPipeline pipeline;
        pipeline.gpuConverterOverride_ = QStringLiteral("capsfilter name=vconv caps=video/x-raw,format=GRAY8 ! videoconvert");
        const auto error = pipeline.start(options(source, {encoder_}));
        QVERIFY2(!error, qPrintable(error.message));
        PUTGD_TRY_VERIFY(pipeline.converter() == QStringLiteral("videoconvert") && pipeline.video_.passed > 5);
        QCOMPARE(pipeline.encoder(), encoder_);
        QCOMPARE(pipeline.status()["converter"].toString(), QStringLiteral("videoconvert"));
        bool stopped = false;
        pipeline.stop([&](Error e, qint64) { stopped = !e; });
        PUTGD_TRY_VERIFY(stopped);
        QVERIFY(framesIn(clip()) > 0);
    }
    // #3519: when the GPU converter fails during launch(), launchAny() falls back immediately
    // to CPU videoconvert on the same encoder before start() returns.
    void launchTimeVconvErrorFallsBackToCpuVideoconvert() {
        ImageCopySource source;
        RecordingPipeline pipeline;
        pipeline.gpuConverterOverride_ = QStringLiteral("nonexistent_gpu_converter_3519");
        const auto error = pipeline.start(options(source, {encoder_}));
        QVERIFY2(!error, qPrintable(error.message));
        QCOMPARE(pipeline.encoder(), encoder_);
        QCOMPARE(pipeline.converter(), QStringLiteral("videoconvert"));
        PUTGD_TRY_VERIFY(pipeline.video_.passed > 5);
        bool stopped = false;
        pipeline.stop([&](Error e, qint64) { stopped = !e; });
        PUTGD_TRY_VERIFY(stopped);
        QVERIFY(framesIn(clip()) > 0);
    }
    // #3519: when the GPU converter fails on the first buffer after PLAYING (before any frame is
    // encoded), poll() relaunches with CPU videoconvert on the same encoder.
    void postStartGpuConverterFailureFallsBackToCpuVideoconvert() {
        ImageCopySource source;
        source.d_->gateOpen = false; // hold first frame until start() returns so failure arrives in poll()
        RecordingPipeline pipeline;
        pipeline.gpuConverterOverride_ = QStringLiteral("identity name=vconv error-after=1 ! videoconvert");
        const auto error = pipeline.start(options(source, {encoder_}));
        QVERIFY2(!error, qPrintable(error.message));
        QVERIFY(pipeline.gpuConvert_);
        source.d_->gateOpen = true;
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(pipeline.converter() == QStringLiteral("videoconvert") && pipeline.video_.passed > 5, 10000);
        QCOMPARE(pipeline.encoder(), encoder_);
        bool stopped = false;
        pipeline.stop([&](Error e, qint64) { stopped = !e; });
        PUTGD_TRY_VERIFY(stopped);
        QVERIFY(framesIn(clip()) > 0);
    }
    // #4587: the card's converter scales as well. A picture smaller than the card's encoder takes was
    // stretched to the nearest size it does, and saved like that.
    void aSizeTheCardCantEncodeIsRecordedAsItIs_data() {
        QTest::addColumn<QRect>("part"); QTest::addColumn<bool>("onCard");
        QTest::newRow("too low") << QRect(20, 20, 300, 60) << false;
        QTest::newRow("too narrow") << QRect(20, 20, 60, 200) << false;
        QTest::newRow("just too low") << QRect(20, 20, 300, 126) << false;
        QTest::newRow("the smallest it takes") << QRect(20, 20, 128, 128) << true;
        QTest::newRow("an ordinary size") << QRect(0, 0, 320, 240) << true;
    }
    void aSizeTheCardCantEncodeIsRecordedAsItIs() {
        if (encoder_.startsWith("va")) QSKIP("software encoder required to stand in for the card's");
        QFETCH(QRect, part);
        QFETCH(bool, onCard);
        const QString card = cardEncoder(encoder_);
        QVERIFY(!card.isEmpty());
        QCOMPARE(RecordingPipeline::encoderTakes(card, part.size()), onCard);
        ImageCopySource source;
        RecordingPipeline pipeline;
        pipeline.gpuConverterOverride_ = QStringLiteral("videoconvert name=vconv ! videoscale");
        auto small = options(source, {card, encoder_});
        small.crop = part;
        const auto error = pipeline.start(small);
        QVERIFY2(!error, qPrintable(error.message));
        PUTGD_TRY_VERIFY(pipeline.video_.passed > 5);
        QCOMPARE(pipeline.pictureSize(), part.size());
        QCOMPARE(pipeline.encoder(), onCard ? card : encoder_);
        bool stopped = false;
        pipeline.stop([&](Error e, qint64) { stopped = !e; });
        PUTGD_TRY_VERIFY(stopped);
        qint64 length = 0;
        QSize inClip;
        QVERIFY(!probeClip(clip(), length, inClip));
        QCOMPARE(inClip, part.size());
    }
    // A scaled display's stream has another size than was asked for, and only its first frame says which.
    void aStreamsRealSizeChoosesTheEncoder_data() {
        QTest::addColumn<QSize>("stated"); QTest::addColumn<QRect>("part"); QTest::addColumn<QSize>("arrives"); QTest::addColumn<QSize>("recorded"); QTest::addColumn<bool>("onCard");
        QTest::newRow("smaller than stated") << QSize(640, 480) << QRect(0, 0, 200, 200) << QSize(320, 240) << QSize(100, 100) << false;
        QTest::newRow("larger than stated") << QSize(640, 480) << QRect(0, 0, 200, 100) << QSize(1280, 960) << QSize(400, 200) << true;
        QTest::newRow("larger than the card takes") << QSize(2200, 200) << QRect() << QSize(4400, 400) << QSize(4400, 400) << false;
    }
    void aStreamsRealSizeChoosesTheEncoder() {
        if (encoder_.startsWith("va")) QSKIP("software encoder required to stand in for the card's");
        QFETCH(QSize, stated); QFETCH(QRect, part); QFETCH(QSize, arrives); QFETCH(QSize, recorded); QFETCH(bool, onCard);
        const QString card = cardEncoder(encoder_);
        QVERIFY(!card.isEmpty());
        streamed = arrives;
        RecordingPipeline::Options options;
        options.pipewireNode = 42;
        QFile connection("/dev/null");   // only passed on, to the stand-in
        QVERIFY(connection.open(QIODevice::ReadOnly));
        options.pipewireFd = connection.handle();
        options.rect = QRect(QPoint(0, 0), stated);
        options.crop = part;
        options.followSize = true;
        options.output = clip();
        options.encoders = QStringList{card, encoder_};
        RecordingPipeline pipeline;
        pipeline.gpuConverterOverride_ = QStringLiteral("videoconvert name=vconv ! videoscale");
        const auto error = pipeline.start(options);
        QVERIFY2(!error, qPrintable(error.message));
        PUTGD_TRY_VERIFY(pipeline.video_.passed > 5);
        QCOMPARE(pipeline.pictureSize(), recorded);
        QCOMPARE(pipeline.encoder(), onCard ? card : encoder_);
        bool stopped = false;
        pipeline.stop([&](Error e, qint64) { stopped = !e; });
        PUTGD_TRY_VERIFY(stopped);
        qint64 length = 0;
        QSize inClip;
        QVERIFY(!probeClip(clip(), length, inClip));
        QCOMPARE(inClip, recorded);
    }
    // An X11 window may have been made smaller since it was chosen, and its first frame can come after the start.
    void aWindowThatBecameTooSmallIsRecordedAsItIs() {
        if (encoder_.startsWith("va")) QSKIP("software encoder required to stand in for the card's");
        const QString card = cardEncoder(encoder_);
        QVERIFY(!card.isEmpty());
        ImageCopySource source;
        RecordingPipeline pipeline;
        pipeline.gpuConverterOverride_ = QStringLiteral("valve name=hold drop=true ! videoconvert name=vconv ! videoscale");
        auto window = options(source, {card, encoder_});
        window.window = 1;
        window.crop = QRect(20, 20, 300, 60);
        const auto error = pipeline.start(window);
        QVERIFY2(!error, qPrintable(error.message));
        QCOMPARE(pipeline.encoder(), card);
        GstElement* hold = gst_bin_get_by_name(GST_BIN(pipeline.pipeline_), "hold");
        g_object_set(hold, "drop", FALSE, nullptr);
        gst_object_unref(hold);
        PUTGD_TRY_VERIFY_WITH_TIMEOUT(pipeline.encoder() == encoder_ && pipeline.video_.passed > 5, 10000);
        QCOMPARE(pipeline.pictureSize(), window.crop.size());
        bool stopped = false;
        pipeline.stop([&](Error e, qint64) { stopped = !e; });
        PUTGD_TRY_VERIFY(stopped);
        qint64 length = 0;
        QSize inClip;
        QVERIFY(!probeClip(clip(), length, inClip));
        QCOMPARE(inClip, window.crop.size());
    }
    // #3519: on a host with VA-API + vapostproc, the pipeline uses vapostproc, keeps click highlights
    // working alongside the VA surface pool, preserves colorimetry, and honors PUTGD_RECORD_GPU_CONVERT=off.
    void vapostprocConvertsPreservesColorsAndDrawsClicksWhenAvailable() {
        QString vaEncoder;
        for (const char* name : {"vah264lpenc", "vah264enc"}) {
            if (GstElementFactory* f = gst_element_factory_find(name)) { vaEncoder = QString::fromLatin1(name); gst_object_unref(f); break; }
        }
        GstElementFactory* post = gst_element_factory_find("vapostproc");
        if (post) gst_object_unref(post);
        if (vaEncoder.isEmpty() || !post) QSKIP("VA-API encoder or vapostproc not present on this host");

        // 1. GPU path with color chart + click highlight ring.
        {
            ImageCopySource source;
            source.d_->colorChart = true;
            RecordingPipeline pipeline;
            auto opts = options(source, {vaEncoder});
            opts.output = dir_.filePath(QStringLiteral("va_gpu.mkv"));
            const auto error = pipeline.start(opts);
            QVERIFY2(!error, qPrintable(error.message));
            QCOMPARE(pipeline.encoder(), vaEncoder);
            QCOMPARE(pipeline.converter(), QStringLiteral("vapostproc"));
            QCOMPARE(pipeline.status()["converter"].toString(), QStringLiteral("vapostproc"));
            PUTGD_TRY_VERIFY(pipeline.video_.passed > 3);
            pipeline.addClick(QPointF(160, 120), ClickOverlay::Left);
            PUTGD_TRY_VERIFY(pipeline.clicks_.drawn() > 0 && pipeline.video_.passed > 15);
            qint64 durationUs = 0;
            bool stopped = false;
            pipeline.stop([&](Error e, qint64 us) { stopped = !e; durationUs = us; });
            PUTGD_TRY_VERIFY(stopped);
            QVERIFY(durationUs > 0);
            QImage frame;
            AVColorSpace colorspace = AVCOL_SPC_UNSPECIFIED;
            AVColorRange range = AVCOL_RANGE_UNSPECIFIED;
            QVERIFY(decodeFrameRespectingColorimetry(opts.output, frame, colorspace, range));
            QCOMPARE(colorspace, AVCOL_SPC_BT709);
            QCOMPARE(range, AVCOL_RANGE_MPEG);
            QCOMPARE(frame.size(), QSize(320, 240));
            const auto checkPatch = [&](int x, int r, int g, int b) {
                const QColor c = frame.pixelColor(x, 180);
                QVERIFY2(std::abs(c.red() - r) <= 5 && std::abs(c.green() - g) <= 5 && std::abs(c.blue() - b) <= 5,
                         qPrintable(QStringLiteral("patch x=%1 expected (%2,%3,%4) got (%5,%6,%7)")
                                        .arg(x).arg(r).arg(g).arg(b).arg(c.red()).arg(c.green()).arg(c.blue())));
            };
            checkPatch(40, 0, 0, 0);
            checkPatch(120, 128, 128, 128);
            checkPatch(200, 255, 0, 0);
            checkPatch(280, 0, 255, 0);
        }

        // 2. Lab override PUTGD_RECORD_GPU_CONVERT=off forces CPU videoconvert on the same VA encoder.
        {
            qputenv("PUTGD_RECORD_GPU_CONVERT", "off");
            const auto restore = qScopeGuard([] { qunsetenv("PUTGD_RECORD_GPU_CONVERT"); });
            ImageCopySource source;
            RecordingPipeline pipeline;
            auto opts = options(source, {vaEncoder});
            opts.output = dir_.filePath(QStringLiteral("va_cpu_override.mkv"));
            const auto error = pipeline.start(opts);
            QVERIFY2(!error, qPrintable(error.message));
            QCOMPARE(pipeline.encoder(), vaEncoder);
            QCOMPARE(pipeline.converter(), QStringLiteral("videoconvert"));
            PUTGD_TRY_VERIFY(pipeline.video_.passed > 5);
            bool stopped = false;
            pipeline.stop([&](Error e, qint64) { stopped = !e; });
            PUTGD_TRY_VERIFY(stopped);
            QVERIFY(framesIn(opts.output) > 0);
        }
    }
    // #3519: when the first frame arrives well after PLAYING (as on a slow PipeWire
    // negotiation), frame 0 stays at t=0 (so early audio is never trimmed) while the
    // initial GAP backfill burst between 0 and the first live change is skipped.
    void lateFirstFrameDoesNotBackfillDuplicates() {
        ImageCopySource source;
        source.d_->gateOpen = false;
        RecordingPipeline pipeline;
        const auto error = pipeline.start(options(source, {encoder_}));
        QVERIFY2(!error, qPrintable(error.message));
        QVERIFY2(pipeline.runningTime() >= 500'000'000, "pipeline did not wait past 500 ms before first frame");
        source.d_->gateOpen = true;
        PUTGD_TRY_VERIFY(pipeline.video_.passed > 10);
        QCOMPARE(pipeline.video_.firstPassed.load(), 0);
        QVERIFY2(pipeline.repeatSkip_.skipped.load() >= 10,
                 qPrintable(QStringLiteral("expected initial GAP backfill to be skipped, got %1").arg(pipeline.repeatSkip_.skipped.load())));
        QVERIFY(!pipeline.repeatSkip_.startupGap.load());
        bool stopped = false;
        pipeline.stop([&](Error e, qint64) { stopped = !e; });
        PUTGD_TRY_VERIFY(stopped);
        QCOMPARE(framesIn(clip()), pipeline.video_.passed.load());
    }
    // Shallow-copy stampFrame (pipewiresrc always-copy=true): re-sending the exact
    // same refcounted GstBuffer on a still screen and distinct buffers on a moving
    // screen must stamp distinct monotonic PTS/DTS without mutating earlier queued
    // buffers or the source's cached buffer, and must produce bit-exact pixels.
    // Image-copy mode (shallowCopy=false) must keep deep-copying its wl_shm slots.
    void shallowCopyStampsRepeatedAndDistinctBuffersWithoutCorruptingQueuedFrames() {
        constexpr int width = 64, height = 48;
        struct Pattern { guint8 r, g, b, tag; };
        const auto makePatternBuffer = [&](const Pattern& p) -> GstBuffer* {
            GstBuffer* buf = gst_buffer_new_allocate(nullptr, size_t(width) * size_t(height) * 4, nullptr);
            GstMapInfo map{};
            if (buf && gst_buffer_map(buf, &map, GST_MAP_WRITE)) {
                for (int y = 0; y < height; ++y) {
                    auto* row = map.data + size_t(y) * size_t(width) * 4;
                    for (int x = 0; x < width; ++x) {
                        row[x * 4 + 0] = guint8((p.b + x * 3) & 0xff);
                        row[x * 4 + 1] = guint8((p.g + y * 5) & 0xff);
                        row[x * 4 + 2] = guint8((p.r + p.tag) & 0xff);
                        row[x * 4 + 3] = 255;
                    }
                }
                gst_buffer_unmap(buf, &map);
            }
            return buf;
        };

        GError* err = nullptr;
        const QString desc = QStringLiteral(
            "appsrc name=src is-live=true format=time do-timestamp=false "
            "caps=\"video/x-raw,format=BGRx,width=%1,height=%2,framerate=0/1\" "
            "! queue name=cq max-size-buffers=32 max-size-bytes=0 max-size-time=0 "
            "! videoconvert ! video/x-raw,format=RGB "
            "! appsink name=sink sync=false max-buffers=32 drop=false").arg(width).arg(height);
        GstElement* pipe = gst_parse_launch(desc.toUtf8().constData(), &err);
        QVERIFY2(pipe && !err, err ? err->message : "gst_parse_launch failed");
        if (err) g_error_free(err);

        RecordingPipeline::FrameClock clock{};
        clock.locked = true;
        clock.lock = frameLock(30);
        clock.ownFrames = false;
        clock.shallowCopy = true;

        struct Recorded {
            GstBuffer* ref = nullptr;
            GstMemory* mem0 = nullptr;
            GstClockTime initialPts = GST_CLOCK_TIME_NONE;
            GstClockTime initialDts = GST_CLOCK_TIME_NONE;
        };
        struct Capture {
            std::mutex mutex;
            std::condition_variable cv;
            std::vector<Recorded> frames;
        } capture;

        GstElement* src = gst_bin_get_by_name(GST_BIN(pipe), "src");
        GstElement* cq = gst_bin_get_by_name(GST_BIN(pipe), "cq");
        GstElement* sink = gst_bin_get_by_name(GST_BIN(pipe), "sink");
        GstPad* srcPad = gst_element_get_static_pad(src, "src");
        GstPad* cqSinkPad = gst_element_get_static_pad(cq, "sink");
        GstBuffer* stillBuf = nullptr;
        GstBuffer* simulatedLast = nullptr;

        const auto cleanup = qScopeGuard([&] {
            if (pipe) gst_element_set_state(pipe, GST_STATE_NULL);
            gst_buffer_replace(&clock.lastKept, nullptr);
            if (stillBuf) { gst_buffer_unref(stillBuf); stillBuf = nullptr; }
            if (simulatedLast) { gst_buffer_unref(simulatedLast); simulatedLast = nullptr; }
            for (auto& rec : capture.frames) {
                if (rec.ref) gst_buffer_unref(rec.ref);
            }
            capture.frames.clear();
            if (cqSinkPad) gst_object_unref(cqSinkPad);
            if (srcPad) gst_object_unref(srcPad);
            if (sink) gst_object_unref(sink);
            if (cq) gst_object_unref(cq);
            if (src) gst_object_unref(src);
            if (pipe) gst_object_unref(pipe);
        });

        GstClock* sysClock = gst_system_clock_obtain();
        gst_pipeline_use_clock(GST_PIPELINE(pipe), sysClock);
        gst_object_unref(sysClock);

        gst_pad_add_probe(srcPad, GST_PAD_PROBE_TYPE_BUFFER, &RecordingPipeline::stampFrame, &clock, nullptr);
        gst_pad_add_probe(cqSinkPad, GST_PAD_PROBE_TYPE_BUFFER, [](GstPad*, GstPadProbeInfo* info, gpointer user) {
            auto* cap = static_cast<Capture*>(user);
            if (GstBuffer* buf = GST_PAD_PROBE_INFO_BUFFER(info)) {
                Recorded rec;
                rec.ref = gst_buffer_ref(buf);
                rec.mem0 = gst_buffer_n_memory(buf) > 0 ? gst_buffer_peek_memory(buf, 0) : nullptr;
                rec.initialPts = GST_BUFFER_PTS(buf);
                rec.initialDts = GST_BUFFER_DTS(buf);
                {
                    std::lock_guard lock(cap->mutex);
                    cap->frames.push_back(rec);
                }
                cap->cv.notify_all();
            }
            return GST_PAD_PROBE_OK;
        }, &capture, nullptr);

        QVERIFY(gst_element_set_state(pipe, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE);
        g_usleep(15000);

        const auto waitForCount = [&](size_t target) -> bool {
            std::unique_lock lock(capture.mutex);
            return capture.cv.wait_for(lock, std::chrono::seconds(5), [&] { return capture.frames.size() >= target; });
        };

        std::vector<Pattern> expectedPatterns;
        // Phase 1: still screen — push the exact same refcounted GstBuffer 4 times
        // (refcount >= 2 every time, simulating pipewiresrc resend-last=true).
        const Pattern stillPattern{40, 180, 90, 1};
        stillBuf = makePatternBuffer(stillPattern);
        QVERIFY(stillBuf != nullptr);
        const GstClockTime origStillPts = 777 * GST_MSECOND;
        GST_BUFFER_PTS(stillBuf) = origStillPts;
        GST_BUFFER_DTS(stillBuf) = GST_CLOCK_TIME_NONE;
        GstMemory* const stillMem0 = gst_buffer_peek_memory(stillBuf, 0);
        QVERIFY(stillMem0 != nullptr);

        for (int i = 0; i < 4; ++i) {
            if (i > 0) g_usleep(45000);
            QCOMPARE(gst_app_src_push_buffer(GST_APP_SRC(src), gst_buffer_ref(stillBuf)), GST_FLOW_OK);
            expectedPatterns.push_back(stillPattern);
            QVERIFY(waitForCount(expectedPatterns.size()));
        }

        // Source's cached buffer must be untouched; all 4 stamped buffers must be distinct
        // headers sharing stillMem0 with untouched strictly monotonic PTS/DTS.
        QCOMPARE(GST_BUFFER_PTS(stillBuf), origStillPts);
        QVERIFY(!GST_BUFFER_DTS_IS_VALID(stillBuf));
        {
            std::lock_guard lock(capture.mutex);
            QCOMPARE(capture.frames.size(), size_t(4));
            for (size_t i = 0; i < 4; ++i) {
                QVERIFY(capture.frames[i].ref != stillBuf);
                QCOMPARE(capture.frames[i].mem0, stillMem0);
                QCOMPARE(GST_BUFFER_PTS(capture.frames[i].ref), capture.frames[i].initialPts);
                QCOMPARE(GST_BUFFER_DTS(capture.frames[i].ref), capture.frames[i].initialDts);
                QCOMPARE(capture.frames[i].initialDts, capture.frames[i].initialPts);
                for (size_t j = 0; j < i; ++j) QVERIFY(capture.frames[i].ref != capture.frames[j].ref);
                if (i > 0) QVERIFY(capture.frames[i].initialPts > capture.frames[i - 1].initialPts);
            }
        }

        // Phase 2: moving screen — 6 distinct refcounted buffers with simulatedLast
        // replaced on each new frame while earlier frames remain queued in appsink.
        simulatedLast = stillBuf;
        stillBuf = nullptr;
        std::vector<GstMemory*> movingMems;
        for (int k = 0; k < 6; ++k) {
            g_usleep(45000);
            const Pattern pat{guint8(20 + k * 35), guint8(220 - k * 30), guint8(50 + k * 25), guint8(k + 2)};
            GstBuffer* frameBuf = makePatternBuffer(pat);
            QVERIFY(frameBuf != nullptr);
            GstMemory* const frameMem0 = gst_buffer_peek_memory(frameBuf, 0);
            movingMems.push_back(frameMem0);
            gst_buffer_replace(&simulatedLast, frameBuf);
            QCOMPARE(gst_app_src_push_buffer(GST_APP_SRC(src), frameBuf), GST_FLOW_OK);
            expectedPatterns.push_back(pat);
            QVERIFY(waitForCount(expectedPatterns.size()));
        }

        // Phase 3: trailing keepalive resend of the final moving frame.
        g_usleep(45000);
        QCOMPARE(gst_app_src_push_buffer(GST_APP_SRC(src), gst_buffer_ref(simulatedLast)), GST_FLOW_OK);
        expectedPatterns.push_back(expectedPatterns.back());
        QVERIFY(waitForCount(expectedPatterns.size()));
        gst_buffer_replace(&simulatedLast, nullptr);

        QCOMPARE(gst_app_src_end_of_stream(GST_APP_SRC(src)), GST_FLOW_OK);

        // Re-check all 11 emitted buffers after the full stream: zero PTS/DTS corruption
        // and shallow-copy memory sharing on every moving frame + trailing repeat.
        {
            std::lock_guard lock(capture.mutex);
            QCOMPARE(capture.frames.size(), expectedPatterns.size());
            for (size_t i = 0; i < capture.frames.size(); ++i) {
                QCOMPARE(GST_BUFFER_PTS(capture.frames[i].ref), capture.frames[i].initialPts);
                QCOMPARE(GST_BUFFER_DTS(capture.frames[i].ref), capture.frames[i].initialDts);
                QCOMPARE(capture.frames[i].initialDts, capture.frames[i].initialPts);
                if (i > 0) QVERIFY(capture.frames[i].initialPts > capture.frames[i - 1].initialPts);
                if (i >= 4 && i < 10) QCOMPARE(capture.frames[i].mem0, movingMems[i - 4]);
                if (i == 10) QCOMPARE(capture.frames[i].mem0, movingMems.back());
            }
        }

        // Pull every frame from appsink and verify bit-exact RGB pixels and exact PTS.
        for (size_t i = 0; i < expectedPatterns.size(); ++i) {
            GstSample* sample = gst_app_sink_try_pull_sample(GST_APP_SINK(sink), 5 * GST_SECOND);
            QVERIFY2(sample != nullptr, qPrintable(QStringLiteral("missing appsink frame %1").arg(i)));
            const auto unrefSample = qScopeGuard([sample] { gst_sample_unref(sample); });
            GstBuffer* outBuf = gst_sample_get_buffer(sample);
            QVERIFY(outBuf != nullptr);
            {
                std::lock_guard lock(capture.mutex);
                QCOMPARE(GST_BUFFER_PTS(outBuf), capture.frames[i].initialPts);
            }
            GstMapInfo map{};
            QVERIFY(gst_buffer_map(outBuf, &map, GST_MAP_READ));
            const auto unmap = qScopeGuard([&] { gst_buffer_unmap(outBuf, &map); });
            QCOMPARE(map.size, gsize(width) * gsize(height) * 3);
            const Pattern& pat = expectedPatterns[i];
            for (int y = 0; y < height; ++y) {
                const guint8* row = map.data + size_t(y) * size_t(width) * 3;
                for (int x = 0; x < width; ++x) {
                    const guint8 expR = guint8((pat.r + pat.tag) & 0xff);
                    const guint8 expG = guint8((pat.g + y * 5) & 0xff);
                    const guint8 expB = guint8((pat.b + x * 3) & 0xff);
                    QVERIFY2(row[x * 3 + 0] == expR && row[x * 3 + 1] == expG && row[x * 3 + 2] == expB,
                             qPrintable(QStringLiteral("frame %1 pixel (%2,%3) expected (%4,%5,%6) got (%7,%8,%9)")
                                            .arg(i).arg(x).arg(y).arg(expR).arg(expG).arg(expB)
                                            .arg(row[x * 3 + 0]).arg(row[x * 3 + 1]).arg(row[x * 3 + 2])));
                }
            }
        }
        QVERIFY(gst_app_sink_try_pull_sample(GST_APP_SINK(sink), 200 * GST_MSECOND) == nullptr);

        // Phase 4: verify shallowCopy=false (ImageCopySource wl_shm ring mode) still deep-copies,
        // and verify sub-period same-buffer resend drops cleanly when shallowCopy=true.
        for (const bool shallow : {false, true}) {
            GError* subErr = nullptr;
            GstElement* subPipe = gst_parse_launch(
                "appsrc name=src is-live=true format=time do-timestamp=false "
                "caps=\"video/x-raw,format=BGRx,width=64,height=48,framerate=0/1\" "
                "! fakesink name=sink sync=false", &subErr);
            QVERIFY2(subPipe && !subErr, subErr ? subErr->message : "sub pipeline parse failed");
            if (subErr) g_error_free(subErr);
            RecordingPipeline::FrameClock subClock{};
            subClock.locked = true;
            subClock.lock = frameLock(2); // 500 ms period so immediate duplicate is always sub-period
            subClock.shallowCopy = shallow;
            GstElement* subSrc = gst_bin_get_by_name(GST_BIN(subPipe), "src");
            GstElement* subSink = gst_bin_get_by_name(GST_BIN(subPipe), "sink");
            GstPad* subSrcPad = gst_element_get_static_pad(subSrc, "src");
            GstPad* subSinkPad = gst_element_get_static_pad(subSink, "sink");
            struct SubCap { std::mutex m; std::condition_variable cv; std::vector<GstMemory*> mems; } subCap;
            GstBuffer* inBuf = makePatternBuffer(stillPattern);
            const auto subClean = qScopeGuard([&] {
                gst_element_set_state(subPipe, GST_STATE_NULL);
                gst_buffer_replace(&subClock.lastKept, nullptr);
                if (inBuf) gst_buffer_unref(inBuf);
                gst_object_unref(subSinkPad);
                gst_object_unref(subSrcPad);
                gst_object_unref(subSink);
                gst_object_unref(subSrc);
                gst_object_unref(subPipe);
            });
            GstClock* sc = gst_system_clock_obtain();
            gst_pipeline_use_clock(GST_PIPELINE(subPipe), sc);
            gst_object_unref(sc);
            gst_pad_add_probe(subSrcPad, GST_PAD_PROBE_TYPE_BUFFER, &RecordingPipeline::stampFrame, &subClock, nullptr);
            gst_pad_add_probe(subSinkPad, GST_PAD_PROBE_TYPE_BUFFER, [](GstPad*, GstPadProbeInfo* info, gpointer user) {
                auto* cap = static_cast<SubCap*>(user);
                if (GstBuffer* b = GST_PAD_PROBE_INFO_BUFFER(info)) {
                    std::lock_guard l(cap->m);
                    cap->mems.push_back(gst_buffer_n_memory(b) > 0 ? gst_buffer_peek_memory(b, 0) : nullptr);
                    cap->cv.notify_all();
                }
                return GST_PAD_PROBE_OK;
            }, &subCap, nullptr);
            GstMemory* const inMem0 = gst_buffer_peek_memory(inBuf, 0);
            QVERIFY(gst_element_set_state(subPipe, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE);
            g_usleep(15000);
            QCOMPARE(gst_app_src_push_buffer(GST_APP_SRC(subSrc), gst_buffer_ref(inBuf)), GST_FLOW_OK);
            {
                std::unique_lock l(subCap.m);
                QVERIFY(subCap.cv.wait_for(l, std::chrono::seconds(5), [&] { return subCap.mems.size() >= 1; }));
            }
            // Immediate sub-period duplicate must be dropped cleanly.
            QCOMPARE(gst_app_src_push_buffer(GST_APP_SRC(subSrc), gst_buffer_ref(inBuf)), GST_FLOW_OK);
            QCOMPARE(gst_app_src_end_of_stream(GST_APP_SRC(subSrc)), GST_FLOW_OK);
            GstBus* bus = gst_element_get_bus(subPipe);
            GstMessage* end = gst_bus_timed_pop_filtered(bus, 5 * GST_SECOND, GstMessageType(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
            QVERIFY(end && GST_MESSAGE_TYPE(end) == GST_MESSAGE_EOS);
            if (end) gst_message_unref(end);
            gst_object_unref(bus);
            gst_element_set_state(subPipe, GST_STATE_NULL);
            QCOMPARE(subCap.mems.size(), size_t(1));
            QCOMPARE(subClock.sameContents, gint64(1));
            if (shallow) QCOMPARE(subCap.mems[0], inMem0);
            else QVERIFY(subCap.mems[0] != inMem0);
        }
    }
    // End-to-end check with a real H.264 encoder + videorate + matroskamux: still-screen
    // repeated refcounted GstBuffers followed by moving-screen distinct buffers decode
    // cleanly with strictly monotonic PTS and accurate still/moving frame content.
    void shallowCopyEncodesStillAndMovingScreenThroughRealEncoder() {
        constexpr int width = 320, height = 240, fps = 30;
        const QString outPath = clip();
        const QString fmt = encoder_.startsWith("va") ? QStringLiteral("NV12") : QStringLiteral("I420");
        QString encDesc = encoder_;
        if (encoder_ == "x264enc") encDesc = QStringLiteral("x264enc speed-preset=ultrafast bitrate=1500 key-int-max=30 bframes=0");
        else if (encoder_ == "openh264enc") encDesc = QStringLiteral("openh264enc bitrate=1500000 gop-size=30");
        else if (encoder_.startsWith("va")) encDesc = QStringLiteral("%1 bitrate=1500 key-int-max=30 b-frames=0").arg(encoder_);

        const QString desc = QStringLiteral(
            "appsrc name=src is-live=true format=time do-timestamp=false "
            "caps=\"video/x-raw,format=BGRx,width=%1,height=%2,framerate=0/1\" "
            "! queue name=cq max-size-buffers=16 max-size-bytes=0 max-size-time=0 "
            "! videoconvert ! videorate ! video/x-raw,format=%3,framerate=%4/1 "
            "! queue name=eq max-size-buffers=16 max-size-bytes=0 max-size-time=0 "
            "! %5 ! h264parse ! matroskamux ! filesink location=\"%6\"")
            .arg(width).arg(height).arg(fmt).arg(fps).arg(encDesc, outPath);

        GError* err = nullptr;
        GstElement* pipe = gst_parse_launch(desc.toUtf8().constData(), &err);
        QVERIFY2(pipe && !err, err ? err->message : "encoder pipeline parse failed");
        if (err) g_error_free(err);

        RecordingPipeline::FrameClock clock{};
        clock.locked = true;
        clock.lock = frameLock(fps);
        clock.shallowCopy = true;

        struct Counter { std::mutex m; std::condition_variable cv; size_t count = 0; } counter;
        GstElement* src = gst_bin_get_by_name(GST_BIN(pipe), "src");
        GstElement* cq = gst_bin_get_by_name(GST_BIN(pipe), "cq");
        GstPad* srcPad = gst_element_get_static_pad(src, "src");
        GstPad* cqSinkPad = gst_element_get_static_pad(cq, "sink");
        GstBuffer* stillBuf = nullptr;
        GstBuffer* lastBuf = nullptr;

        const auto cleanup = qScopeGuard([&] {
            if (pipe) gst_element_set_state(pipe, GST_STATE_NULL);
            gst_buffer_replace(&clock.lastKept, nullptr);
            if (stillBuf) gst_buffer_unref(stillBuf);
            if (lastBuf) gst_buffer_unref(lastBuf);
            if (cqSinkPad) gst_object_unref(cqSinkPad);
            if (srcPad) gst_object_unref(srcPad);
            if (cq) gst_object_unref(cq);
            if (src) gst_object_unref(src);
            if (pipe) gst_object_unref(pipe);
        });

        GstClock* sysClock = gst_system_clock_obtain();
        gst_pipeline_use_clock(GST_PIPELINE(pipe), sysClock);
        gst_object_unref(sysClock);

        gst_pad_add_probe(srcPad, GST_PAD_PROBE_TYPE_BUFFER, &RecordingPipeline::stampFrame, &clock, nullptr);
        gst_pad_add_probe(cqSinkPad, GST_PAD_PROBE_TYPE_BUFFER, [](GstPad*, GstPadProbeInfo*, gpointer user) {
            auto* c = static_cast<Counter*>(user);
            {
                std::lock_guard l(c->m);
                ++c->count;
            }
            c->cv.notify_all();
            return GST_PAD_PROBE_OK;
        }, &counter, nullptr);

        QVERIFY(gst_element_set_state(pipe, GST_STATE_PLAYING) != GST_STATE_CHANGE_FAILURE);
        g_usleep(15000);

        const auto waitEmit = [&](size_t target) -> bool {
            std::unique_lock l(counter.m);
            return counter.cv.wait_for(l, std::chrono::seconds(5), [&] { return counter.count >= target; });
        };

        // Phase A: still screen — left half green (0,255,0), right half red (255,0,0),
        // pushed 5 times using the exact same refcounted GstBuffer.
        stillBuf = gst_buffer_new_allocate(nullptr, size_t(width) * size_t(height) * 4, nullptr);
        QVERIFY(stillBuf != nullptr);
        {
            GstMapInfo map{};
            QVERIFY(gst_buffer_map(stillBuf, &map, GST_MAP_WRITE));
            for (int y = 0; y < height; ++y) {
                auto* row = map.data + size_t(y) * size_t(width) * 4;
                for (int x = 0; x < width; ++x) {
                    const bool left = x < width / 2;
                    row[x * 4 + 0] = 0;
                    row[x * 4 + 1] = left ? 255 : 0;
                    row[x * 4 + 2] = left ? 0 : 255;
                    row[x * 4 + 3] = 255;
                }
            }
            gst_buffer_unmap(stillBuf, &map);
        }

        size_t sent = 0;
        for (int i = 0; i < 5; ++i) {
            if (i > 0) g_usleep(45000);
            QCOMPARE(gst_app_src_push_buffer(GST_APP_SRC(src), gst_buffer_ref(stillBuf)), GST_FLOW_OK);
            QVERIFY(waitEmit(++sent));
        }

        // Phase B: moving screen — blue background (0,0,200) with a white bar moving right.
        lastBuf = stillBuf;
        stillBuf = nullptr;
        for (int k = 0; k < 8; ++k) {
            g_usleep(45000);
            GstBuffer* buf = gst_buffer_new_allocate(nullptr, size_t(width) * size_t(height) * 4, nullptr);
            QVERIFY(buf != nullptr);
            GstMapInfo map{};
            QVERIFY(gst_buffer_map(buf, &map, GST_MAP_WRITE));
            const int barX = k * 32;
            for (int y = 0; y < height; ++y) {
                auto* row = map.data + size_t(y) * size_t(width) * 4;
                for (int x = 0; x < width; ++x) {
                    const bool inBar = x >= barX && x < barX + 40;
                    row[x * 4 + 0] = inBar ? 255 : 200;
                    row[x * 4 + 1] = inBar ? 255 : 0;
                    row[x * 4 + 2] = inBar ? 255 : 0;
                    row[x * 4 + 3] = 255;
                }
            }
            gst_buffer_unmap(buf, &map);
            gst_buffer_replace(&lastBuf, buf);
            QCOMPARE(gst_app_src_push_buffer(GST_APP_SRC(src), buf), GST_FLOW_OK);
            QVERIFY(waitEmit(++sent));
        }
        // Trailing keepalive resend of the final moving frame so videorate always emits it before EOS.
        g_usleep(45000);
        QCOMPARE(gst_app_src_push_buffer(GST_APP_SRC(src), gst_buffer_ref(lastBuf)), GST_FLOW_OK);
        QVERIFY(waitEmit(++sent));
        gst_buffer_replace(&lastBuf, nullptr);

        QCOMPARE(gst_app_src_end_of_stream(GST_APP_SRC(src)), GST_FLOW_OK);
        GstBus* bus = gst_element_get_bus(pipe);
        GstMessage* end = gst_bus_timed_pop_filtered(bus, 10 * GST_SECOND, GstMessageType(GST_MESSAGE_EOS | GST_MESSAGE_ERROR));
        QVERIFY2(end && GST_MESSAGE_TYPE(end) == GST_MESSAGE_EOS, "encoder pipeline did not reach EOS cleanly");
        if (end) gst_message_unref(end);
        gst_object_unref(bus);
        gst_element_set_state(pipe, GST_STATE_NULL);

        // Decode every frame from the Matroska file and verify monotonic PTS + still & moving content.
        AVFormatContext* format = nullptr;
        QVERIFY(avformat_open_input(&format, outPath.toUtf8().constData(), nullptr, nullptr) >= 0);
        const auto closeFmt = qScopeGuard([&] { avformat_close_input(&format); });
        QVERIFY(avformat_find_stream_info(format, nullptr) >= 0);
        int streamIndex = -1;
        for (unsigned i = 0; i < format->nb_streams; ++i)
            if (format->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) { streamIndex = int(i); break; }
        QVERIFY(streamIndex >= 0);
        const AVCodecParameters* par = format->streams[streamIndex]->codecpar;
        const AVCodec* codec = avcodec_find_decoder(par->codec_id);
        QVERIFY(codec != nullptr);
        AVCodecContext* dec = avcodec_alloc_context3(codec);
        QVERIFY(dec != nullptr);
        const auto closeDec = qScopeGuard([&] { avcodec_free_context(&dec); });
        QVERIFY(avcodec_parameters_to_context(dec, par) >= 0 && avcodec_open2(dec, codec, nullptr) >= 0);
        AVPacket* pkt = av_packet_alloc();
        AVFrame* frame = av_frame_alloc();
        const auto freeMedia = qScopeGuard([&] { av_packet_free(&pkt); av_frame_free(&frame); });

        int decodedCount = 0;
        int64_t prevPts = AV_NOPTS_VALUE;
        QImage firstImage, lastImage;
        const auto frameToImage = [](const AVFrame* f) -> QImage {
            int swsCs = SWS_CS_DEFAULT;
            if (f->colorspace == AVCOL_SPC_BT709) swsCs = SWS_CS_ITU709;
            else if (f->colorspace == AVCOL_SPC_SMPTE170M || f->colorspace == AVCOL_SPC_BT470BG) swsCs = SWS_CS_ITU601;
            const int srcRange = (f->color_range == AVCOL_RANGE_JPEG) ? 1 : 0;
            SwsContext* sws = sws_getContext(f->width, f->height, AVPixelFormat(f->format),
                                             f->width, f->height, AV_PIX_FMT_BGRA, SWS_BILINEAR, nullptr, nullptr, nullptr);
            if (!sws) return {};
            const auto freeSws = qScopeGuard([&] { sws_freeContext(sws); });
            const int* table = sws_getCoefficients(swsCs);
            sws_setColorspaceDetails(sws, table, srcRange, table, 1, 0, 1 << 16, 1 << 16);
            AVFrame* rgb = av_frame_alloc();
            const auto freeRgb = qScopeGuard([&] { av_frame_free(&rgb); });
            rgb->format = AV_PIX_FMT_BGRA;
            rgb->width = f->width;
            rgb->height = f->height;
            if (av_frame_get_buffer(rgb, 64) < 0) return {};
            sws_scale(sws, f->data, f->linesize, 0, f->height, rgb->data, rgb->linesize);
            QImage img(f->width, f->height, QImage::Format_RGB32);
            for (int y = 0; y < f->height; ++y)
                std::memcpy(img.scanLine(y), rgb->data[0] + qint64(y) * rgb->linesize[0], size_t(f->width) * 4);
            return img;
        };
        const auto consumeFrames = [&] {
            while (avcodec_receive_frame(dec, frame) == 0) {
                const int64_t pts = frame->best_effort_timestamp;
                if (prevPts != AV_NOPTS_VALUE) QVERIFY2(pts > prevPts, qPrintable(QStringLiteral("non-monotonic PTS: %1 <= %2").arg(qint64(pts)).arg(qint64(prevPts))));
                prevPts = pts;
                QImage img = frameToImage(frame);
                QVERIFY(!img.isNull());
                if (decodedCount == 0) firstImage = img;
                lastImage = img;
                ++decodedCount;
            }
        };
        while (av_read_frame(format, pkt) >= 0) {
            if (pkt->stream_index == streamIndex && avcodec_send_packet(dec, pkt) >= 0) consumeFrames();
            av_packet_unref(pkt);
            if (QTest::currentTestFailed()) return;
        }
        avcodec_send_packet(dec, nullptr);
        consumeFrames();
        if (QTest::currentTestFailed()) return;

        QVERIFY2(decodedCount >= 6, qPrintable(QStringLiteral("expected >= 6 decoded frames, got %1").arg(decodedCount)));
        QVERIFY(!firstImage.isNull() && !lastImage.isNull());
        // First decoded frame: still screen (green left, red right).
        const QColor stillLeft = firstImage.pixelColor(80, 120);
        const QColor stillRight = firstImage.pixelColor(240, 120);
        QVERIFY2(stillLeft.green() > 200 && stillLeft.red() < 40 && stillLeft.blue() < 40,
                 qPrintable(QStringLiteral("still left expected green, got (%1,%2,%3)").arg(stillLeft.red()).arg(stillLeft.green()).arg(stillLeft.blue())));
        QVERIFY2(stillRight.red() > 200 && stillRight.green() < 40 && stillRight.blue() < 40,
                 qPrintable(QStringLiteral("still right expected red, got (%1,%2,%3)").arg(stillRight.red()).arg(stillRight.green()).arg(stillRight.blue())));
        // Last decoded frame: moving screen (blue background at x=16, white bar at x=7*32+20=244).
        const QColor movingBg = lastImage.pixelColor(16, 120);
        const QColor movingBar = lastImage.pixelColor(7 * 32 + 20, 120);
        QVERIFY2(movingBg.blue() > 150 && movingBg.red() < 40 && movingBg.green() < 40,
                 qPrintable(QStringLiteral("moving bg expected blue, got (%1,%2,%3)").arg(movingBg.red()).arg(movingBg.green()).arg(movingBg.blue())));
        QVERIFY2(movingBar.red() > 200 && movingBar.green() > 200 && movingBar.blue() > 200,
                 qPrintable(QStringLiteral("moving bar expected white, got (%1,%2,%3)").arg(movingBar.red()).arg(movingBar.green()).arg(movingBar.blue())));
    }
    // #4381: a second click arriving while earlier frames are still in flight must not
    // make ClickOverlay::active() return false for the first click's active ring.
    void doubleClickKeepsFirstRingActiveOnBufferedFrames() {
        ClickOverlay clicks;
        constexpr std::int64_t firstAt = 1'000'000'000;
        constexpr std::int64_t bufferedFrame = 1'100'000'000;
        constexpr std::int64_t secondAt = 1'200'000'000;
        clicks.add(QPointF(80, 60), ClickOverlay::Left, firstAt);
        clicks.add(QPointF(80, 60), ClickOverlay::Left, secondAt);

        QVERIFY(!clicks.active(firstAt - 1));
        QVERIFY(clicks.active(firstAt));
        QVERIFY(clicks.active(bufferedFrame));
        QVERIFY(clicks.active(secondAt));
        QVERIFY(clicks.active(secondAt + ClickOverlay::lifeNs - 1));
        QVERIFY(!clicks.active(secondAt + ClickOverlay::lifeNs));

        // Verify the first click's ring draws on the buffered frame before the second click.
        std::vector<std::uint8_t> luma(160 * 120, 16), u(80 * 60, 128), v(80 * 60, 128);
        clicks.draw({luma.data(), 160, 160, 120, 1, 1, 1},
                    {u.data(), 80, 80, 60, 1, 2, 2},
                    {v.data(), 80, 80, 60, 1, 2, 2},
                    bufferedFrame);
        QCOMPARE(clicks.drawn(), 1);
        QVERIFY(std::any_of(luma.cbegin(), luma.cend(), [](std::uint8_t p) { return p != 16; }));

        // An out-of-order delayed click (via ageNs) must not hide a later click's active ring.
        clicks.add(QPointF(40, 40), ClickOverlay::Right, firstAt + 50'000'000);
        QVERIFY(clicks.active(secondAt + 350'000'000));

        clicks.clear();
        QVERIFY(!clicks.active(bufferedFrame));
    }
};
}
QTEST_GUILESS_MAIN(putgd::record::RecordingImageCopyStart)
#include "test_recording_image_copy_start.moc"
