#include "SourceAdapter.h"
#include "Settings.h"
#include "putgd/strings/core.h"

namespace putgd {
namespace texts=strings::core::source_adapter;
bool SourceAdapter::regionOnly(const QString& action) { return action=="pin"||action==Settings::textActionName()||action==Settings::imageCopyActionName()||Settings::screenTool(action); }
bool SourceAdapter::selectsRegion(const QString& action) { return action=="region"||action=="edit"||(regionOnly(action)&&!Settings::screenTool(action)); }
void SourceAdapter::placePin(const QJsonObject&,std::function<void(Error,QJsonObject)> done) {
 done({"pin_unsupported",strings::core::pins::unsupported(),{}},{});
}
void SourceAdapter::countdown(int,std::function<void(Error)> reply) { reply({"delay_unavailable",texts::delayed_capture_is_not_available(),{}}); }
Error SourceAdapter::lockedError() { return {"session_locked",texts::the_screen_was_locked_when(),{}}; }
Error SourceAdapter::noLastRegion() { return {"repeat_unavailable",texts::there_is_no_region_to(),{}}; }
Error SourceAdapter::lastRegionLayoutChanged() { return {"repeat_layout_changed",texts::the_monitor_layout_changed_since(),{}}; }
Error SourceAdapter::knownPermissionRefusal(const QJsonObject& capabilities,const QString& source) {
 const auto entry=capabilities.value(QLatin1String("capture")).toObject().value(source).toObject();
 if(entry.value(QLatin1String("available")).toBool(true)||entry.value(QLatin1String("code")).toString()!=QLatin1String("capture_permission"))return {};
 const auto message=entry.value(QLatin1String("error")).toString();
 return {QStringLiteral("capture_permission"),message.isEmpty()?texts::the_compositor_refuses_screen_capture():message,{}};
}
}
