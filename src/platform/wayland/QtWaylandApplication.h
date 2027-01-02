#pragma once

#include <QGuiApplication>
#include <QtGui/qguiapplication_platform.h>

namespace putgd {
inline auto* qtWaylandApplication() {
 using Wayland=QNativeInterface::QWaylandApplication;
#if QT_VERSION >= QT_VERSION_CHECK(6,10,0) && QT_VERSION < QT_VERSION_CHECK(6,11,0)
 // Qt 6.11 appends xkbContext() after the eight unchanged 6.10 methods.
 // The shared Ubuntu DEB needs Qt's own connection for the unmap fence.
 // Request only this known revision pair. Leave future revisions to Qt.
 struct Revision2 : QNativeInterface::Private::NativeInterface<Wayland> {
  static constexpr int revision(){return 2;}
 };
 if(qstrncmp(qVersion(),"6.11.",5)==0)return qGuiApp->nativeInterface<Wayland,Revision2>();
#endif
 return qGuiApp->nativeInterface<Wayland>();
}
}
