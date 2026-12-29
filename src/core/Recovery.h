#pragma once
#include "core/Error.h"

namespace putgd {
// Keep the normal Error.message for clients and inspectors. History can show just
// the reason beside a recovery button, even after the operation crosses a worker
// boundary or is read back from disk.
Error recoveryError(const QString& code, const QString& reason, const QString& nextStep,
                    QJsonObject details = {});
}
