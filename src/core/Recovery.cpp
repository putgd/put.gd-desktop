#include "Recovery.h"
#include "putgd/strings/core.h"

namespace putgd {
Error recoveryError(const QString& code, const QString& reason, const QString& nextStep, QJsonObject details) {
    if (nextStep.isEmpty()) return {code, reason, details};
    details["recovery"] = QJsonObject{{"reason", reason}, {"nextStep", nextStep}};
    return {code, strings::core::error::with_recovery(reason, nextStep), details};
}
}
