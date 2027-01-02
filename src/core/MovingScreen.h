// Whether the screen a scrolling capture opens with keeps changing by itself
// over most of its area, as one filled by a playing video does (#3674). The
// tracker finds a page by what stayed the same, so it loses that screen, and
// scrolling back doesn't help. This tells such a loss from every other one.
#pragma once

#include "ScrollTracker.h"

#include <cstdint>
#include <vector>

namespace putgd::scroll {

class MovingScreen {
 public:
  // Every frame from the capture's first until the page has moved. A page that
  // scrolls too fast to follow changes everywhere too, but shows another picture
  // with each frame, and a video nearly the same one.
  // lost: the tracker has lost its place with this frame or before. Only a loss
  // that starts in the opening window uses the smaller box threshold, and any
  // pause or break after Lost ends the decision; later losses require a nearly
  // full-screen video (75% box, 20% changed tiles).
  void frame(const FrameView& frame, long long atMs, bool lost);
  // Holds from then on.
  bool seen() const { return verdict_ == Verdict::Moving; }
  bool undecided() const { return verdict_ == Verdict::Open; }

 private:
  enum class Verdict { Open, Moving, Unknown };
  Verdict verdict_ = Verdict::Open;
  // The brightness of every fourth pixel: this frame, the one before and the last look's.
  std::vector<uint8_t> now_, before_, look_;
  int width_ = 0, height_ = 0;
  long long lookedAt_ = 0, frameAt_ = 0;
  long long looks_ = 0, lostLooks_ = 0;
  // Active run of looks that found a large part of the screen changed, or nearly all of it.
  int large_ = 0, full_ = 0, quiet_ = 0, beats_ = 0;
  int changes_ = 0, alike_ = 0;  // frames during the run that changed, and those still like the one before
  bool lostEarly_ = false;       // true if Lost began within the opening window
};

}  // namespace putgd::scroll
