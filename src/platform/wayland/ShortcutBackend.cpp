#include "ShortcutBackend.h"
#include "putgd/strings/platform.h"

namespace putgd {
void ShortcutBackend::restoreShortcut(const QString&,std::function<void(Error)> reply) {
 if(reply)reply({"unsupported",putgd::strings::platform::shortcut_backend::desktop_does_not_support_restoring(),{}});
}
}
