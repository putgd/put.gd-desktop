#pragma once
#include "core/Error.h"
#include <QJsonObject>
#include <functional>

namespace putgd {
// Presentation the helper cannot do itself where the compositor keeps clients
// from placing their own surfaces. On GNOME the put.gd Shell extension runs the
// region selector, draws the ready ring and outside dimming as Shell actors and
// moves the helper's control bar out of the recorded area. Unset elsewhere,
// where the helper selects and places everything (X11, KDE layer-shell).
class RecordingShell {
public:
    using Reply = std::function<void(Error, QJsonObject)>;
    virtual ~RecordingShell() = default;
    // True when a recording region can be chosen through this shell now.
    virtual bool selectsRegions() const = 0;
    // When it cannot, why, if the shell knows (an extension that is off, or an
    // older one still loaded after an upgrade); empty leaves the region to the helper.
    virtual Error regionError() const { return {}; }
    // Replies {rect: [x, y, w, h]} in logical desktop pixels, or cancelled.
    virtual void selectRegion(Reply) = 0;
    // Closes an open selector; its pending selectRegion reply reports cancelled.
    virtual void cancelSelection() = 0;
    // {rect, kind, state: ready|recording|paused, pid}: ring, dimming (recording
    // and paused) and bar placement. Replies {bar: {placed, outside, rect}}.
    virtual void showFrame(const QJsonObject&, Reply) = 0;
    virtual void hideFrame() = 0;
    // #4564: temporarily hides the shell's recording frame and dimming while a
    // screenshot reads the screen, then restores them. Default is a no-op.
    virtual void clearFrame(bool clear, Reply reply) { Q_UNUSED(clear); reply({}, {}); }
    // Where the pointer moves anywhere on the desktop, for the length of a
    // scroll capture's auto-scroll (#1531): {x, y, t} in logical desktop
    // pixels and CLOCK_MONOTONIC milliseconds, every motion, the capture's own
    // included. False where the shell cannot (an older extension still loaded).
    virtual bool watchesPointer() const { return false; }
    virtual void watchPointer(std::function<void(QJsonObject)>) {}
    virtual void unwatchPointer() {}
};
}
