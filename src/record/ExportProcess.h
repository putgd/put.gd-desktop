#pragma once
#include "ClipExporter.h"

namespace putgd::record {
// exportClip() in a process of its own: a second encode in one process can hang
// an AMD card, and the driver then ends that process (#4590). This way neither
// the recording nor its review goes with it. A process that ends without an
// answer is followed by one more, without the graphics card. Blocks the calling
// thread; a cancel ends the process and removes the unfinished file.
Error exportInProcess(const ExportRequest&, ExportResult&, const std::atomic_bool& cancelled, const std::function<void(double)>& progress = {},
                      const QString& program = QStringLiteral("/proc/self/exe"));
// The other side, `putgd-record --export -`: takes the request from stdin and
// writes one JSON object a line, {progress} as it goes and {result} or {error} last.
int serveExport();
QJsonObject resultJson(const ExportResult&);
}
