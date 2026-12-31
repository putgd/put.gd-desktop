#pragma once
#include <QMap>
#include <QString>
#include <functional>
class QObject;
namespace putgd {
// Whether the desktop's default keyring says it is locked. A read-only question: it never starts
// a keyring and never opens an unlock prompt. False when there is no keyring to ask.
bool defaultKeyringLocked();
// Whether the keyring that holds put.gd's own logins is locked: on KDE that is KWallet's, also where another one is the desktop's default.
bool loginKeyringLocked();
// Whether storing a login makes the desktop ask for a password first, where QtKeychain uses Secret Service
// rather than KWallet: the default keyring is locked, or there is none yet and a new one needs a password.
// For use right before a store only: it starts a keyring service that isn't running yet.
bool secretServiceAsksForWrite();
enum class KeyringUnlock { Unlocked, Dismissed, Skipped };
// Asynchronously unlocks a locked Secret Service default collection when SearchItems hides entryName (oo7, #3969).
void unlockDefaultKeyring(QObject* parent, const QString& entryName, std::function<void(KeyringUnlock)> done);
// The same fallback for a Secret Service client with its own search attributes.
void unlockDefaultKeyring(QObject* parent, const QMap<QString, QString>& attributes, std::function<void(KeyringUnlock)> done);
}
