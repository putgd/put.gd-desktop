#pragma once
#include <QRect>
#include <QList>
#include <QString>

namespace putgd {
enum class PinBackend { Unsupported, X11, LayerShell, Gnome };
inline PinBackend pinBackend(const QString& adapter) {
 if(adapter=="cinnamon-x11"||adapter=="cinnamon-core-x11")return PinBackend::X11;
 if(adapter=="kde-wayland"||adapter=="hyprland-wayland"||adapter=="budgie-wayland")return PinBackend::LayerShell;
 if(adapter=="gnome-wayland")return PinBackend::Gnome;
 return PinBackend::Unsupported;
}

// A pin is sized in desktop coordinates. A 300 px image selected across
// 200 logical pixels must still cover 200 at 100%, even on another output.
struct PinGeometry {
 QRect rect;
 QSize original;
 int zoom=100,opacity=100;
 void scale(int percent,QPoint anchor) {
  zoom=qBound(10,percent,800);
  const auto size=(original*(zoom/100.)).expandedTo(QSize(1,1));
  const auto offset=anchor-rect.topLeft();
  rect=QRect(anchor-QPoint(qRound(double(offset.x())*size.width()/rect.width()),
                           qRound(double(offset.y())*size.height()/rect.height())),size);
 }
 void keepVisible(const QList<QRect>& screens) {
  if(screens.isEmpty())return;
  for(const auto& screen:screens){
   const auto visible=screen.intersected(rect);
   if(visible.width()>=qMin(16,rect.width())&&visible.height()>=qMin(16,rect.height()))return;
  }
  rect.moveCenter(screens.first().center());
 }
};
}
