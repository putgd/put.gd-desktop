#pragma once
#include "ui/ScreenTool.h"
#include "RegionSelector.h"
#include "RegionSelection.h"
#include <QElapsedTimer>
#include <QObject>
#include <QWidget>
namespace putgd {
class RegionOverlay final:public RegionSelector {
 Q_OBJECT
public:
 // frozen: every frame carries the pixels captured before selection (#629),
 // drawn as the backdrop; otherwise the surfaces are transparent over a live desktop.
 explicit RegionOverlay(QList<CaptureFrame>,QObject* parent=nullptr,QString outcome={},bool frozen=false);
 void setTool(const QString& mode){tool_.start(mode,QCursor::pos());}
 QJsonObject reading() const {return tool_.reading();}
 ~RegionOverlay() override;
 // On X11 this first waits for another client, such as an open menu, to let go
 // of the mouse: until then a drag would go to that client. One that holds only
 // the keyboard, such as a remote desktop, doesn't matter. Nothing is shown meanwhile, so the menu can still be used and closed. After grabWaitMs the
 // selection ends and says what to do. A frozen selection already holds the
 // menu's pixels and waits longer.
 static constexpr int grabWaitMs=3000,grabRetryMs=50,frozenGrabWaitMs=60000;
 // The selection then holds the mouse until it ends. GNOME puts its top bar and
 // dock above every window, so a drag that starts there would otherwise go to
 // GNOME.
 void start() override;
 void cancel();
 void cancel(Error error) override;
private:
 class Surface;
 void watchScreens();
 void waitForMouse();
 void open();
 void press(QPointF);
 void move(QPointF);
 void release(QPointF);
 void finish();
 void repaint();
 int keyboardScreen_=-1,hintScreen_=0;
 bool frozen_=false;
 RegionHintFade hint_{[this]{repaint();}};
 QList<CaptureFrame> frames_;ScreenTool tool_{frames_};
 QString outcome_;
 QList<Surface*> surfaces_;
 RegionPaintStats stats_;
 QRectF selection_;
 QPointF anchor_;
 bool dragging_=false,finished_=false;
 QElapsedTimer grabClock_;
 int grabAttempts_=0;
};
}
