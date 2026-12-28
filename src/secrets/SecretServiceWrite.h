#pragma once
#include <qt6keychain/keychain.h>
#include <functional>

namespace putgd {
// Writes the same entry format as QtKeychain's libsecret backend while handling
// cancelled Secret Service prompts that return an invalid result (#3974).
void writeSecretServiceEntry(QObject* context, const QString& name, const QByteArray& bytes,
                             std::function<void(QKeychain::Error, bool prompted)> done);
}
