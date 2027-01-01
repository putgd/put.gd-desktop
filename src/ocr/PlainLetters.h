#pragma once
#include "OcrImage.h"
#include <functional>

// PaddleOCR's one model for many languages sometimes reads a plain character of code, a path or a token as a sign or an
// accented letter of nearly the same shape: "x86_64" with a multiplication sign, a slashed zero as "ø" (#3812).
namespace putgd::ocr {
// Gives such a character back its plain one when the picture proves it. A screen draws a letter with the same pixels
// again and again, so a character is replaced only when its pixels are nearly those of a plain character read elsewhere
// on the page, twice for a sign and three times for a letter, at the same height on its line. The accent of a real "ü"
// is ink that no "u" has. Neither the word nor the model's confidence decides: both fail on real names (#3783).
// When `stopped` says so, the search ends and what was found by then stays. Returns how many characters changed.
// `comparisons` receives how often two drawings were compared, for tests.
int restorePlainLetters(QList<Word>& words,const GreyView& image,const std::function<bool()>& stopped={},int* comparisons=nullptr);
}
