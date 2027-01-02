#pragma once

#include "Settings.h"
#include <QDir>
#include "putgd/strings/core.h"
#include <QKeySequence>

namespace putgd::destinationkeys {

// Only the destination's fixed actions have slots. Desktop identities survive a
// rename or reorder and are never derived from display text or a list index.
inline QStringList captures() {
    return {"region", "regionencrypted", "window", "monitor", "desktop", "scroll", "edit"};
}
inline QString keyId(const QString& profileId, const QString& capture) {
    return "to_" + capture + "_" + QString::fromLatin1(profileId.toUtf8().toHex());
}
inline QString saveId() { return QStringLiteral("to_save_local"); }
// Keep the home directory out of the selector and desktop notifications.
inline QString folderLabel(const QString& path) {
    const auto home = QDir::homePath() + '/';
    const auto label = path.startsWith(home) ? path.mid(home.size()) : path;
    return label.size() <= 100 ? label : QStringLiteral("…/") + label.right(96);
}
inline QString action(const QString& id) {
    if (!id.startsWith("to_")) return id;
    const auto kind = id.section('_', 1, 1);
    return kind == "regionencrypted" || kind == "save" ? QStringLiteral("region") : kind;
}
inline bool encrypted(const QJsonObject& profile) {
    return profile["encrypt"].toObject().value("mode").toString("off") != "off";
}
inline QHash<QString, QString> assigned(const QJsonObject& doc) {
    QHash<QString, QString> out;
    for (const auto& item : doc["profiles"].toArray()) {
        const auto profile = item.toObject();
        const auto keys = profile["hotkeys"].toObject();
        for (auto it = keys.begin(); it != keys.end(); ++it)
            if (!it.value().toString().isEmpty())
                out.insert(keyId(profile["id"].toString(), it.key()), it.value().toString());
    }
    const auto save = doc["archive"].toObject().value("saveShortcut").toString();
    if (!save.isEmpty()) out.insert(saveId(), save);
    return out;
}

// Change only the accepted operation's snapshot. Keep its document and
// effective actions in sync for the journal, the editor and async workers.
inline bool route(Settings& snapshot, const QString& id, const QString& source) {
    if (!id.startsWith("to_") || action(id) != source) return false;
    const bool local = id == saveId();
    const auto profileId = QString::fromUtf8(QByteArray::fromHex(id.section('_', 2).toLatin1()));
    if (!local && (!snapshot.profiles.contains(profileId) ||
                   id != keyId(profileId, id.section('_', 1, 1)))) return false;
    auto doc = snapshot.document;
    auto actions = doc["actions"].toObject();
    auto target = actions[source].toObject();
    target["destination"] = local ? "local" : "upload";
    target["profileId"] = local ? QJsonValue(QJsonValue::Null) : QJsonValue(profileId);
    target["publicationMode"] = "default";
    actions[source] = target;
    doc["actions"] = actions;
    if (local) {
        auto archive = doc["archive"].toObject();
        archive["keepUploads"] = true;
        doc["archive"] = archive;
    }
    snapshot = Settings::fromValidated(doc);
    return true;
}
}
