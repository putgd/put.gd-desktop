#pragma once
#include "core/Error.h"
#include <functional>

namespace putgd {
using JsonReply=std::function<void(Error,QJsonObject)>;
}
