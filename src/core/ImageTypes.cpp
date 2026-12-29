#include "ImageTypes.h"
#include "core/StringsList.h"
#include "putgd/strings/core.h"
#include <utility>

namespace putgd::destinationrules {
QString typePhrase(const QStringList& acceptedTypes, bool start) {
    if (acceptedTypes.isEmpty()) return {};
    QStringList lower;
    for (const auto& type : acceptedTypes) lower.append(type.toLower());
    if (takesEveryImage(acceptedTypes)) return start ? putgd::strings::core::image_types::images_start() : putgd::strings::core::image_types::images();
    QStringList names;
    for (const auto& type : std::as_const(lower)) {
        const auto name = type == QLatin1String("png") || type == QLatin1String("apng") ? QStringLiteral("PNG")
                        : type == QLatin1String("jpg") || type == QLatin1String("jpeg") ? QStringLiteral("JPEG") : type.toUpper();
        if (!names.contains(name)) names.append(name);
    }
    // Format names are identities: the same at the start of a line.
    return putgd::strings::list(names, putgd::strings::Conjunction::And);
}

QString otherUploadsRecovery(const QString& name) {
    return putgd::strings::core::image_types::choose_where_other_uploads_go(name.left(120));
}
}
