#pragma once
#include <QByteArray>
#include <QIODevice>
#include <QImage>

namespace putgd::fastpng {

struct Options {
    // Zero RGB channels behind fully transparent pixels (alpha == 0) during
    // row extraction so no hidden colour survives in the encoded stream.
    bool scrubTransparentRgb = false;
};

// Losslessly encodes `image` as an 8-bit PNG containing only IHDR, IDAT and
// IEND chunks (no text, EXIF, ICC or ancillary chunks; passes inspectSanitizedPng).
// Uses zlib directly, so it adds no library dependency and never loads Qt's
// image-format plugins.
bool write(QIODevice& device, const QImage& image, Options options = {});
QByteArray encode(const QImage& image, Options options = {});

}  // namespace putgd::fastpng
