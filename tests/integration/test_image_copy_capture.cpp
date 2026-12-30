// What put.gd does when the picture it copies changes its size while it is copied. The compositor here is a small one of
// its own, in a thread: Hyprland grows a window with an animation when its neighbour goes away, and with every step it
// announces a new size and ends the copy that waits (ScreenshareSession.cpp of 0.57.2). A real one can't be timed like that.
#include "platform/wayland/DataControlClipboard.h"
#include "platform/wayland/ImageCopyCapture.h"
#include "platform/wayland/WaylandOutputs.h"
#include "fixtures/Waits.h"
#include <QElapsedTimer>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include <atomic>
#include <memory>
#include <optional>
#include <thread>
#include <wayland-server.h>
#include "ext-data-control-v1-server-protocol.h"
#include "ext-image-capture-source-v1-server-protocol.h"
#include "ext-image-copy-capture-v1-server-protocol.h"
#include "xdg-output-unstable-v1-server-protocol.h"

using namespace putgd;
namespace {
constexpr int stepMs = 16;
constexpr QSize firstSize(320, 200);
constexpr uint32_t shade = 0xff336699;
QSize sizeAfter(int steps) { return firstSize + QSize(4 * steps, 2 * steps); }

void destroyed(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }

// Runs in its own thread; everything but the atomics belongs to it.
class GrowingWindow {
public:
    explicit GrowingWindow(int steps) : steps_(steps) {
        display_ = wl_display_create();
        wl_display_init_shm(display_);
        ready_ = wl_display_add_socket(display_, "growing") == 0;
        wl_global_create(display_, &wl_output_interface, 4, this, [](wl_client* client, void*, uint32_t version, uint32_t id) {
            static const struct wl_output_interface calls = {destroyed};
            auto* output = wl_resource_create(client, &wl_output_interface, int(version), id);
            wl_resource_set_implementation(output, &calls, nullptr, nullptr);
            wl_output_send_name(output, "TEST-1");
            wl_output_send_done(output);
        });
        wl_global_create(display_, &ext_output_image_capture_source_manager_v1_interface, 1, this, [](wl_client* client, void*, uint32_t, uint32_t id) {
            static const struct ext_output_image_capture_source_manager_v1_interface calls = {
                [](wl_client* client, wl_resource*, uint32_t id, wl_resource*) {
                    static const struct ext_image_capture_source_v1_interface calls = {destroyed};
                    wl_resource_set_implementation(wl_resource_create(client, &ext_image_capture_source_v1_interface, 1, id), &calls, nullptr, nullptr);
                }, destroyed};
            wl_resource_set_implementation(wl_resource_create(client, &ext_output_image_capture_source_manager_v1_interface, 1, id), &calls, nullptr, nullptr);
        });
        wl_global_create(display_, &ext_image_copy_capture_manager_v1_interface, 1, this, [](wl_client* client, void* self, uint32_t, uint32_t id) {
            static const struct ext_image_copy_capture_manager_v1_interface calls = {openSession, [](wl_client*, wl_resource*, uint32_t, wl_resource*, wl_resource*) {}, destroyed};
            wl_resource_set_implementation(wl_resource_create(client, &ext_image_copy_capture_manager_v1_interface, 1, id), &calls, self, nullptr);
        });
        timer_ = wl_event_loop_add_timer(wl_display_get_event_loop(display_), [](void* self) { static_cast<GrowingWindow*>(self)->step(); return 0; }, this);
        thread_ = std::thread([this] {
            while (!stop_) {
                wl_event_loop_dispatch(wl_display_get_event_loop(display_), 10);
                wl_display_flush_clients(display_);
            }
        });
    }
    ~GrowingWindow() {
        stop_ = true;
        thread_.join();
        wl_event_source_remove(timer_);
        wl_display_destroy_clients(display_);
        wl_display_destroy(display_);
    }
    bool ready() const { return ready_; }
    int ended() const { return ended_; }

private:
    static GrowingWindow* of(wl_resource* resource) { return static_cast<GrowingWindow*>(wl_resource_get_user_data(resource)); }
    static void openSession(wl_client* client, wl_resource* manager, uint32_t id, wl_resource*, uint32_t) {
        static const struct ext_image_copy_capture_session_v1_interface calls = {openFrame, destroyed};
        auto* self = of(manager);
        self->session_ = wl_resource_create(client, &ext_image_copy_capture_session_v1_interface, 1, id);
        wl_resource_set_implementation(self->session_, &calls, self, [](wl_resource* resource) { of(resource)->session_ = nullptr; });
        self->announce();
        if (self->steps_) wl_event_source_timer_update(self->timer_, stepMs);
    }
    static void openFrame(wl_client* client, wl_resource* session, uint32_t id) {
        static const struct ext_image_copy_capture_frame_v1_interface calls = {
            destroyed,
            [](wl_client*, wl_resource* frame, wl_resource* buffer) { of(frame)->buffer_ = buffer; },
            [](wl_client*, wl_resource*, int32_t, int32_t, int32_t, int32_t) {},
            [](wl_client*, wl_resource* frame) { of(frame)->copy(); }};
        auto* self = of(session);
        self->waits_ = false;
        self->frame_ = wl_resource_create(client, &ext_image_copy_capture_frame_v1_interface, 1, id);
        wl_resource_set_implementation(self->frame_, &calls, self, [](wl_resource* resource) { auto* self = of(resource); if (self->frame_ == resource) self->frame_ = nullptr; });
    }
    void announce() {
        const auto size = sizeAfter(step_);
        ext_image_copy_capture_session_v1_send_buffer_size(session_, uint32_t(size.width()), uint32_t(size.height()));
        ext_image_copy_capture_session_v1_send_shm_format(session_, WL_SHM_FORMAT_XRGB8888);
        ext_image_copy_capture_session_v1_send_done(session_);
    }
    // The next picture would be drawn with the next step, and that step has another size.
    void step() {
        if (!session_) return;
        ++step_;
        announce();
        if (frame_ && waits_) fail();
        if (steps_ < 0 || step_ < steps_) wl_event_source_timer_update(timer_, stepMs);
    }
    void copy() {
        if (steps_ < 0 || step_ < steps_) { waits_ = true; return; }
        auto* shm = wl_shm_buffer_get(buffer_);
        const auto size = sizeAfter(step_);
        if (!shm || wl_shm_buffer_get_width(shm) != size.width() || wl_shm_buffer_get_height(shm) != size.height()) { fail(); return; }
        wl_shm_buffer_begin_access(shm);
        auto* pixels = static_cast<uint32_t*>(wl_shm_buffer_get_data(shm));
        std::fill_n(pixels, size.width() * size.height(), shade);
        wl_shm_buffer_end_access(shm);
        ext_image_copy_capture_frame_v1_send_ready(frame_);
    }
    void fail() {
        waits_ = false;
        ++ended_;
        ext_image_copy_capture_frame_v1_send_failed(frame_, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_BUFFER_CONSTRAINTS);
    }

    const int steps_;
    int step_ = 0;
    bool waits_ = false, ready_ = false;
    wl_display* display_ = nullptr;
    wl_event_source* timer_ = nullptr;
    wl_resource *session_ = nullptr, *frame_ = nullptr, *buffer_ = nullptr;
    std::atomic_bool stop_{false};
    std::atomic_int ended_{0};
    std::thread thread_;
};

// Minimal compositor advertising wl_output, zxdg_output_manager_v1, wl_seat,
// ext_data_control_manager_v1, and ext_image_copy_capture_manager_v1 so all
// three native Wayland clients connect, see real socket EOF on shutdown, and
// reconnect when a new server binds the same socket name.
class ReconnectCompositor {
public:
    explicit ReconnectCompositor(const char* socketName) {
        display_ = wl_display_create();
        wl_display_init_shm(display_);
        ready_ = wl_display_add_socket(display_, socketName) == 0;
        wl_global_create(display_, &wl_output_interface, 4, this, [](wl_client* client, void*, uint32_t version, uint32_t id) {
            static const struct wl_output_interface calls = {destroyed};
            auto* output = wl_resource_create(client, &wl_output_interface, int(version), id);
            wl_resource_set_implementation(output, &calls, nullptr, nullptr);
            wl_output_send_geometry(output, 0, 0, 500, 300, WL_OUTPUT_SUBPIXEL_UNKNOWN, "test", "panel", WL_OUTPUT_TRANSFORM_NORMAL);
            wl_output_send_mode(output, WL_OUTPUT_MODE_CURRENT, 1280, 720, 60000);
            wl_output_send_scale(output, 1);
            wl_output_send_name(output, "TEST-1");
            wl_output_send_done(output);
        });
        wl_global_create(display_, &zxdg_output_manager_v1_interface, 2, this, [](wl_client* client, void*, uint32_t version, uint32_t id) {
            static const struct zxdg_output_manager_v1_interface calls = {
                destroyed,
                [](wl_client* client, wl_resource*, uint32_t id, wl_resource*) {
                    static const struct zxdg_output_v1_interface outputCalls = {destroyed};
                    auto* xdg = wl_resource_create(client, &zxdg_output_v1_interface, 2, id);
                    wl_resource_set_implementation(xdg, &outputCalls, nullptr, nullptr);
                    zxdg_output_v1_send_logical_position(xdg, 0, 0);
                    zxdg_output_v1_send_logical_size(xdg, 1280, 720);
                    zxdg_output_v1_send_name(xdg, "TEST-1");
                    zxdg_output_v1_send_done(xdg);
                }};
            auto* manager = wl_resource_create(client, &zxdg_output_manager_v1_interface, int(version), id);
            wl_resource_set_implementation(manager, &calls, nullptr, nullptr);
        });
        wl_global_create(display_, &wl_seat_interface, 5, this, [](wl_client* client, void*, uint32_t version, uint32_t id) {
            static const struct wl_seat_interface calls = {
                [](wl_client*, wl_resource*, uint32_t) {},
                [](wl_client*, wl_resource*, uint32_t) {},
                [](wl_client*, wl_resource*, uint32_t) {},
                destroyed};
            auto* seat = wl_resource_create(client, &wl_seat_interface, int(version), id);
            wl_resource_set_implementation(seat, &calls, nullptr, nullptr);
        });
        wl_global_create(display_, &ext_data_control_manager_v1_interface, 1, this, [](wl_client* client, void*, uint32_t version, uint32_t id) {
            static const struct ext_data_control_manager_v1_interface calls = {
                [](wl_client*, wl_resource*, uint32_t) {},
                [](wl_client* client, wl_resource*, uint32_t id, wl_resource*) {
                    static const struct ext_data_control_device_v1_interface deviceCalls = {
                        [](wl_client*, wl_resource*, wl_resource*) {},
                        destroyed,
                        [](wl_client*, wl_resource*, wl_resource*) {}};
                    auto* device = wl_resource_create(client, &ext_data_control_device_v1_interface, 1, id);
                    wl_resource_set_implementation(device, &deviceCalls, nullptr, nullptr);
                    ext_data_control_device_v1_send_selection(device, nullptr);
                },
                destroyed};
            auto* manager = wl_resource_create(client, &ext_data_control_manager_v1_interface, int(version), id);
            wl_resource_set_implementation(manager, &calls, nullptr, nullptr);
        });
        wl_global_create(display_, &ext_output_image_capture_source_manager_v1_interface, 1, this, [](wl_client* client, void*, uint32_t, uint32_t id) {
            static const struct ext_output_image_capture_source_manager_v1_interface calls = {
                [](wl_client* client, wl_resource*, uint32_t id, wl_resource*) {
                    static const struct ext_image_capture_source_v1_interface sourceCalls = {destroyed};
                    wl_resource_set_implementation(wl_resource_create(client, &ext_image_capture_source_v1_interface, 1, id), &sourceCalls, nullptr, nullptr);
                }, destroyed};
            wl_resource_set_implementation(wl_resource_create(client, &ext_output_image_capture_source_manager_v1_interface, 1, id), &calls, nullptr, nullptr);
        });
        wl_global_create(display_, &ext_image_copy_capture_manager_v1_interface, 1, this, [](wl_client* client, void*, uint32_t, uint32_t id) {
            static const struct ext_image_copy_capture_manager_v1_interface calls = {
                [](wl_client*, wl_resource*, uint32_t, wl_resource*, uint32_t) {},
                [](wl_client*, wl_resource*, uint32_t, wl_resource*, wl_resource*) {},
                destroyed};
            wl_resource_set_implementation(wl_resource_create(client, &ext_image_copy_capture_manager_v1_interface, 1, id), &calls, nullptr, nullptr);
        });
        thread_ = std::thread([this] {
            while (!stop_) {
                wl_event_loop_dispatch(wl_display_get_event_loop(display_), 10);
                wl_display_flush_clients(display_);
            }
        });
    }
    ~ReconnectCompositor() {
        stop_ = true;
        thread_.join();
        wl_display_destroy_clients(display_);
        wl_display_destroy(display_);
    }
    bool ready() const { return ready_; }

private:
    bool ready_ = false;
    wl_display* display_ = nullptr;
    std::atomic_bool stop_{false};
    std::thread thread_;
};
}

class ImageCopyCaptureTest : public QObject {
    Q_OBJECT
    QTemporaryDir runtime_{QStringLiteral("/tmp/pgi-XXXXXX")};
    struct Answer { QImage image; Error error; };
    // One capture from a window that takes this many steps to its last size; below zero it never gets there.
    std::optional<Answer> capture(const GrowingWindow& window, int budgetMs) {
        std::optional<Answer> answer;
        if (!window.ready()) return answer;
        ImageCopyCapture capture;
        if (!putgd::test::waitFor([&] { return capture.outputsAvailable(); })) return answer;
        capture.captureOutput("TEST-1", ResourceLimits{}, [&](QImage image, Error error) { answer = Answer{std::move(image), std::move(error)}; });
        putgd::test::waitFor([&] { return answer.has_value(); }, budgetMs);
        return answer;
    }
private slots:
    void initTestCase() {
        QVERIFY(runtime_.isValid());
        qputenv("XDG_RUNTIME_DIR", runtime_.path().toUtf8());
        qputenv("WAYLAND_DISPLAY", "growing");
        qunsetenv("WAYLAND_SOCKET");
    }
    void aWindowThatGrowsIsCopiedAtItsLastSize_data() {
        QTest::addColumn<int>("steps");
        QTest::newRow("it keeps its size") << 0;
        QTest::newRow("one new size") << 1;
        QTest::newRow("half a second of new sizes") << 31;
    }
    void aWindowThatGrowsIsCopiedAtItsLastSize() {
        QFETCH(int, steps);
        const GrowingWindow window(steps);
        const auto answer = capture(window, 10000);
        QVERIFY(answer);
        QVERIFY2(answer->error.code.isEmpty(), qPrintable(answer->error.code + ": " + answer->error.message));
        QCOMPARE(answer->image.size(), sizeAfter(steps));
        QCOMPARE(answer->image.pixel(steps, steps), QRgb(shade));
        QCOMPARE(window.ended() > 0, steps > 0);
        // It waits for the last size, and doesn't ask for one copy after another meanwhile.
        QVERIFY2(window.ended() <= 5, qPrintable(QString::number(window.ended())));
    }
    void aWindowThatNeverSettlesEndsTheCapture() {
        const GrowingWindow window(-1);
        const auto answer = capture(window, 15000);
        QVERIFY(answer);
        QCOMPARE(answer->error.code, QString("capture_timeout"));
        QVERIFY(answer->image.isNull());
    }
    void reconnectTimersStopWhenConnectedAndRestartOnCompositorRestart() {
        const auto priorDisplay = qgetenv("WAYLAND_DISPLAY");
        const auto priorSession = qgetenv("XDG_SESSION_TYPE");
        const auto priorDesktop = qgetenv("XDG_CURRENT_DESKTOP");
        const auto priorPlatform = qgetenv("QT_QPA_PLATFORM");
        auto restoreEnv = qScopeGuard([&] {
            const auto restore = [](const char* name, const QByteArray& value) {
                if (value.isNull()) qunsetenv(name);
                else qputenv(name, value);
            };
            restore("WAYLAND_DISPLAY", priorDisplay);
            restore("XDG_SESSION_TYPE", priorSession);
            restore("XDG_CURRENT_DESKTOP", priorDesktop);
            restore("QT_QPA_PLATFORM", priorPlatform);
        });
        qputenv("XDG_SESSION_TYPE", "wayland");
        qputenv("XDG_CURRENT_DESKTOP", "KDE");
        qunsetenv("QT_QPA_PLATFORM");

        // When no compositor socket exists at startup, reconnect timers stay active.
        qputenv("WAYLAND_DISPLAY", "reconnect-missing");
        {
            WaylandOutputs outputs;
            DataControlClipboard clipboard;
            ImageCopyCapture capture;
            QVERIFY(outputs.layout().isEmpty());
            QVERIFY(!clipboard.available());
            QVERIFY(!capture.outputsAvailable());
            QVERIFY(outputs.reconnectActive());
            QVERIFY(clipboard.reconnectActive());
            QVERIFY(capture.reconnectActive());
        }

        // Connected clients stop their reconnect timers, restart them on real
        // socket EOF/disconnect, and automatically reconnect after compositor restart.
        qputenv("WAYLAND_DISPLAY", "reconnect");
        auto compositor = std::make_unique<ReconnectCompositor>("reconnect");
        QVERIFY(compositor->ready());
        WaylandOutputs outputs;
        DataControlClipboard clipboard;
        ImageCopyCapture capture;
        QVERIFY(putgd::test::waitFor([&] { return !outputs.layout().isEmpty() && clipboard.available() && capture.outputsAvailable(); }, 3000));
        QVERIFY(!outputs.reconnectActive());
        QVERIFY(!clipboard.reconnectActive());
        QVERIFY(!capture.reconnectActive());

        // Simulate compositor shutdown / crash: closes all client sockets.
        compositor.reset();
        QVERIFY(putgd::test::waitFor([&] { return outputs.layout().isEmpty() && !clipboard.available() && !capture.outputsAvailable(); }, 3000));
        QVERIFY(outputs.reconnectActive());
        QVERIFY(clipboard.reconnectActive());
        QVERIFY(capture.reconnectActive());

        // Compositor comes back on the same socket: all three reconnect and stop polling.
        compositor = std::make_unique<ReconnectCompositor>("reconnect");
        QVERIFY(compositor->ready());
        QVERIFY(putgd::test::waitFor([&] { return !outputs.layout().isEmpty() && clipboard.available() && capture.outputsAvailable(); }, 4000));
        QVERIFY(!outputs.reconnectActive());
        QVERIFY(!clipboard.reconnectActive());
        QVERIFY(!capture.reconnectActive());
    }
};
QTEST_GUILESS_MAIN(ImageCopyCaptureTest)
#include "test_image_copy_capture.moc"
