#include "record/ClipExporter.h"
#include "record/ImageCopySource.h"
#include "record/PipeWireSource.h"
#include "record/RecordingPipeline.h"
#include "fixtures/Waits.h"
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QTest>
#include <atomic>
#include <thread>
#include <gst/app/gstappsrc.h>
#include <gst/base/gstbasesrc.h>
#include <gst/video/video.h>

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
    void run() {
        for (guint8 shade = 0; !stopping; shade += 7) {
            GstBuffer* buffer = gst_buffer_new_allocate(nullptr, 320 * 240 * 4, nullptr);
            gst_buffer_memset(buffer, 0, shade, 320 * 240 * 4);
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
    void theNextEncoderStartsWithItsOwnPictures() {
        if (failing_.isEmpty()) QSKIP("software encoder required for synthetic failing encoder chain");
        ImageCopySource source;
        RecordingPipeline pipeline;
        const auto error = pipeline.start(options(source, {failing_, encoder_}));
        QVERIFY2(!error, qPrintable(error.message));
        QCOMPARE(pipeline.encoder_, encoder_); QCOMPARE(source.d_->attached, 2);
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
        QTest::newRow("a region at 125 %, without the odd last column") << QSize(780, 420) << QRect() << QSize(975, 525) << QSize(974, 524);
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
};
}
QTEST_GUILESS_MAIN(putgd::record::RecordingImageCopyStart)
#include "test_recording_image_copy_start.moc"
