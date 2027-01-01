#pragma once
#include <QString>
#include <QStringList>
namespace putgd::destinationrules {
// Every image type put.gd knows: what an uploader set to take Images only takes (HttpUploaderProvider),
// and what "images" means where a destination's accepted types are named (FileUploads::typePhrase).
// Qt Core only, so the core-only provider rules can use it.
inline QStringList imageTypes() {
    return {QStringLiteral("png"), QStringLiteral("apng"), QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("gif"), QStringLiteral("webp"),
            QStringLiteral("avif"), QStringLiteral("bmp"), QStringLiteral("tif"), QStringLiteral("tiff"), QStringLiteral("heic"), QStringLiteral("heif"),
            QStringLiteral("jxl"), QStringLiteral("ico"), QStringLiteral("svg")};
}
// Whether accepted types (any case) hold every image type put.gd knows: an uploader set to Images only.
// Code decides on this, never on typePhrase's words.
inline bool takesEveryImage(const QStringList& acceptedTypes) {
    if (acceptedTypes.isEmpty()) return false;
    for (const auto& type : imageTypes())
        if (!acceptedTypes.contains(type, Qt::CaseInsensitive)) return false;
    return true;
}
// The type phrase T for a destination that takes only some types, from its accepted types: png and apng
// read "PNG", jpg and jpeg "JPEG" ("PNG, JPEG and GIF" for Imgur), and "images" when every image type
// put.gd knows is accepted (an uploader set to Images only). Empty for no list. The resident's notices
// (FileUploads) and Settings' Other uploads card both say it, so it lives here.
// start: the phrase begins a line or sentence ("Images only"), else it sits inside one ("takes images").
QString typePhrase(const QStringList& acceptedTypes, bool start = false);
// R, the recovery sentence: "Choose where other uploads go in Destinations → Imgur, then upload again."
QString otherUploadsRecovery(const QString& name);
}
