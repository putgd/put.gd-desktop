#pragma once
#include <QtGlobal>

namespace putgd {
struct ResourceLimits {
    // "No limit" for the artifact byte limits: put.gd applies none of its own up
    // to the configuration's 1 TiB ceiling; free disk space and the destination's
    // maximum object size still apply at import.
    static constexpr qint64 unlimitedBytes = 1099511627776LL;
    int maxFiles = 100;
    int pendingOperations = 8;
    // Files transferring at once across every operation (#28); a multipart file uses one.
    int concurrentUploads = 3;
    qint64 maxFileBytes = 2147483648LL;
    qint64 maxBatchBytes = 2147483648LL;
    qint64 pendingArtifactBytes = 2147483648LL;
    qint64 pendingImageBytes = 67108864LL;
    qint64 clipboardTextBytes = 16777216LL;
    qint64 imagePixels = 100000000LL;
    qint64 imageBytes = 536870912LL;
    // Animated GIF/WebP exports: retained duration and output long edge.
    qint64 recordingAnimationSeconds = 60;
    int recordingAnimationEdge = 1280;
};
}
