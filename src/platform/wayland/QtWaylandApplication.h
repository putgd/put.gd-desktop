#pragma once

#include <QGuiApplication>
#include <QtGui/qguiapplication_platform.h>

namespace putgd {
inline auto* qtWaylandApplication() {
 using Wayland=QNativeInterface::QWaylandApplication;
 if(auto* native=qGuiApp->nativeInterface<Wayland>())return native;

 // Qt 6.11 appended xkbContext() to revision 1. Only use the eight
 // methods common to both revisions, including display() for the fence
 // on the connection that owns the selector. Never guess a new layout.
 using Built=QNativeInterface::Private::NativeInterface<Wayland>;
 if constexpr(Built::revision()==1 || Built::revision()==2){
  struct Other : Built {
   static constexpr int revision(){return Built::revision()==1?2:1;}
  };
  return qGuiApp->nativeInterface<Wayland,Other>();
 }
 return static_cast<Wayland*>(nullptr);
}
}
