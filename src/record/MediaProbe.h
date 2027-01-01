#pragma once
#include <QJsonArray>
#include <QJsonObject>
#include <QString>

namespace putgd::record {
// Truthful inventory of what this installation can record and export, built
// from the GStreamer registry and the FFmpeg libraries the helper links.
// It opens no capture source, no audio device and no portal session. The
// resident never runs this code; it reads the JSON from a transient process.
QJsonObject probeMedia();
// Targets and per-target refusal reasons for a wlr-capture (ext-image-copy-capture) session.
void imageCopyTargets(int outputs, bool windows, const QString& windowReason, QJsonArray* targets, QJsonObject* targetReasons);
// KWin 6.6 leaves the requesting client's own windows (the control bar, ring
// and dimming) out of the streams it creates for that client. Asks KWin and
// waits for the answer; false where there is no KWin.
bool kwinHidesRequester();
// "x11", "wayland", "none" or the session type the environment names.
QString sessionType();
}
