#pragma once
#include <QByteArray>
#include <QIODevice>
#include <QImage>

namespace putgd::fastpng {

struct Options {
    // Zero RGB channels behind fully transparent pixels (alpha == 0) during
    // row extraction so no hidden colour survives in the encoded stream.
    bool scrubTransparentRgb = false;
    // Strip any attached ICC color profile (for example clipboard copy, which
    // emits raw pixels alone). When false, images with a valid non-sRGB color
    // space fall back to Qt's PNG writer so iCCP is preserved.
    bool stripColorProfile = false;
    // Strip text and ancillary metadata even when encoding falls back to Qt's
    // PNG writer (used by previews so source text chunks never leak into cache).
    bool stripTextMetadata = false;
    // Downconvert >8-bit-per-channel images to 8-bit (used by cached previews
    // so 16-bit sources stay compact and within preview::maxBytes).
    bool forceEightBit = false;
    // Optional zlib compression level (1..9). Default 0 keeps FastPng's
    // built-in fast level (1) so normal captures and editor exports are unchanged.
    int zlibLevel = 0;
    // Preserve PNG metadata (text keys, ICC color profile, custom DPI, offset)
    // by falling back to Qt's PNG writer whenever the image carries any; plain
    // untagged default-DPI images still take the fast path. Still honours
    // stripColorProfile and stripTextMetadata when set.
    bool preserveMetadata = false;
};

// Losslessly encodes `image` as an 8-bit PNG containing only IHDR, IDAT and
// IEND chunks (no text, EXIF, ICC or ancillary chunks; passes inspectSanitizedPng)
// for untagged/sRGB 8-bit images by default. Images with >8 bits per channel, a
// valid non-sRGB ICC color profile (unless stripped), or preserved metadata when
// `options.preserveMetadata` is true fall back to Qt's PNG writer. Sets
// `*outOfMemory` to true when failure was caused by memory exhaustion rather
// than I/O or codec failure.
bool write(QIODevice& device, const QImage& image, Options options = {}, bool* outOfMemory = nullptr);
QByteArray encode(const QImage& image, Options options = {}, bool* outOfMemory = nullptr);

// Test hook: overrides the parallel deflate worker cap (0 restores automatic
// detection capped at 4 threads; positive values clamp to 1..4).
void setMaxThreadsForTesting(int maxThreads);

}  // namespace putgd::fastpng
