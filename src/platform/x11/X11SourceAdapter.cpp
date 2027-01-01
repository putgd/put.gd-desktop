#include "X11SourceAdapter.h"
#include "CinnamonRegionCapture.h"
#include "X11CompositorSettle.h"
#include "NativeRegionOverlay.h"
#include "ui/RegionOverlay.h"
#include "ui/CountdownPill.h"
#include "ui/SelectionOutline.h"
#include "core/ScreenReading.h"
#include "platform/SessionLock.h"
#include <QCursor>
#include <QTimer>
#include <QScreen>
#include <QThread>
#include <QJsonArray>
#include <QGuiApplication>
#include <algorithm>
#include <cmath>
#include "putgd/strings/core.h"
#include "putgd/strings/platform.h"
namespace putgd {
namespace {
Error selectionError(const X11Target& target,const QRectF& rectangle,const ResourceLimits& limits){
 QRectF bounds;qreal density=0;
 for(const auto& frame:target.layout){bounds=bounds.united(frame.logicalRect);if(frame.logicalRect.intersects(rectangle))density=std::max(density,frame.density);}
 const bool finite=std::isfinite(rectangle.x())&&std::isfinite(rectangle.y())&&std::isfinite(rectangle.width())&&std::isfinite(rectangle.height())&&std::isfinite(rectangle.right())&&std::isfinite(rectangle.bottom());
 if((target.action!="region"&&target.action!="repeat")||!finite||rectangle.isEmpty()||!bounds.contains(rectangle)||!std::isfinite(density)||density<=0)return {"capture_geometry",putgd::strings::platform::x11_source_adapter::invalid_region_selection(),{}};
 const auto width=std::ceil(rectangle.right()*density)-std::floor(rectangle.left()*density),height=std::ceil(rectangle.bottom()*density)-std::floor(rectangle.top()*density);
 if(!std::isfinite(width)||!std::isfinite(height)||width*height>std::min(limits.imagePixels,limits.imageBytes/4))return {"image_limit",putgd::strings::platform::failure::pixel_limit(),{}};
 return {};
}
// How long a region picture waits for the selector's outline to leave the screen. A busy Plasma took up to 0.3 s. It is
// also what a region costs whose own border looks just like the outline.
constexpr int outlineLimitMs=700,outlineRetryMs=20;
bool outlineShown(const QList<CaptureFrame>& frames,const QRectF& selection){
 return std::ranges::any_of(frames,[&](const CaptureFrame& frame){
  const auto part=selection.intersected(frame.logicalRect);
  return selectionOutlineShown(frame.pixels,{(part.topLeft()-frame.logicalRect.topLeft())*frame.density,part.size()*frame.density},frame.density);
 });
}
bool sameTarget(const X11Target& a,const X11Target& b){
 if(a.tool!=b.tool||a.action!=b.action||a.rememberRegion!=b.rememberRegion||a.screenshotFirst!=b.screenshotFirst||a.window!=b.window||a.nativeWindowRect!=b.nativeWindowRect||a.nativeArea!=b.nativeArea||a.logicalSelection!=b.logicalSelection||a.layout.size()!=b.layout.size())return false;
 for(int i=0;i<a.layout.size();++i){const auto& x=a.layout[i];const auto& y=b.layout[i];if(x.identity!=y.identity||x.logicalRect!=y.logicalRect||x.nativeRect!=y.nativeRect||x.density!=y.density||x.rotation!=y.rotation)return false;}
 return true;
}
}

X11SourceAdapter::X11SourceAdapter(QObject* parent,bool nativeRegionSelector):QObject(parent),nativeRegionSelector_(nativeRegionSelector){connect(&shortcuts_,&X11Shortcuts::activated,this,&X11SourceAdapter::actionRequested);connect(&shortcuts_,&X11Shortcuts::bindingsChanged,this,&X11SourceAdapter::capabilitiesChanged);connect(&shortcuts_,&X11Shortcuts::connectionLost,this,&X11SourceAdapter::displayLost);}
X11SourceAdapter::~X11SourceAdapter(){
 cancelAcquisition();clipboard_.cancel();
 for(auto* t:workers_){t->wait();delete t;}
 // Completed selectors can still await DeferredDelete. Destroy them while the
 // adapter's state is alive, before QObject tears down children after members.
 const auto selectors=findChildren<RegionSelector*>(QString{},Qt::FindDirectChildrenOnly);
 for(auto* selector:selectors){
  // The event loop may have stopped before DeferredDelete. Never deliver a
  // delayed selection/cancellation to external captures during owner teardown.
  QObject::disconnect(selector,nullptr,this,nullptr);
  delete selector;
 }
 const auto captures=findChildren<CinnamonRegionCapture*>(QString{},Qt::FindDirectChildrenOnly);
 for(auto* request:captures)delete request;
 const auto settles=findChildren<X11CompositorSettle*>(QString{},Qt::FindDirectChildrenOnly);
 for(auto* settle:settles)delete settle;
}
quint64 X11SourceAdapter::clipboardRevision()const{return clipboard_.revision();}
QJsonObject X11SourceAdapter::capabilities()const {
 const auto captureStatus=QJsonObject{{"available",capture_.available()},{"mode","visible-pixels"},{"consent","none"}};
 const auto clipboardStatus=QJsonObject{{"available",clipboard_.available()},{"types",QJsonArray{"files","image","text"}},{"import","asynchronous-x11-selection"},{"result","qt-ownership"}};
 auto repeat=captureStatus;repeat["remembered"]=lastRegion_.has_value();
 return {{"adapter","cinnamon-x11"},{"capture",QJsonObject{{"region",captureStatus},{"text",captureStatus},{"copyimage",captureStatus},{"pickcolor",captureStatus},{"ruler",captureStatus},{"pin",captureStatus},{"window",captureStatus},{"desktop",captureStatus},{"monitor",captureStatus},{"repeat",repeat}}},{"delay",QJsonObject{{"available",capture_.available()},{"seconds",QJsonArray{3,5,10}},{"indicator","window"}}},{"clipboard",clipboardStatus},{"shortcuts",QJsonObject{{"holder","x11"},{"available",shortcuts_.available()},{"bindings",shortcuts_.status()},{"keyPaths",shortcuts_.keyPaths()}}}};
}
SourceAdapter::PreparedAcquisition X11SourceAdapter::prepareAcquisition(const QString& requested) {
 const bool text=SourceAdapter::regionOnly(requested);const QString action=text?QStringLiteral("region"):requested;
 QPointer<X11SourceAdapter> guard(this);
 if(action=="clipboard"){const auto revision=clipboard_.revision();return [guard,revision](const ResourceLimits& limits,std::function<void(PayloadResult)> cb){if(guard)guard->clipboard_.acquire(limits,std::move(cb),revision);else cb({{},{"source_unavailable",putgd::strings::platform::failure::adapter_closed(),{}}});};}
 // Repeat last region (#1363): the remembered rectangle on an unchanged layout.
 Error error;auto target=capture_.freeze(action=="repeat"?QStringLiteral("region"):action,error);target.outcome=captureOutcome_;target.tool=screenToolMode(requested);target.rememberRegion=!text;target.screenshotFirst=action=="region"&&regionScreenshotFirst_;
 target.delaySeconds=action=="region"&&!regionScreenshotFirst_?captureDelay_:0;
 if(action=="repeat"&&!error){
  if(!lastRegion_)error=noLastRegion();
  else if(!sameLayout(lastRegion_->layout,target.layout))error=lastRegionLayoutChanged();
  else{target.action="repeat";target.logicalSelection=lastRegion_->rectangle;}
 }
 return [guard,target,error](const ResourceLimits& limits,std::function<void(PayloadResult)> cb){if(error){cb({{},error});return;}if(guard)guard->capture(target,limits,std::move(cb));else cb({{},{"source_unavailable",putgd::strings::platform::failure::adapter_closed(),{}}});};
}
void X11SourceAdapter::acquire(const QString& action,const ResourceLimits& limits,std::function<void(PayloadResult)> cb){prepareAcquisition(action)(limits,std::move(cb));}
void X11SourceAdapter::acquireFrozen(const X11Target& target,const ResourceLimits& limits,std::function<void(PayloadResult)> callback){capture(target,limits,std::move(callback));}
void X11SourceAdapter::capture(const X11Target& target,const ResourceLimits& limits,std::function<void(PayloadResult)> cb){
 if(overlay_){cb({{},{"busy_selecting",putgd::strings::platform::failure::selection_active(),{}}});return;}
 qint64 pixels=0;for(const auto& frame:target.layout){const qint64 count=qint64(frame.nativeRect.width())*frame.nativeRect.height();if(count>limits.imagePixels-pixels){cb({{},{"image_limit",putgd::strings::platform::x11_source_adapter::the_combined_monitor_layout_exceeds(),{}}});return;}pixels+=count;}
 Error error;if(!capture_.unchanged(target,error)){cb({{},error});return;}
 if(target.action=="repeat"){acquireRepeatFrozen(target,limits,std::move(cb));return;}
 if(target.action!="region"){
  // The root shows what the compositor last drew. A busy Cinnamon keeps a menu or
  // window of ours there after it closed (#2081, #3076). It writes a picture while it
  // draws and shows that drawing afterwards, so once a second picture is written the
  // first drawing is on the screen.
  clearScreen([guard=QPointer<X11SourceAdapter>(this),target,limits,generation=generation_,cb=std::move(cb)](ClearScreen clear)mutable{
   if(!guard||guard->generation_!=generation){cb({{},{"cancelled",putgd::strings::platform::failure::capture_cancelled(),{}}});return;}
   guard->afterCinnamonDraws(guard->capture_.cinnamonCompositor()?2:0,QDeadlineTimer(1000),target,limits,generation,[adapter=guard.data(),target,limits,clear=std::move(clear),cb=std::move(cb)](Error error)mutable{
    QList<CaptureFrame> frames;if(!error)frames=adapter->capture_.frames(target,error);
    clear.reset();
    if(error){cb({{},error});return;}
    adapter->compose(std::move(frames),target.logicalSelection,limits,std::move(cb));
   });
  });
  return;
 }
 selectRegionFrozen(target,limits,[this,target,limits,cb=std::move(cb)](RegionSelectionResult selection)mutable{
  if(selection.error){cb({{},selection.error});return;}
  if(!target.delaySeconds){acquireSelectedRegionFrozen(target,selection,limits,std::move(cb));return;}
  // Area first, then the countdown, then the pixels (#1363).
  delayed(target.delaySeconds,[this,target,selection,limits,cb=std::move(cb)](Error error)mutable{
   if(error){cancelAcquisition();cb({{},std::move(error)});return;}
   acquireSelectedRegionFrozen(target,selection,limits,std::move(cb));
  });
 });
}
void X11SourceAdapter::afterCinnamonDraws(int drawings,QDeadlineTimer deadline,const X11Target& target,const ResourceLimits& limits,quint64 generation,std::function<void(Error)> cb){
 if(drawings<=0){cb({});return;}
 // One pixel each: a whole picture takes 150 ms at 1280x800 and grows with the screen.
 auto pixel=target.layout.first();pixel.nativeRect.setSize({1,1});
 auto* request=new CinnamonRegionCapture({pixel},limits,this);regionCaptures_.insert(request);
 connect(request,&CinnamonRegionCapture::acquired,this,[this,request,drawings,deadline,target,limits,generation,cb=std::move(cb)](QList<CaptureFrame>,Error error)mutable{
  regionCaptures_.remove(request);
  if(generation!=generation_){cb({"cancelled",putgd::strings::platform::failure::capture_cancelled(),{}});return;}
  // Without an answer in time, the capture reads the screen as it is.
  if(error){qWarning("Cinnamon did not draw on request (%s); capturing without waiting",qPrintable(error.code));cb({});return;}
  afterCinnamonDraws(drawings-1,deadline,target,limits,generation,std::move(cb));
 });
 QTimer::singleShot(int(deadline.remainingTime()),request,&CinnamonRegionCapture::cancel);
 request->start();
}
void X11SourceAdapter::acquireRepeatFrozen(const X11Target& target,const ResourceLimits& limits,std::function<void(PayloadResult)> cb){
 if(overlay_){cb({{},{"busy_selecting",putgd::strings::platform::failure::selection_active(),{}}});return;}
 const auto error=selectionError(target,target.logicalSelection,limits);if(error){cb({{},error});return;}
 // The same path a selected region takes, with no selector to remove first.
 captureSelected(target,target.logicalSelection,limits,std::move(cb),generation_);
}
bool X11SourceAdapter::sameLayout(const QList<CaptureFrame>& a,const QList<CaptureFrame>& b){
 if(a.size()!=b.size())return false;
 for(int i=0;i<a.size();++i)if(a[i].identity!=b[i].identity||a[i].logicalRect!=b[i].logicalRect||a[i].nativeRect!=b[i].nativeRect||a[i].density!=b[i].density||a[i].rotation!=b[i].rotation)return false;
 return true;
}
void X11SourceAdapter::countdown(int seconds,std::function<void(Error)> reply){
 if(countdown_||overlay_){reply({"busy_selecting",putgd::strings::platform::x11_source_adapter::another_capture_countdown_selection_is(),{}});return;}
 auto callback=std::make_shared<std::function<void(Error)>>(std::move(reply));
 auto* pill=new CountdownPill(seconds,[this,callback](bool expired){
  auto* shown=countdown_.data();countdown_=nullptr;if(shown)shown->hide();
  if(!expired){if(shown)shown->deleteLater();(*callback)({"cancelled",putgd::strings::platform::x11_source_adapter::capture_countdown_cancelled(),{}});return;}
  // The pill is hidden; read nothing until the compositor has presented that.
  // Qt places an X11 screen at its native origin and scales only within it.
  QRect area;
  if(shown){const auto* screen=shown->screen();const auto origin=screen?screen->geometry().topLeft():QPoint();const auto scale=shown->devicePixelRatioF();area=QRectF(QPointF(origin)+QPointF(shown->pos()-origin)*scale,QSizeF(shown->size())*scale).toAlignedRect();}
  if(shown)shown->deleteLater();
  QGuiApplication::sync();
  auto* settle=new X11CompositorSettle({area},this);settles_.insert(settle);
  connect(settle,&X11CompositorSettle::settled,this,[this,settle,callback]{const bool current=settles_.remove(settle);settle->deleteLater();(*callback)(current?Error{}:Error{"cancelled",putgd::strings::platform::x11_source_adapter::capture_countdown_cancelled(),{}});});
  settle->start();
 });
 countdown_=pill;
 pill->setWindowFlags(Qt::ToolTip|Qt::FramelessWindowHint|Qt::WindowStaysOnTopHint|Qt::X11BypassWindowManagerHint|Qt::WindowDoesNotAcceptFocus);
 auto* screen=QGuiApplication::screenAt(QCursor::pos());if(!screen)screen=QGuiApplication::primaryScreen();
 if(screen)pill->move(CountdownPill::position(screen->geometry(),pill->size()));
 pill->start();
}
void X11SourceAdapter::sessionLocked(std::function<void(bool)> reply){querySessionLocked(this,std::move(reply));}
void X11SourceAdapter::selectRegionFrozen(const X11Target& target,const ResourceLimits& limits,std::function<void(RegionSelectionResult)> cb){
 if(target.action!="region"){cb({{},0,{"capture_target",putgd::strings::platform::x11_source_adapter::region_selection_a_region_target(),{}}});return;}
 if(overlay_){cb({{},0,{"busy_selecting",putgd::strings::platform::failure::selection_active(),{}}});return;}
 qint64 pixels=0;for(const auto& frame:target.layout){const qint64 count=qint64(frame.nativeRect.width())*frame.nativeRect.height();if(count<=0||count>limits.imagePixels-pixels){cb({{},0,{"image_limit",putgd::strings::platform::x11_source_adapter::the_combined_monitor_layout_exceeds(),{}}});return;}pixels+=count;}
 Error error;if(!capture_.unchanged(target,error)){cb({{},0,error});return;}
 // A fresh selection invalidates older geometry. A live selection reads no
 // pixels; Screenshot first reads every monitor once, before the selector maps.
 selectedGeneration_=0;selectedTarget_={};frozenFrames_.clear();const auto generation=++generation_;
 auto callback=std::make_shared<std::function<void(RegionSelectionResult)>>(std::move(cb));
 if(!target.screenshotFirst){openSelector(target,limits,generation,{},[callback](RegionSelectionResult result){(*callback)(std::move(result));});return;}
 captureLayout(target,limits,generation,[this,target,limits,generation,callback](QList<CaptureFrame> frames,Error error){
  if(generation!=generation_){(*callback)({{},0,{"cancelled",putgd::strings::platform::failure::capture_cancelled(),{}}});return;}
  if(error){if(!error.details.contains("stage"))error.details["stage"]="freeze";(*callback)({{},0,error});return;}
  openSelector(target,limits,generation,std::move(frames),[callback](RegionSelectionResult result){(*callback)(std::move(result));});
 });
}
void X11SourceAdapter::regionPointerReleased(QList<NativeRegionOverlay::HeldButton> buttons){if(auto* native=qobject_cast<NativeRegionOverlay*>(overlay_.data()))native->pointerReleased(std::move(buttons));}
void X11SourceAdapter::captureLayout(const X11Target& target,const ResourceLimits& limits,quint64 generation,std::function<void(QList<CaptureFrame>,Error)> cb){
 clearScreen([guard=QPointer<X11SourceAdapter>(this),target,limits,generation,cb=std::move(cb)](ClearScreen clear)mutable{
  if(!guard||guard->generation_!=generation){cb({},{"cancelled",putgd::strings::platform::failure::capture_cancelled(),{}});return;}
  guard->readLayout(target,limits,generation,[clear=std::move(clear),cb=std::move(cb)](QList<CaptureFrame> frames,Error error)mutable{clear.reset();cb(std::move(frames),std::move(error));});
 });
}
void X11SourceAdapter::readLayout(const X11Target& target,const ResourceLimits& limits,quint64 generation,std::function<void(QList<CaptureFrame>,Error)> cb){
 const bool cinnamon=capture_.cinnamonCompositor();
 if(cinnamon)QGuiApplication::sync();
 // The root shows what the compositor last drew. On Cinnamon, wait for two
 // 1x1 drawings so a closed menu, window or outline is off the screen before
 // reading the root directly (#2081, #3076), instead of asking Cinnamon to
 // write a full-screen PNG for every monitor.
 afterCinnamonDraws(cinnamon?2:0,QDeadlineTimer(1000),target,limits,generation,[this,target,generation,cb=std::move(cb)](Error error)mutable{
  if(!error&&generation!=generation_)error={"cancelled",putgd::strings::platform::failure::capture_cancelled(),{}};
  QList<CaptureFrame> frames;if(!error)frames=capture_.frames(target,error);
  cb(error?QList<CaptureFrame>{}:std::move(frames),error);
 });
}
void X11SourceAdapter::openSelector(const X11Target& target,const ResourceLimits& limits,quint64 generation,QList<CaptureFrame> frozen,std::function<void(RegionSelectionResult)> cb){
 if(overlay_){cb({{},0,{"busy_selecting",putgd::strings::platform::failure::selection_active(),{}}});return;}
 const bool screenshot=!frozen.isEmpty();
 auto layout=screenshot?frozen:target.layout;
 RegionSelector* overlay=nullptr;
 if(target.tool.isEmpty()&&nativeRegionSelector_&&NativeRegionOverlay::supportsLayout(target.layout)){
  auto* native=new NativeRegionOverlay(layout,this,residentRegionCursor_,target.outcome,screenshot);overlay=native;
  if(releasePointer_)native->setPointerHandoff(handoffCursor_,std::exchange(releasePointer_,{}));
  if(cursorObserver_)native->setCursorObserver(std::exchange(cursorObserver_,{}));
 }else{
  auto* widget=new RegionOverlay(layout,this,target.outcome,screenshot);
  widget->setTool(target.tool);overlay=widget;
  if(releasePointer_)std::exchange(releasePointer_,{})();
 }
 overlay_=overlay;
 auto callback=std::make_shared<std::function<void(RegionSelectionResult)>>(std::move(cb));
 auto pixels=std::make_shared<QList<CaptureFrame>>(std::move(frozen));
 connect(overlay,&RegionSelector::selected,this,[this,overlay,target,limits,callback,generation,pixels](const QRectF& rectangle){
  // Both selector implementations withdraw before emitting; wait for object
  // destruction too, so no later acquisition can include a selector surface.
  const auto reading=target.tool.isEmpty()?QJsonObject{}:static_cast<RegionOverlay*>(overlay)->reading();
  connect(overlay,&QObject::destroyed,this,[this,overlay,target,rectangle,limits,callback,generation,pixels,reading]{
   if(overlay_==overlay)overlay_=nullptr;
   if(generation!=generation_){(*callback)({{},0,{"cancelled",putgd::strings::platform::failure::capture_cancelled(),{}}});return;}
   const auto error=target.tool.isEmpty()?selectionError(target,rectangle,limits):Error{};if(error){(*callback)({{},0,error});return;}
   selectedGeneration_=generation;selectedTarget_=target;frozenFrames_=std::move(*pixels);
   for(auto& frame:selectedTarget_.layout)frame.pixels={};
   (*callback)({rectangle,generation,{},reading});
  });
  overlay->deleteLater();
 });
 connect(overlay,&RegionSelector::cancelled,this,[this,overlay,callback](const Error& error){
  connect(overlay,&QObject::destroyed,this,[this,overlay,callback,error]{if(overlay_==overlay)overlay_=nullptr;(*callback)({{},0,error});});
  overlay->deleteLater();
 });
 overlay->start();
}
void X11SourceAdapter::acquireSelectedRegionFrozen(const X11Target& target,const RegionSelectionResult& selection,const ResourceLimits& limits,std::function<void(PayloadResult)> cb){
 if(selection.error){cb({{},selection.error});return;}
 if(!selection.generation||selection.generation!=generation_||selection.generation!=selectedGeneration_){cb({{},{"cancelled",putgd::strings::platform::x11_source_adapter::region_selection_expired_was_already(),{}}});return;}
 // Consume once even on validation failure; a selection cannot be replayed
 // against a different invocation target, even if that layout still exists.
 const bool matchingTarget=sameTarget(target,selectedTarget_);
 auto frozen=std::move(frozenFrames_);
 selectedGeneration_=0;selectedTarget_={};frozenFrames_.clear();
 if(!matchingTarget){cb({{},{"capture_target",putgd::strings::platform::x11_source_adapter::region_selection_target_changed(),{}}});return;}
 qint64 pixels=0;for(const auto& frame:target.layout){const qint64 count=qint64(frame.nativeRect.width())*frame.nativeRect.height();if(count<=0||count>limits.imagePixels-pixels){cb({{},{"image_limit",putgd::strings::platform::x11_source_adapter::the_combined_monitor_layout_exceeds(),{}}});return;}pixels+=count;}
 if(!target.tool.isEmpty()){
  Error changed;
  if(!capture_.unchanged(target,changed)){cb({{},changed});return;}
  if(!screen::valid(selection.reading,target.tool)){cb({{},{"capture_protocol",strings::core::screen_tools::failed(),{}}});return;}
  cb(screen::payload(selection.reading));return;
 }
 const auto error=selectionError(target,selection.rectangle,limits);if(error){cb({{},error});return;}
 // Repeat last region (#1363) remembers a region that was captured, here in memory only.
 cb=[this,target,rectangle=selection.rectangle,cb=std::move(cb)](PayloadResult result)mutable{
  result.payload.selection=rectangle;
  if(!result.error&&target.rememberRegion){auto layout=target.layout;for(auto& frame:layout)frame.pixels={};lastRegion_=RegionMemory{rectangle,std::move(layout)};}
  cb(std::move(result));
 };
 // Screenshot first: cut the result from the frames the user selected over.
 if(!frozen.isEmpty()){Error changed;if(!capture_.unchanged(target,changed)){cb({{},changed});return;}compose(std::move(frozen),selection.rectangle,limits,std::move(cb));return;}
 // captureSelected rechecks the frozen display/target before its first read.
 captureSelected(target,selection.rectangle,limits,std::move(cb),selection.generation);
}
void X11SourceAdapter::captureSelected(const X11Target& target,QRectF selection,const ResourceLimits& limits,std::function<void(PayloadResult)> cb,quint64 generation){
 clearScreen([guard=QPointer<X11SourceAdapter>(this),target,selection,limits,generation,cb=std::move(cb)](ClearScreen clear)mutable{
  if(!guard){cb({{},{"cancelled",putgd::strings::platform::failure::capture_cancelled(),{}}});return;}
  guard->readSelected(target,selection,limits,std::move(cb),generation,std::move(clear));
 });
}
void X11SourceAdapter::readSelected(const X11Target& target,QRectF selection,const ResourceLimits& limits,std::function<void(PayloadResult)> cb,quint64 generation,ClearScreen clear,QElapsedTimer sinceSelector){
 if(generation!=generation_){cb({{},{"cancelled",putgd::strings::platform::failure::capture_cancelled(),{}}});return;}
 Error error;if(!capture_.unchanged(target,error)){cb({{},error});return;}
 if(!capture_.cinnamonCompositor()){
  // The server has processed the selector's unmap, but a compositor presents
  // that later. Read the root only once its repaints over the selection settle.
  QGuiApplication::sync();
  QList<QRect> areas;
  for(const auto& frame:target.layout){const auto part=selection.intersected(frame.logicalRect);if(!part.isEmpty())areas.append(QRectF(QPointF(frame.nativeRect.topLeft())+(part.topLeft()-frame.logicalRect.topLeft())*frame.density,part.size()*frame.density).toAlignedRect());}
  if(!sinceSelector.isValid())sinceSelector.start();
  auto* settle=new X11CompositorSettle(areas,this);settles_.insert(settle);
  connect(settle,&X11CompositorSettle::settled,this,[this,settle,target,selection,limits,generation,sinceSelector,clear=std::move(clear),cb=std::move(cb)]()mutable{
   settles_.remove(settle);settle->deleteLater();
   if(generation!=generation_){cb({{},{"cancelled",putgd::strings::platform::failure::capture_cancelled(),{}}});return;}
   Error error;auto frames=capture_.frames(target,error);if(error){clear.reset();cb({{},error});return;}
   // A busy compositor is also quiet when it hasn't drawn yet, and the selector's outline is still on the screen (#54).
   if(target.action=="region"&&!sinceSelector.hasExpired(outlineLimitMs)&&outlineShown(frames,selection)){
    QTimer::singleShot(outlineRetryMs,this,[this,target,selection,limits,generation,sinceSelector,clear=std::move(clear),cb=std::move(cb)]()mutable{readSelected(target,selection,limits,std::move(cb),generation,std::move(clear),sinceSelector);});
    return;
   }
   clear.reset();
   compose(std::move(frames),selection,limits,std::move(cb));
  });
  settle->start();
  return;
 }
 // A root read can precede Muffin's presentation of the surface unmaps. Read
 // Cinnamon's freshly painted scene directly, using its native-coordinate API.
 QGuiApplication::sync();
 if(generation!=generation_){cb({{},{"cancelled",putgd::strings::platform::failure::capture_cancelled(),{}}});return;}
 auto* request=new CinnamonRegionCapture(target.layout,limits,this);regionCaptures_.insert(request);
 connect(request,&CinnamonRegionCapture::acquired,this,[this,request,target,selection,limits,generation,clear=std::move(clear),cb=std::move(cb)](QList<CaptureFrame> frames,Error error)mutable{
  regionCaptures_.remove(request);clear.reset();
  if(generation!=generation_){cb({{},{"cancelled",putgd::strings::platform::failure::capture_cancelled(),{}}});return;}
  if(error){cb({{},error});return;}
  if(!capture_.unchanged(target,error)){cb({{},error});return;}
  compose(std::move(frames),selection,limits,std::move(cb));
 });
 request->start();
}
void X11SourceAdapter::compose(QList<CaptureFrame> frames,QRectF selection,const ResourceLimits& limits,std::function<void(PayloadResult)> cb){
 const auto generation=generation_;auto result=std::make_shared<PayloadResult>();auto* worker=QThread::create([frames=std::move(frames),selection,limits,result]{result->payload.image=composeFrames(frames,selection,std::min(limits.imagePixels,limits.imageBytes/4),result->error);result->payload.kind="image";result->payload.mime="image/png";});workers_.append(worker);
 connect(worker,&QThread::finished,this,[this,worker,generation,result,cb=std::move(cb)]()mutable{workers_.removeOne(worker);worker->deleteLater();if(generation!=generation_)cb({{},{"cancelled",putgd::strings::platform::failure::capture_cancelled(),{}}});else cb(std::move(*result));});worker->start();
}
void X11SourceAdapter::cancelAcquisition(){if(countdown_)countdown_->cancel();++generation_;selectedGeneration_=0;selectedTarget_={};frozenFrames_.clear();if(overlay_)overlay_->cancel();const auto captures=std::move(regionCaptures_);regionCaptures_.clear();for(auto* request:captures)request->cancel();const auto settles=std::move(settles_);settles_.clear();for(auto* settle:settles)settle->cancel();}
void X11SourceAdapter::copy(const CopyPayload& payload,std::function<void(Error)> cb){clipboard_.copy(payload,std::move(cb));}
void X11SourceAdapter::bindShortcuts(const QHash<QString,QString>& shortcuts){shortcuts_.bind(shortcuts);}
}
