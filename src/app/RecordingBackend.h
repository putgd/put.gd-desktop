#pragma once
#include "core/RecordingModel.h"
#include "core/RecordingWindows.h"
#include <functional>
#include <memory>

namespace putgd {
namespace recording {
// The production helper's reply deadlines (RecordingHelperBackend). A session
// client waits past them (LocalServer::replyDeadlineMs), so the resident's own
// answer, recording_helper_timeout included, always reaches the caller.
// helperExportMs is an inactivity limit renewed whenever the helper reports a
// higher exportFraction; QTimer runs on CLOCK_MONOTONIC on Linux, so system
// sleep does not count as standing still.
inline constexpr int helperStartupMs = 10000, helperProbeMs = 30000, helperCommandMs = 15000, helperStopMs = 2 * helperCommandMs, helperPrepareMs = 600000, helperExportMs = 300000;
}
// The resident's view of a recording backend. The production backend
// supervises the transient putgd-record helper; tests inject a fake. Replies
// and events may arrive on any thread; RecordingService marshals them.
// Capability/status inspection must not start capture or permission prompts.
class RecordingBackend {
public:
    using Reply = std::function<void(Error, QJsonObject)>;
    using Event = std::function<void(QJsonObject)>;
    virtual ~RecordingBackend() = default;
    // {available, reason?, targets, formats, codecs, audio:{system,microphone}, overlayExclusion}
    virtual QJsonObject capabilities() const = 0;
    // #1364: the inputs a recording can narrate from and the one `device` (a
    // source name; empty for the system default input) resolves to:
    // {available, reason?, message?, device?: {id, label}, devices: [{id, label,
    // default}], defaultIsMonitor}. Asks the sound server and opens no device.
    virtual void microphones(const QString& device, Reply reply);
    // Makes capabilities() current (a lazy helper probe); never starts capture.
    virtual void refreshCapabilities(std::function<void()> done, bool retryProbeError = true) { Q_UNUSED(retryProbeError); done(); }
    // Unsolicited events: {"id", "event": "stopped"|"failed"|"progress", ...}; from
    // the helper backend also "lateResult" {command, ok}: a command answered after
    // its deadline, whose caller already had recording_helper_timeout (#1443).
    virtual void setEventSink(Event) = 0;
    // Shows ready bounds/controls and asks for any consent. Result: {canvas:[w,h]}.
    virtual void prepare(const QString& id, const RecordingTarget&, const RecordingConfig&, const QString& stagingDirectory, Reply, const QJsonObject& reviewOptions = {}) = 0;
    // start | pause | resume | stop | cancel | raise | overlay. Reply only once the
    // helper reached the state. start/stop report audioEncoder (empty when silent);
    // stop also replies {durationUs, canvas:[w,h]}.
    virtual void control(const QString& id, const QString& command, const QJsonObject& params, Reply) = 0;
    // One frame at clip time with trim/masks applied: {png: base64, timeUs}.
    virtual void preview(const QString& id, const RecordingEdit&, const RecordingConfig&, qint64 timeUs, int maxEdge, Reply) = 0;
    // Writes the final file to outputPath: {bytes, durationUs}.
    virtual void exportClip(const QString& id, const RecordingEdit&, const RecordingConfig&, const QString& outputPath, Reply) = 0;
    // Pushes the authoritative edit (and config) to the helper's review window.
    // limits: {animationSeconds, animationEdge} so the review can warn before an export is refused.
    // answer, when the push answers a window proposal: {proposal} once applied,
    // plus refused {code, message, revision} when it was not.
    virtual void setEdit(const QString&, const RecordingEdit&, const RecordingConfig&, const QJsonObject& limits, const QJsonObject& answer = {}) { Q_UNUSED(limits); Q_UNUSED(answer); }
    // Releases helper/staging ownership for the id without an upload.
    virtual void discard(const QString& id) = 0;
    // The process that owns the session's windows (the control bar), or 0.
    virtual qint64 processId(const QString&) const { return 0; }
    // How long a starting, recording or paused capture may go without an event
    // before the service counts its backend hung and ends the session (#1994); 0 never does.
    virtual int silenceLimitMs() const { return 0; }
};
class UnavailableRecordingBackend final : public RecordingBackend {
public:
    explicit UnavailableRecordingBackend(QString reason = "recording_helper_missing") : reason_(std::move(reason)) {}
    QJsonObject capabilities() const override;
    void setEventSink(Event) override {}
    void prepare(const QString&, const RecordingTarget&, const RecordingConfig&, const QString&, Reply reply, const QJsonObject& = {}) override { reply(unavailable(), {}); }
    void control(const QString&, const QString&, const QJsonObject&, Reply reply) override { reply(unavailable(), {}); }
    void preview(const QString&, const RecordingEdit&, const RecordingConfig&, qint64, int, Reply reply) override { reply(unavailable(), {}); }
    void exportClip(const QString&, const RecordingEdit&, const RecordingConfig&, const QString&, Reply reply) override { reply(unavailable(), {}); }
    void discard(const QString&) override {}
private:
    Error unavailable() const;
    QString reason_;
};
}
