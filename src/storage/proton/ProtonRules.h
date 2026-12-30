#pragma once
#include <QJsonObject>

namespace putgd::proton {
inline constexpr int maximumRequestTimeoutMs = 86400000;

inline QJsonObject defaults() {
 return {{"accountRootUid",""},{"folderUid",""},{"shareByDefault",true},{"linkExpirationDays",0},
  {"sharePasswordReference",QJsonValue::Null},{"requestTimeoutMs",120000}};
}
}
