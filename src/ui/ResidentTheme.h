#pragma once
#include <QByteArray>
#include <QGuiApplication>

namespace putgd {
// The widget resident and putgd-ui on Plasma draw their own UI with put.gd's
// Fusion proxy style, IBM Plex fonts, portal/kdeglobals Appearance, and portal
// FileDialog. Loading KDEPlasmaPlatformTheme6.so pulls ~99 extra shared
// libraries (KF6*, Qt6Quick, Qt6Qml, Qt6Network, libcurl, duktape, Mesa/LLVM),
// costing ~65 ms and ~30-85 MiB RSS at startup.
// Hold this across QApplication construction: Qt then selects only its built-in
// generic theme without clearing XDG_CURRENT_DESKTOP. Both variables are
// restored afterwards so child processes still inherit the host environment.
class GenericResidentTheme final {
public:
 GenericResidentTheme()
  :wasSet_(qEnvironmentVariableIsSet("QT_QPA_PLATFORMTHEME")),previous_(qgetenv("QT_QPA_PLATFORMTHEME")),
   styleWasSet_(qEnvironmentVariableIsSet("QT_STYLE_OVERRIDE")),previousStyle_(qgetenv("QT_STYLE_OVERRIDE")){
  // Without desktop-settings awareness Qt adds no desktop-derived theme names.
  QGuiApplication::setDesktopSettingsAware(false);
  qputenv("QT_QPA_PLATFORMTHEME","generic");
  qunsetenv("QT_STYLE_OVERRIDE");
 }
 ~GenericResidentTheme(){
  if(wasSet_)qputenv("QT_QPA_PLATFORMTHEME",previous_);else qunsetenv("QT_QPA_PLATFORMTHEME");
  if(styleWasSet_)qputenv("QT_STYLE_OVERRIDE",previousStyle_);else qunsetenv("QT_STYLE_OVERRIDE");
 }
 GenericResidentTheme(const GenericResidentTheme&)=delete;
 GenericResidentTheme& operator=(const GenericResidentTheme&)=delete;
private:
 bool wasSet_;QByteArray previous_;
 bool styleWasSet_;QByteArray previousStyle_;
};
}
