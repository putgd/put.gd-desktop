#pragma once
#include "core/RecordingInhibit.h"
#include <QObject>

namespace putgd {
// Session D-Bus idle inhibitor for screen recordings (#4604).
// Tries org.gnome.SessionManager (idle flag 8), then org.freedesktop.ScreenSaver.
class DbusRecordingInhibit final : public QObject, public RecordingInhibit {
public:
    explicit DbusRecordingInhibit(QObject* parent = nullptr);
    ~DbusRecordingInhibit() override;
    void acquire(const QString& reason) override;
    void release() override;
private:
    enum class Backend { None, Gnome, ScreenSaver };
    void tryStep(int step, quint64 generation);
    static void releaseCookie(Backend backend, quint32 cookie);
    bool wanted_ = false;
    quint64 generation_ = 0;
    Backend active_ = Backend::None;
    quint32 cookie_ = 0;
    QString reason_;
};
}
