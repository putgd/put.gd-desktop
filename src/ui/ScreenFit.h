#pragma once
#include <QPoint>
#include <QSize>
class QWidget;
namespace putgd::Ui {
// The largest size a window can open at on its screen: the free area less room for a desktop's title bar and,
// on Wayland, where Qt can't see panels, for a panel.
QSize screenRoom(const QWidget* window);
QSize screenRoom(QSize screenSize, QSize availableSize, bool ubuntuWayland);
// Keeps a window within the screen it opens on: shown for the first time, or on another screen, a larger size is cut
// to screenRoom() and the smallest size gives way with it. The same happens to an open window when its screen's scaling
// or resolution changes. The size comes back when the window is shown on a larger screen, or its screen gets larger
// again, unless something else resized it since. A window cut on the screen the desktop chose is moved within that screen,
// except on Wayland, which places windows itself. Does nothing on platforms without real screens (offscreen).
void fitToScreen(QWidget* window);
// Tests: the room to use, on any platform, and where its screen starts. An empty size: no override.
void setScreenRoomOverride(QSize room, QPoint position = {});
}
