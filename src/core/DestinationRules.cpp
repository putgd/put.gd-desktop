#include "DestinationRules.h"
#include "ByteSize.h"
#include "putgd/strings/core.h"

namespace putgd::destinationrules {
Error warning(const ProviderCapabilities& caps, const QString& fileName, qint64 bytes, bool estimated, const QString& label, const QString& file) {
    const auto typeProblem = caps.fileProblem(fileName, 0, label);
    if (typeProblem) return typeProblem;
    const auto limit = caps.maximumBytesFor(fileName);
    if (limit <= 0 || bytes <= limit) return {};
    const auto base = fileName.section('/', -1);
    const auto dot = base.lastIndexOf('.');
    const auto size = ByteSize::fileSummary(bytes);
    const auto sized = file.isEmpty() ? (estimated ? strings::core::destination_rules::file_may_be(size) : strings::core::destination_rules::file_is(size))
                                      : (estimated ? strings::core::destination_rules::subject_may_be(file, size) : strings::core::destination_rules::subject_is(file, size));
    const auto accepts = acceptsUpTo(label, limit != caps.maximumObjectBytes && dot > 0 ? base.mid(dot + 1).toLower() : QString(), limit);
    return {"destination_object_too_large", strings::core::destination_rules::sentences(sized, accepts),
            {{"bytes", double(bytes)}, {"maximumObjectBytes", double(limit)}, {"estimated", estimated}}};
}

Error encryptedPartProblem(const ProviderCapabilities& caps, EncryptedPart part, qint64 bytes, const QString& label, bool upTo) {
    const bool data = part == EncryptedPart::Data;
    const auto extension = data ? QStringLiteral("bin") : QStringLiteral("html");
    auto problem = caps.fileProblem(QStringLiteral("encrypted.") + extension, bytes, label);
    if (!problem) return problem;
    if (problem.code == "destination_type_unsupported")
        problem.message = data ? (label.isEmpty() ? strings::core::destination_rules::unnamed_refuses_bin() : strings::core::destination_rules::refuses_bin(label))
                               : (label.isEmpty() ? strings::core::destination_rules::unnamed_refuses_html() : strings::core::destination_rules::refuses_html(label));
    else if (problem.code == "destination_object_too_large") {
        const auto limit = qint64(problem.details.value("maximumObjectBytes").toDouble());
        const auto amount = ByteSize::fileSummary(bytes);
        const auto sent = data ? (upTo ? strings::core::destination_rules::data_up_to(amount) : strings::core::destination_rules::data_sized(amount))
                        : part == EncryptedPart::SplitPage ? strings::core::destination_rules::split_page_sized(amount)
                        : (upTo ? strings::core::destination_rules::page_up_to(amount) : strings::core::destination_rules::page_sized(amount));
        problem.message = strings::core::destination_rules::sentences(sent, acceptsUpTo(label, limit != caps.maximumObjectBytes ? extension : QString(), limit));
    }
    problem.details.insert("encrypted", true);
    return problem;
}
}
