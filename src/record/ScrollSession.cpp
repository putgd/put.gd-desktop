#include "ScrollSession.h"
#include <algorithm>
#include <climits>
#include <cstdint>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <utility>
#include "putgd/strings/record.h"

namespace putgd::record {
using scroll::FrameView;
using scroll::TrackerHint;
using scroll::TrackResult;
using scroll::TrackState;
using scroll::TrackStatus;

const char* toString(Driver d) { return d == Driver::Putgd ? "putgd" : "user"; }
const char* toString(HandBack h) {
    switch (h) {
        case HandBack::None: return "";
        case HandBack::Pointer: return "pointer";
        case HandBack::PointerUnavailable: return "pointer_unavailable";
        case HandBack::Scrolled: return "scrolled";
        case HandBack::Lost: return "lost";
        case HandBack::NoMovement: return "no_movement";
    }
    return "";
}
const char* toString(SessionState s) {
    switch (s) {
        case SessionState::Waiting: return "waiting";
        case SessionState::Following: return "following";
        case SessionState::Lost: return "lost";
        case SessionState::ScrollingToTop: return "scrollingToTop";
        case SessionState::AutoScrolling: return "autoScrolling";
        case SessionState::Paused: return "paused";
    }
    return "?";
}
const char* toString(SessionEnd e) {
    switch (e) {
        case SessionEnd::Finished: return "Finished";
        case SessionEnd::Idle: return "Idle";
        case SessionEnd::Forgotten: return "Forgotten";
        case SessionEnd::CanvasFailed: return "CanvasFailed";
        case SessionEnd::PageEnd: return "PageEnd";
        case SessionEnd::Capped: return "Capped";
        case SessionEnd::Discarded: return "Discarded";
        case SessionEnd::NoFrames: return "NoFrames";
        case SessionEnd::SourceLost: return "SourceLost";
        case SessionEnd::FrameSizeChanged: return "FrameSizeChanged";
        case SessionEnd::InjectorFailed: return "InjectorFailed";
        case SessionEnd::NotReady: return "NotReady";
    }
    return "?";
}

namespace {
constexpr int kToTopBands = 16;
// Per row and horizontal band of a frame, a hash of its middle columns (the
// sides hold scrollbars): the way to the top compares pictures with it, since
// the tracker does not see those frames. Horizontal banding lets an in-place
// playing video be separated from static UI/content on the same row (#2510).
void digestRows(const FrameView& f, std::vector<uint64_t>& out) {
    const int h = std::max(0, f.height);
    out.resize(size_t(h) * kToTopBands);
    const int lo = f.width / 25, hi = std::max(lo + 1, f.width - lo);
    const int span = hi - lo;
    for (int y = 0; y < h; ++y) {
        const uint8_t* row = f.row(y);
        uint64_t* dst = &out[size_t(y) * kToTopBands];
        for (int b = 0; b < kToTopBands; ++b) {
            const int x0 = lo + b * span / kToTopBands;
            const int x1 = lo + (b + 1) * span / kToTopBands;
            uint64_t hval = 1469598103934665603ull;
            for (int x = x0; x < x1; x += 2) {
                uint32_t v;
                std::memcpy(&v, row + size_t(x) * 4, 4);
                hval = (hval ^ (v & 0xFFFFFFu)) * 1099511628211ull;
            }
            dst[b] = hval;
        }
    }
}
// Rows that differ outside any bands observed animating in place; a caret or a
// cursor blink is a row or two.
int differingRows(const std::vector<uint64_t>& a, const std::vector<uint64_t>& b,
                  const std::vector<uint8_t>* anim = nullptr) {
    if (a.size() != b.size() || a.size() % kToTopBands != 0) return INT_MAX;
    const size_t rows = a.size() / kToTopBands;
    const bool useAnim = anim && anim->size() == a.size();
    int n = 0;
    for (size_t y = 0; y < rows; ++y) {
        const size_t base = y * kToTopBands;
        bool diff = false;
        for (int k = 0; k < kToTopBands; ++k) {
            if (useAnim && (*anim)[base + size_t(k)]) continue;
            if (a[base + size_t(k)] != b[base + size_t(k)]) { diff = true; break; }
        }
        n += diff;
    }
    return n;
}
struct MarginStepMeasure { int totalDiff = 0, oppDiff = 0, oppTextured = 0; };
// Measure step 1 from a side margin: total differing rows, differing rows in the
// opposite 10 bands ([bandLo, bandHi)), and distinct stationary textured rows in
// their middle 60% (ignoring blank space and repeating grids, #4556, #4650, #4782).
MarginStepMeasure measureMarginStep(const std::vector<uint64_t>& cur, const std::vector<uint64_t>& base, int bandLo, int bandHi) {
    if (cur.size() != base.size() || cur.size() % kToTopBands != 0) return {INT_MAX, INT_MAX, 0};
    const size_t rows = cur.size() / kToTopBands, yLo = rows / 5, yHi = rows - rows / 5;
    MarginStepMeasure m;
    std::vector<uint64_t> patterns;
    for (size_t y = 0; y < rows; ++y) {
        const size_t row = y * kToTopBands;
        bool any = false, opp = false, tex = false;
        uint64_t rh = 1469598103934665603ull;
        for (int b = 0; b < kToTopBands; ++b) {
            const bool d = cur[row + size_t(b)] != base[row + size_t(b)];
            any |= d;
            if (b >= bandLo && b < bandHi) {
                opp |= d;
                rh = (rh ^ base[row + size_t(b)]) * 1099511628211ull;
                tex |= y > 0 && y >= yLo && y < yHi && !d && base[row + size_t(b)] != base[(y - 1) * kToTopBands + size_t(b)];
            }
        }
        m.totalDiff += any;
        m.oppDiff += opp;
        if (!opp && tex) patterns.push_back(rh);
    }
    std::sort(patterns.begin(), patterns.end());
    m.oppTextured = int(std::unique(patterns.begin(), patterns.end()) - patterns.begin());
    return m;
}
// Rows where at least one band settled to a new static picture (cur == prev &&
// cur != check) (#2510).
int settledChangedRows(const std::vector<uint64_t>& cur, const std::vector<uint64_t>& prev,
                       const std::vector<uint64_t>& check) {
    if (cur.size() != prev.size() || cur.size() != check.size() || cur.size() % kToTopBands != 0) return INT_MAX;
    const size_t rows = cur.size() / kToTopBands;
    int settled = 0;
    for (size_t y = 0; y < rows; ++y) {
        const size_t base = y * kToTopBands;
        bool rowSettled = false;
        for (int b = 0; b < kToTopBands; ++b) {
            const uint64_t c = cur[base + size_t(b)], p = prev[base + size_t(b)], k = check[base + size_t(b)];
            if (c == p && c != k) { rowSettled = true; break; }
        }
        settled += rowSettled;
    }
    return settled;
}
// Returns the dominant nonzero vertical offset `dy` (such that `cur[y]`
// matches `prev[y + dy]`) when changing vertically-textured bands prove
// coherent vertical scrolling rather than stationary in-place animation, or 0
// otherwise (#2510).
int findVerticalShift(const std::vector<uint64_t>& cur, const std::vector<uint64_t>& prev) {
    if (cur.size() != prev.size() || cur.size() % kToTopBands != 0) return 0;
    const int rows = int(cur.size() / kToTopBands);
    if (rows < 16) return 0;
    std::unordered_map<uint64_t, int> prevPos;
    prevPos.reserve(size_t(rows) * 4);
    std::unordered_map<int, int> dyCounts;
    int changedTex = 0;
    for (int b = 0; b < kToTopBands; ++b) {
        prevPos.clear();
        for (int y = 1; y < rows; ++y) {
            const uint64_t pv = prev[size_t(y) * kToTopBands + size_t(b)];
            if (pv == prev[size_t(y - 1) * kToTopBands + size_t(b)]) continue;  // skip flat runs
            prevPos.emplace(pv, y);
        }
        for (int y = 1; y < rows; ++y) {
            const uint64_t cv = cur[size_t(y) * kToTopBands + size_t(b)];
            if (cv == prev[size_t(y) * kToTopBands + size_t(b)]) continue;
            if (cv == cur[size_t(y - 1) * kToTopBands + size_t(b)]) continue;
            ++changedTex;
            const auto it = prevPos.find(cv);
            if (it != prevPos.end() && it->second != y) ++dyCounts[it->second - y];
        }
    }
    if (changedTex < 16) return 0;
    int best = 0, bestDy = 0;
    for (const auto& [dy, count] : dyCounts) {
        if (count > best) { best = count; bestDy = dy; }
    }
    return (best >= 64 || (best >= 16 && best * 4 >= changedTex)) ? bestDy : 0;
}
bool looksLikeVerticalScroll(const std::vector<uint64_t>& cur, const std::vector<uint64_t>& prev) {
    return findVerticalShift(cur, prev) != 0;
}
// True when no masked column is blinded: every band column `b` containing any
// masked animated row must independently retain at least `minPerCol` unmasked
// vertically-textured unchanged interior rows in [max(H/8, firstMasked[b]), 7*H/8),
// AND every contiguous run of masked columns must retain at least `minRows`
// distinct qualifying interior rows. Unproved rows above the mask are always
// excluded regardless of where the mask starts, and once upward steps have
// moved the page (`movedBands != nullptr`), only bands whose current content
// arrived via a nonzero vertical page shift and was not subsequently
// overwritten count as evidence (#2510).
bool everyMaskedColHasEvidence(const std::vector<uint64_t>& cur, const std::vector<uint64_t>& base,
                               const std::vector<uint8_t>& mask, int minRows,
                               const std::vector<uint8_t>* movedBands = nullptr) {
    if (cur.size() != base.size() || cur.size() != mask.size() || cur.size() % kToTopBands != 0) return false;
    if (movedBands && movedBands->size() != cur.size()) return false;
    const size_t rows = cur.size() / kToTopBands;
    if (rows < 8) return false;
    bool colMasked[kToTopBands] = {};
    size_t firstMasked[kToTopBands];
    for (int b = 0; b < kToTopBands; ++b) firstMasked[b] = rows;
    bool anyCol = false;
    for (size_t y = 0; y < rows; ++y) {
        const size_t row = y * kToTopBands;
        for (int b = 0; b < kToTopBands; ++b)
            if (mask[row + size_t(b)]) {
                if (!colMasked[b]) firstMasked[b] = y;
                colMasked[b] = true;
                anyCol = true;
            }
    }
    if (!anyCol) return false;
    const size_t yLo = std::max<size_t>(1, rows / 8);
    const size_t yHi = rows - rows / 8;
    const int minPerCol = std::max(1, std::min(minRows, 6));
    const auto eligible = [&](size_t y, int b) {
        if (y < std::max(yLo, firstMasked[b])) return false;
        const size_t idx = y * kToTopBands + size_t(b);
        if (mask[idx]) return false;
        if (movedBands && !(*movedBands)[idx]) return false;
        const uint64_t c = cur[idx];
        return c == base[idx] && c != cur[(y - 1) * kToTopBands + size_t(b)];
    };
    for (int b = 0; b < kToTopBands; ++b) {
        if (!colMasked[b]) continue;
        int colEv = 0;
        for (size_t y = std::max(yLo, firstMasked[b]); y < yHi; ++y) colEv += eligible(y, b);
        if (colEv < minPerCol) return false;
    }
    for (int b0 = 0; b0 < kToTopBands;) {
        if (!colMasked[b0]) { ++b0; continue; }
        int b1 = b0;
        while (b1 < kToTopBands && colMasked[b1]) ++b1;
        int runEv = 0;
        for (size_t y = yLo; y < yHi; ++y) {
            bool ok = false;
            for (int b = b0; b < b1; ++b) {
                if (eligible(y, b)) { ok = true; break; }
            }
            runEv += ok;
        }
        if (runEv < minRows) return false;
        b0 = b1;
    }
    return true;
}
constexpr int samePictureRows = 2;
constexpr int proofRounds = 3;  // of a page that does not answer, before auto-scroll hands it back
}

ScrollSession::ScrollSession(RunInjector& injector, RunFrames& source, RunClock& clock, SessionCanvas& canvas, SessionOptions opts)
    : injector_(injector), source_(source), clock_(clock), canvas_(canvas), opts_(std::move(opts)),
      tracker_(std::make_unique<scroll::ScrollTracker>(canvas_, opts_.tracker)), away_(opts_.away) {
    if (!opts_.excluded.empty()) tracker_->setExcluded(opts_.excluded);
}
ScrollSession::~ScrollSession() = default;

RunPoint ScrollSession::parkPoint(int position, int width, int height) {
    if (position == 1) return {std::max(0, width - std::max(12, width / 8)), height / 3};
    if (position == 2) return {width / 2, 2 * height / 3};
    return {width / 2, height / 3};
}
// The point just inside the edge the pointer rests beyond, level with it: the
// way into the rectangle stays short (on Plasma a pointer that goes back and
// forth over more than a hundred pixels several times a second is one its
// user shakes to find, and KWin blows it up). At a side edge it is in the
// page's margin: a box that scrolls by itself (a log in a forum topic) often
// begins about 10 px from there, and further in it took the wheel (#4583).
RunPoint ScrollSession::entryPoint(RunPoint away, int edgeInset, int entryInset, int width, int height) {
    const int inset = std::min({entryInset, width / 2, height / 2}), side = std::min(edgeInset, inset);
    const int right = std::max(inset, width - 1 - inset);
    const int x = away.x <= inset ? side : away.x >= right ? std::max(side, width - 1 - side) : away.x;
    return {x, std::clamp(away.y, inset, std::max(inset, height - 1 - inset))};
}
// The other margin, level with an entry point in one of them.
std::optional<RunPoint> ScrollSession::otherMargin(RunPoint entry, int edgeInset, int width) {
    if (width < 4 * edgeInset || (entry.x != edgeInset && entry.x != width - 1 - edgeInset)) return std::nullopt;
    return RunPoint{width - 1 - entry.x, entry.y};
}
// Side-margin start when the pointer rests inside the captured area (whole screen / bar inside, #4556).
// Starts on the right margin so left-edge docks and navigation sidebars (docs, mail, chat, file managers)
// are not wheeled, and visits stay close to the bottom-right capture bar.
std::optional<RunPoint> ScrollSession::insideMarginPoint(int lo, int hi, int inset, int height) {
    if (inset <= 0 || hi - lo < 4 * inset) return std::nullopt;
    return RunPoint{hi - 1 - inset, height / 3};
}
std::optional<RunPoint> ScrollSession::otherInsideMargin(RunPoint entry, int lo, int hi, int inset) {
    if (inset <= 0 || hi - lo < 4 * inset || (entry.x != lo + inset && entry.x != hi - 1 - inset)) return std::nullopt;
    return RunPoint{lo + hi - 1 - entry.x, entry.y};
}
std::vector<RunPoint> ScrollSession::wheelPoints(int width, int height) const {
    std::vector<RunPoint> points;
    // Not over the bar inside the region: its rows are left out of the wheel's places.
    const int rows = !opts_.excluded.empty() && opts_.excluded.y > height / 4 ? std::min(opts_.excluded.y, height) : height;
    const bool outside = away_ && (away_->x < 0 || away_->y < 0 || away_->x >= width || away_->y >= height);
    std::optional<RunPoint> other;
    if (outside) {
        points.push_back(entryPoint(*away_, opts_.edgeInset, opts_.entryInset, width, rows));
        other = otherMargin(points.front(), opts_.edgeInset, width);
    } else if (opts_.insideMarginLo >= 0 && opts_.insideMarginHi <= width) {
        if (const auto m = insideMarginPoint(opts_.insideMarginLo, opts_.insideMarginHi, opts_.insideEdgeInset, rows)) {
            points.push_back(*m);
            other = otherInsideMargin(*m, opts_.insideMarginLo, opts_.insideMarginHi, opts_.insideEdgeInset);
        }
    }
    for (int position = 0; position < 3; ++position) points.push_back(parkPoint(position, width, rows));
    if (other) points.push_back(*other);
    return points;
}
int ScrollSession::centreIndex() const {
    // wheelPoints: the entry/margin point first when present, then parkPoint(0).
    return int(wheelPoints(frameW_, frameRowsFull()).size()) > 3 ? 1 : 0;
}
int ScrollSession::otherMarginIndex() const {
    const int last = int(wheelPoints(frameW_, frameRowsFull()).size()) - 1;
    return last > centreIndex() + 2 ? last : -1;
}
bool ScrollSession::inMargin() const {
    const int other = otherMarginIndex();
    return other >= 0 && (wheelAt_ == 0 || wheelAt_ == other);
}
bool ScrollSession::startedInInsideMargin() const {
    const int rows = frameRowsFull();
    const bool outside = away_ && (away_->x < 0 || away_->y < 0 || away_->x >= frameW_ || away_->y >= rows);
    return !outside && otherMarginIndex() >= 0;
}
// Whether what the last steps left unmoved is no whole number of notches: the
// page came to its end on the way. A part of the page that took the wheel takes
// whole ones. A notch measured a little off adds up over a step of many.
bool ScrollSession::endedOnTheWay() const {
    const double notch = stats_.pxPerNotch;
    return notch > 0 && owed_ > 0 && std::abs(owed_ - notch * std::round(owed_ / notch)) > std::max({4.0, 0.05 * notch, 0.015 * asked_});
}
RunPoint ScrollSession::wheelPoint() const {
    const auto points = wheelPoints(frameW_, frameRowsFull());
    return points[size_t(std::clamp(wheelAt_, 0, int(points.size()) - 1))];
}

SessionEnd ScrollSession::run(const std::atomic<bool>& stop, const std::atomic<bool>& discard) {
    stop_ = &stop;
    discard_ = &discard;
    start_ = clock_.nowMs();
    lastActivity_ = start_;
    if (opts_.activity) seenActivity_ = opts_.activity();
    // An Auto-scroll asked for before the loop began (the request is read
    // here once) is acted on, not taken as already applied (CodeRabbit on #1528).
    bool autoAtStart = opts_.autoScroll;
    if (opts_.request) {
        const auto [serial, on] = opts_.request();
        seenSerial_ = serial;
        autoAtStart = on;
    }
    const auto done = [&](SessionEnd end) {
        stats_.elapsedMs = clock_.nowMs() - start_;
        if (end != SessionEnd::Discarded) {
            if (holdingStep_) releaseHeld(false);
            tracker_->clearHeld();
            std::vector<uint8_t>{}.swap(holdPixels_);
            if (landing_) beginImage();
            // At the end of the page and at the cap the image is all there is.
            finishTracker(end != SessionEnd::PageEnd && end != SessionEnd::Capped);
        }
        return end;
    };
    std::optional<RunFrame> first;
    while (!first && !stopping() && !source_.lost() && clock_.nowMs() - start_ < opts_.firstFrameTimeoutMs) first = source_.nextFrame(100);
    if (!first) {
        stats_.elapsedMs = clock_.nowMs() - start_;
        if (discard.load()) return SessionEnd::Discarded;
        if (stop.load()) return SessionEnd::Finished;
        return source_.lost() ? SessionEnd::SourceLost : SessionEnd::NoFrames;
    }
    // Auto-scroll from the start: the pointer goes to its rest before the
    // first frame is taken into the image, as the published nightly did. A
    // desktop that paints the pointer into every frame (Hyprland) put the
    // arrow where the person had left it into the image's first screen, and
    // a hover under it shows too (#1515's acceptance). The person scrolling
    // themselves keeps the pointer: it is never moved for them.
    if (autoAtStart && opts_.pointer) {
        startAuto();
        if (auto_ && away_ && !stopping() && !pausedNow() && injector_.movePointer(away_->x, away_->y)) {
            // Only a frame from after the move: one already waiting in the
            // stream still shows the pointer where it was (the Omarchy guest
            // sends 3 to 4 frames a second, so one nearly always waits).
            // `first` stays the newest frame the source returned: an older
            // one's pixels belong to the stream again once another is taken.
            const int64_t from = clock_.nowMs() + std::max(opts_.pointerSettleMs, 100), until = from + 500;
            bool moved = false;
            while (!moved && !stopping() && !source_.lost() && clock_.nowMs() < until)
                if (auto frame = source_.nextFrame(int(until - clock_.nowMs()))) {
                    first = frame;
                    moved = frame->timestampMs >= from;
                }
            // A stream that sends only changes may have nothing new: the screen as it is.
            if (!moved && !stopping() && !source_.lost())
                if (auto fresh = source_.freshFrame(opts_.freshAtDoneMs > 0 ? opts_.freshAtDoneMs : 1500)) first = fresh;
        }
    }
    feed(*first);
    if (autoAtStart && !auto_ && !stopping() && pausedBy_ == HandBack::None) startAuto();
    progress(true);
    for (;;) {
        if (discard.load()) return done(SessionEnd::Discarded);
        if (stop.load()) {
            // Done on the way to the top: the image is the screen as it is now,
            // from a fresh frame as at every other end; the last one the
            // stream sent only if none comes (CodeRabbit on #1536).
            takeScreenAtDone();
            if (phase_ == Phase::ToTop) {
                endToTop(false, putgd::strings::record::scroll_session::the_capture_was_finished_on().toStdString());
            }
            return done(SessionEnd::Finished);
        }
        applyRequests();
        if (auto_ && pausedNow()) handBack(HandBack::Pointer);
        if (landing_) landingTick();
        if (auto_ && !landing_) {
            if (phase_ == Phase::ToTop) toTopTick();
            else autoTick();
        } else if (!auto_ && pausedBy_ == HandBack::Pointer) {
            injector_.held();
        }
        if (failed_) return done(SessionEnd::InjectorFailed);
        if (notReady_) return done(SessionEnd::NotReady);
        if (sizeChanged_) return done(SessionEnd::FrameSizeChanged);
        if (capped_) return done(SessionEnd::Capped);
        if (pageEnd_) return done(SessionEnd::PageEnd);
        // For a second after the mouse took the wheel back the loop comes
        // round every 10 ms: the one correction of a pointer moved from under
        // the hand goes out from injector_.held() (#1514).
        const bool correcting = !auto_ && pausedBy_ == HandBack::Pointer && clock_.nowMs() - handBackAt_ < 1000;
        if (auto frame = source_.nextFrame(auto_ ? 15 : correcting ? 10 : 40)) feed(*frame);
        else if (source_.lost()) return done(SessionEnd::SourceLost);
        else expireSkips(clock_.nowMs());
        // Nothing more can be written: the capture ends here, with a reason.
        if (canvas_.failed()) return done(SessionEnd::CanvasFailed);
        if (sizeChanged_) return done(SessionEnd::FrameSizeChanged);
        if (capped_) return done(SessionEnd::Capped);
        // The idle bound. A capture in which nothing ever moved (no placed
        // frame moved, by the user or by auto-scroll, over the whole session;
        // the way to the top is not the image's movement) was forgotten: its
        // one screen is not saved, uploaded or put in History.
        if (clock_.nowMs() - lastActivity_ >= opts_.idleLimitMs) placeWaiting();
        if (clock_.nowMs() - lastActivity_ >= opts_.idleLimitMs) return done(stats_.movedByUser + stats_.movedByPutgd == 0 ? SessionEnd::Forgotten : SessionEnd::Idle);
        progress();
    }
}

// Done: the screen as it is now, not only what the stream last sent. KWin's
// region stream once sent 92 frames identical to the pixel while Chrome went
// on scrolling for 220 px (#1534's live runs), and a person's Done then
// missed those rows; a fresh frame (the stream linked again, or the next grab)
// brings them.
void ScrollSession::takeScreenAtDone() {
    if (holdingStep_) releaseHeld(false);
    tracker_->clearHeld();
    std::vector<uint8_t>{}.swap(holdPixels_);
    const bool toTop = phase_ == Phase::ToTop || landing_;
    if (phase_ == Phase::Prove) phase_ = Phase::Settle, afterProof_ = true;  // the image takes this frame
    if (opts_.freshAtDoneMs <= 0 || source_.lost() || (!toTop && tracker_->totals().placed == 0)) return;
    // Done can interrupt the return with the pointer still over the page.
    // Keep queued visit frames out. Only the new grab can bypass the blind
    // interval, with the pointer confirmed outside on both sides of it.
    const bool check = opts_.pointerOffPage && blindUntil_ >= clock_.nowMs();
    if (check && !opts_.pointerOffPage()) return;
    const long long before = tracker_->height();
    auto fresh = source_.freshFrame(opts_.freshAtDoneMs);
    if (!fresh || (check && !opts_.pointerOffPage())) return;
    if (check) blindUntil_ = -1;
    const int given = framesSinceStep_;
    feed(*fresh);
    placeWaiting();
    if (toTop) return;
    stats_.rowsAtDone = tracker_->height() - before;
    if (framesSinceStep_ != given) screen_ = fresh->view;  // feed() passed it on
}

// Whether the image ends where the page is now (#3995). Not after a step up of
// auto-scroll's own: the rows it took out of sight were not scrolled past.
bool ScrollSession::endsHere() const {
    return !ownBack_;
}

// Auto-scroll has turned the wheel.
void ScrollSession::sentOwn(int notches) {
    if (notches < 0 && (phase_ == Phase::Recover || phase_ == Phase::Prove)) ownBack_ = true;
    ownDown_ = notches > 0;
    if (phase_ == Phase::ToTop) return;
    checkOwnWay();
    // The tracker sees nothing of the proof: compared anew from the first step after it.
    if (phase_ == Phase::Prove) { ownWay_.anew = true; return; }
    if (std::exchange(ownWay_.anew, false)) compareFromHere();
    ownWay_.step = notches;
    ownWay_.from = ownWay_.position;
    ownWay_.unplaced = false;
    ownWay_.fromRest = ownWay_.still;
    ownWay_.turned += notches;
    ownWay_.most = std::max(ownWay_.most, ownWay_.turned);
    ownWay_.least = std::min(ownWay_.least, ownWay_.turned);
}

// The wheel's last step is over. Where rows look alike, a tracker that lost the
// page can find it whole rows off, and the rows in between are missing (#4624:
// Dolphin's list, 10 rows, without a word). The wheel tells: between two steps
// of a whole distance the page went as far as the notches say. Further up than
// that it may also be because the page had ended and the wheel ran on. Then it
// ends just there: one that goes on lost rows.
void ScrollSession::checkOwnWay() {
    constexpr int slack = 10;  // less than any row of text is high
    OwnWay& way = ownWay_;
    if (way.end && way.furthest > *way.end + slack) way.wrong = true;
    const int step = std::exchange(way.step, 0);
    // Steps that run into each other say nothing one by one: only those from rest to rest count.
    if (!step || way.unplaced || !way.fromRest || !way.still) return;
    const double sample = double(way.position - way.from) / step, before = std::exchange(way.sample, sample);
    if (sample * std::abs(step) < -slack) way.lost = true;  // against the wheel: found in a wrong place without a frame skipped
    if (way.notch <= 0 || sample <= 0 || std::abs(sample - way.notch) * std::abs(step) > 4) {
        // Twice the same in a row: the page's own distance, or a new one, with which the way so far can't be compared.
        const bool agreed = std::min(sample, before) > slack && std::abs(sample - before) <= 1, first = way.notch <= 0;
        if (agreed) way.notch = (sample + before) / 2;
        const double owed = agreed ? 0 : way.owed + step * way.notch - double(way.position - way.from);
        if (!first && (agreed || !way.lost)) compareFromHere(), way.owed = owed;
        if (!first || !agreed) return;
    }
    const double off = double(way.position - way.base) - double(way.turned - way.baseTurned) * way.notch;
    const double tolerance = slack + double(way.most - way.least) / 2;  // a notch may be measured half a pixel off
    // Whole notches are turns of the wheel the page never got, and no rows lost: a menu or a dialog over it took them.
    const auto whole = [&](double px) { return std::abs(px - std::round(px / way.notch) * way.notch) <= tolerance; };
    const bool stray = way.lost && !whole(off) && !whole(off - way.owed);
    if (stray && off < 0) {
        const long long end = std::llround(double(way.base) + double(way.most - way.baseTurned) * way.notch + off);
        way.end = std::min(end, way.end.value_or(end));
    }
    // Further down: unless the page's top stopped the wheel's way up.
    if (stray && off > 0 && double(way.base) + double(way.least - way.baseTurned) * way.notch > 0) way.wrong = true;
    if (way.end && way.furthest > *way.end + slack) way.wrong = true;
    compareFromHere();
}

void ScrollSession::compareFromHere() {
    ownWay_.base = ownWay_.position;
    ownWay_.baseTurned = ownWay_.most = ownWay_.least = ownWay_.turned;
    ownWay_.lost = false;
    ownWay_.owed = 0;
}

// The step up is made good once a step down has taken the image further. Until
// then all rows are kept, whoever scrolls: a page can answer the step late and
// in many frames, which look like a person's. A row too many can be cropped, a
// missing one is gone.
void ScrollSession::followOwn(const TrackResult& r) {
    if (ownDown_ && r.addedBottom > 0) ownBack_ = false;
}

// How much of the bar a later picture still shows, 1 being all of it: how far
// the edges it had are still there. The page's own edges lie elsewhere.
static double barLeft(const FrameView& with, const FrameView& now, const scroll::TrackerRect& bar) {
    double both = 0, own = 0;
    const auto light = [](const uint8_t* p) { return p[0] + 2 * p[1] + p[2]; };
    for (int y = std::max(0, bar.y); y < std::min(with.height, bar.y + bar.h); ++y)
        for (int x = std::max(0, bar.x) + 1; x < std::min(with.width, bar.x + bar.w); ++x) {
            const uint8_t *a = with.row(y) + size_t(x) * 4, *b = now.row(y) + size_t(x) * 4;
            const double edge = light(a) - light(a - 4);
            both += edge * (light(b) - light(b - 4));
            own += edge * edge;
        }
    return own > 0 ? both / own : 1;
}

// The page's last rows can end under put.gd's bar, where no scrolling brings
// them out. The bar is taken away for a moment and the screen looked at once
// more. Without a frame that shows the page there the image stays as it is.
void ScrollSession::takeBehindBar() {
    if (!opts_.uncover || !screen_ || source_.lost() || discard_->load() || tracker_->state() == TrackState::Lost || !tracker_->behindExcluded()) return;
    const int64_t began = clock_.nowMs();
    if (opts_.barLeftOut && opts_.barLeftOut()) {
        stats_.uncovered = tracker_->showBehindExcluded(*screen_);
        stats_.uncoverMs = int(clock_.nowMs() - began);
        return;
    }
    // The frame's pixels are the source's again with the next one.
    if (screen_->data != lastPixels_.data()) keepScreen(*screen_);
    screen_ = keptScreen();
    const FrameView with = *screen_;
    // Its shadow goes with it, and beside it a scroll bar may fade in its own time.
    const auto& area = opts_.bar;
    const int x0 = std::clamp(area.x, 0, with.width), x1 = std::clamp(area.x + area.w, x0, with.width);
    const int y0 = std::clamp(area.y, 0, with.height), y1 = std::clamp(area.y + area.h, y0, with.height);
    int64_t changedAt = clock_.nowMs();
    std::vector<uint8_t> pixels;
    const auto pointer = [this] { return opts_.pointerAtBar ? opts_.pointerAtBar() : PointerAtBar::Away; };
    opts_.uncover(true);
    while (!discard_->load() && !source_.lost()) {
        const int64_t now = clock_.nowMs(), left = began + opts_.uncoverMs - now;
        if (left <= 0) break;
        const FrameView kept{pixels.data(), with.width, with.height, std::ptrdiff_t(with.width) * 4};
        if (!pixels.empty() && now - changedAt >= opts_.uncoverStillMs) {
            if (barLeft(with, kept, opts_.bar) < 0.1)
                stats_.uncovered = tracker_->showBehindExcluded(kept);
            if (stats_.uncovered) break;
            changedAt = now;  // the bar still stands there, or the page is not back yet
        }
        // Each look is at the screen itself: a stream can be behind it (takeScreenAtDone()).
        // A painted pointer would stand in the picture, and people move the mouse right
        // after a click on Done. A frame counts only if the pointer was on the bar before
        // and after it, or away from it both times.
        const auto before = pointer();
        if (before == PointerAtBar::Near) { pixels.clear(); clock_.sleepMs(10); continue; }
        const auto frame = source_.freshFrame(int(left));
        if (!frame) continue;
        if (pointer() != before) { pixels.clear(); continue; }
        const FrameView& view = frame->view;
        if (!view.data || view.width != with.width || view.height != with.height) break;
        bool changed = pixels.empty();
        for (int y = y0; !changed && y < y1; ++y) changed = std::memcmp(kept.row(y) + size_t(x0) * 4, view.row(y) + size_t(x0) * 4, size_t(x1 - x0) * 4) != 0;
        if (changed) changedAt = clock_.nowMs();
        pixels.resize(size_t(view.width) * size_t(view.height) * 4);
        for (int y = 0; y < view.height; ++y) std::memcpy(&pixels[size_t(y) * size_t(view.width) * 4], view.row(y), size_t(view.width) * 4);
    }
    opts_.uncover(false);
    stats_.uncoverMs = int(clock_.nowMs() - began);
}

void ScrollSession::finishTracker(bool mayEndHere) {
    // No frame comes after this one: skipped frames still pending are Lost.
    expireSkips(LLONG_MAX);
    tracker_->clearHeld();
    std::vector<uint8_t>{}.swap(holdPixels_);
    stats_.endedLost = tracker_->state() == TrackState::Lost;
    stats_.lostToVideo = lostToVideo();
    takeBehindBar();
    const auto totals = tracker_->finish(screen_ ? &*screen_ : nullptr, mayEndHere && endsHere());
    stats_.frames = totals.frames;
    stats_.placed = totals.placed;
    stats_.noMovement = totals.noMovement;
    stats_.skipped = totals.skipped;
    stats_.recovered = totals.recovered;
    stats_.longestSkipRun = totals.longestSkipRun;
    stats_.byExpectation = totals.byExpectation;
    stats_.onHint = totals.onHint;
    stats_.pinnedRegions = totals.pinnedRegions;
    stats_.capReached = totals.capReached || capped_;
    stats_.hiddenCells = totals.hiddenCells;
    stats_.hiddenRows = totals.hiddenRows;
    checkOwnWay();
    stats_.mismatched = totals.mismatched + ownWay_.wrong;
    // Part of the page was only ever seen covered: nobody can tell from the
    // image. The cap cuts the page anyway, and says so.
    if (!stats_.mismatched && totals.hiddenCells > 0 && !stats_.capReached) stats_.mismatched = 1;
    stats_.orderUnsure = totals.orderUnsure;
    stats_.filledCells = totals.filledCells;
    stats_.top = totals.top;
    stats_.bottom = totals.bottom;
}

void ScrollSession::feed(const RunFrame& frame) {
    FrameView view = frame.view;
    if (!view.data || view.width <= 0 || view.height <= 0) return;
    if (frameW_ == 0) {
        frameW_ = view.width;
        frameH_ = view.height;
    } else if (view.width != frameW_ || view.height != frameH_) {
        sizeChanged_ = true;
        return;
    }
    ++stats_.framesSeen;
    if (firstFrameAt_ < 0) firstFrameAt_ = frame.timestampMs;
    stats_.readMs = frame.timestampMs - firstFrameAt_;
    // A visit's frames show the painted pointer over the page.
    // On the way up the clean screen lives in lastPixels_ until the
    // tracker starts, so there may be no placed rows yet.
    if (blindUntil_ >= 0 && frame.timestampMs <= blindUntil_ &&
        (tracker_->totals().placed > 0 || ((phase_ == Phase::ToTop || landing_) && !lastPixels_.empty()))) {
        leftOutAt_ = frame.timestampMs;
        return;
    }
    leftOutAt_ = -1;
    if (auto_ && phase_ == Phase::Settle && stillSteps_ == 0 && stepFirstMoveAt_ < 0 && inMargin()) digestRows(view, seenDigest_);
    width_ = view.width;
    height_ = view.height;
    if (phase_ == Phase::ToTop) {
        observeToTop(view, frame.timestampMs);
        return;
    }
    if (landing_) {
        observeLanding(view, frame.timestampMs);
        return;
    }
    // While a way to the top may still begin, the latest screen is kept: it is
    // that way's first look and, should it end before another frame comes (a
    // stream that sends nothing while the page stands still), the screen the
    // image starts again with (CodeRabbit on #1528).
    if (opts_.fromTop && !toTopDone_ && !movedYet_) keepScreen(view);
    if (staying_ || phase_ == Phase::Prove) {
        const bool first = watched_.empty();
        observe(view);
        // The page as it was, perhaps with a tooltip under the resting pointer.
        if (phase_ == Phase::Prove || (!first && changedAt_ < 0)) return;
    }
    // First step in a margin (#4556, #4782): snapshot the starting frame before
    // Settle, and if step 1 moves only a side pane while textured content in the
    // opposite 10 bands stands still, ignore that frame so stillStep() jumps
    // straight to the centre and re-anchors with zero side-pane rows stitched.
    if (!movedDown_ && !acceptSidePane_ && (auto_ || sidePaneStep_ || tracker_->totals().placed == 0)) {
        if (phase_ != Phase::Settle && !sidePaneStep_) {
            digestRows(view, marginDigest_);
        } else if (((auto_ && phase_ == Phase::Settle && wheelAt_ == 0 && inMargin()) || sidePaneStep_) && !marginDigest_.empty() && tracker_->totals().placed > 0) {
            digestRows(view, scratchDigest_);
            const bool leftMargin = sidePaneStep_ ? sidePaneLeft_ : (!startedInInsideMargin() && wheelPoint().x < frameW_ / 2);
            const auto m = measureMarginStep(scratchDigest_, marginDigest_, leftMargin ? 6 : 0, leftMargin ? kToTopBands : 10);
            if (m.totalDiff > samePictureRows) {
                const bool sidePane = m.oppDiff <= samePictureRows && m.oppTextured >= opts_.tracker.minEvidenceRows;
                if (opts_.onMarginStep && wheelAt_ == 0 && (!sidePane || !sidePaneStep_))
                    opts_.onMarginStep(leftMargin, m.totalDiff, m.oppDiff, m.oppTextured, sidePane);
                if (sidePane) {
                    sidePaneStep_ = true;
                    sidePaneLeft_ = leftMargin;
                    return;
                }
            }
        }
    }
    if (holdingStep_ && holdWheelAt_ >= 0) {
        observeHeld(view, frame.timestampMs);
        return;
    }
    feedTracker(view, frame.timestampMs);
}

void ScrollSession::observeHeld(const FrameView& view, int64_t t) {
    digestRows(view, scratchDigest_);
    const bool diffPrev = !holdPrevDigest_.empty()
        ? differingRows(scratchDigest_, holdPrevDigest_) > samePictureRows
        : (!holdBaseDigest_.empty() && differingRows(scratchDigest_, holdBaseDigest_) > samePictureRows);
    const bool diffBase = holdBaseDigest_.empty() || differingRows(scratchDigest_, holdBaseDigest_) > samePictureRows;
    // Before overwriting a previous changed mid-glide frame, pass it to the
    // tracker so learnHeld() gets up to 4 spaced intermediate signatures
    // without touching non-animating 1-frame steps or writing any pixels.
    if (diffPrev && holdChanged_ && !holdPixels_.empty() && holdW_ == view.width && holdH_ == view.height &&
        holdNoted_ < 4 && (holdLastNotedAt_ < 0 || holdFrameT_ - holdLastNotedAt_ >= 40)) {
        const FrameView prevHeld{holdPixels_.data(), holdW_, holdH_, std::ptrdiff_t(holdW_) * 4};
        tracker_->noteHeld(prevHeld);
        ++holdNoted_;
        holdLastNotedAt_ = holdFrameT_;
    }
    holdW_ = view.width;
    holdH_ = view.height;
    holdFrameT_ = t;
    holdLastFrameAt_ = clock_.nowMs();
    holdPixels_.resize(size_t(view.width) * size_t(view.height) * 4);
    for (int y = 0; y < view.height; ++y)
        std::memcpy(&holdPixels_[size_t(y) * size_t(view.width) * 4], view.row(y), size_t(view.width) * 4);
    if (diffPrev) {
        if (!holdChanged_ && diffBase) {
            holdChanged_ = true;
            holdFirstChangeAt_ = t;
        }
        if (holdChanged_) {
            holdChangedAt_ = t;
            holdStillRun_ = 0;
        }
    } else if (holdChanged_) {
        ++holdStillRun_;
    }
    std::swap(holdPrevDigest_, scratchDigest_);
}

void ScrollSession::releaseHeld(bool settled) {
    holdingStep_ = false;
    holdWheelAt_ = -1;
    if (!settled) tracker_->clearHeld();
    if (holdPixels_.empty()) {
        tracker_->clearHeld();
        return;
    }
    const FrameView held{holdPixels_.data(), holdW_, holdH_, std::ptrdiff_t(holdW_) * 4};
    settledHint_ = settled;
    feedTracker(held, holdFrameT_);
    settledHint_ = false;
    if (settled && stepFirstMoveAt_ >= 0) {
        stepFirstMoveAt_ = std::max(holdFirstChangeAt_, stepSentAt_);
        lastMoveAt_ = std::max(holdChangedAt_, stepFirstMoveAt_);
        lastFrameAt_ = holdLastFrameAt_;
        if (holdStillRun_ >= opts_.restFrames) {
            lastStill_ = true;
            stillRun_ = holdStillRun_;
        }
        ownWay_.still = true;
        holdAnimMs_ = std::clamp(std::max(int(0.7 * holdAnimMs_), int(holdChangedAt_ - holdFirstChangeAt_)), 0, 250);
    } else if (!settled && holdChanged_ && stepFirstMoveAt_ >= 0) {
        stepFirstMoveAt_ = std::max(holdFirstChangeAt_, stepSentAt_);
    }
    holdPixels_.clear();
}

void ScrollSession::feedTracker(const FrameView& view, int64_t t) {
    ++framesSinceStep_;
    lastFrameAt_ = clock_.nowMs();
    TrackerHint hint = hintFor(t);
    hint.driven = auto_ && phase_ != Phase::Off;
    hint.provesEnd = provesEnd_ && auto_ && (phase_ == Phase::Step || phase_ == Phase::Settle);
    const TrackResult r = tracker_->addFrame(view, hint, t);
    accountWaited();
    // A frame that shows nothing of the page: fewer rows with texture than
    // the tracker needs as evidence, outside what it has learned as pinned (a
    // header, a footer), put.gd's bar inside the region and the side margins.
    // A header's flat background is no content, and the edges of its text the
    // mask does not quite cover are not either (#1543's review: a blank
    // stretch between a header and a footer was called the end of the page).
    lastFrameBlank_ = auto_ && r.texturedRows < opts_.tracker.minEvidenceRows &&
                      (r.status == TrackStatus::Placed || r.status == TrackStatus::NoMovement || r.status == TrackStatus::Skipped);
    if (opts_.onFrame) opts_.onFrame(r, hint, t);
    // The image grew where auto-scroll turns the page: its way back has helped.
    if (r.addedBottom > 0 || r.addedTop > 0) recoversWithoutGrowth_ = 0;
    if (r.addedBottom > 0) proofs_ = 0;
    account(r, t);
    if (auto_ && phase_ != Phase::Off &&
        (r.status == TrackStatus::Placed || (r.status == TrackStatus::NoMovement && !r.hintsKept)))
        digestRows(view, lastFedDigest_);
    if (!movedYet_) opening_.frame(view, t, tracker_->state() == TrackState::Lost);
}

// The hint (#1515): auto-scroll's own wheel steps say how far the page will
// move, but not when, since an application animates a step over a few
// hundred milliseconds and the frames see it on the way. The tracker sums the
// hints of the frames since the one it last placed, so each frame gets the
// share of the movement still owed that its time since the frame before
// takes up of the step's expected animation; once that time is over, all of
// what is owed. A placed frame then says how far the page really moved, and
// what is owed is corrected by the difference. A person's scrolling, and the
// first step (the distance per notch is not known yet), give no hint.
TrackerHint ScrollSession::hintFor(int64_t t) {
    const bool snaps = height_ > 0 && stats_.pxPerNotch >= 0.70 * height_;
    // How long a step takes is not known while late pointer answers hid it (#3110).
    const bool untimed = animationMs_ <= 0 && !snaps;
    // Until the distance per notch is known, a step may still owe up to half the frame (#4465).
    const int unmeasured = auto_ && phase_ == Phase::Settle && stats_.pxPerNotch <= 0 && stepSentAt_ >= 0 ? height_ / 2 : 0;
    if (auto_ && phase_ == Phase::Settle && (stats_.pxPerNotch <= 0 || untimed) && stepSentAt_ >= 0 && lastStepMove_ > 0) {
        // The step that measures the distance per notch: how far it goes is
        // not known yet, but a smooth scroll only slows down, so the frame
        // after one that moved d moves 0 to d. Without it, a page that
        // repeats (the ruler fixture's 40 px rows) was ambiguous from the
        // step's last few pixels on: the tracker's own guess, the last
        // frame's speed times the frames since, only grew (#1534's engine).
        chainHinted_ = false;
        lastHintAt_ = t;
        TrackerHint hint{true, int(lastStepMove_ / 2), int(lastStepMove_ / 2) + 4};
        // Where only the step's time is unknown, what it still owes is known (#4465).
        hint.stepLeft = std::max(unmeasured, int(std::ceil(pending_)));
        return hint;
    }
    // While holding is armed for a step whose wheel has not been sent yet,
    // pre-wheel approach frames belong to rest or a late paint from before —
    // keep the hint chain known at zero movement without consuming pending_.
    if (holdingStep_ && holdWheelAt_ < 0) return TrackerHint{true, 0, 4};
    // On snap-scrolling feeds where one wheel notch jumps nearly a full
    // viewport with an eased animation, a tight linear hint fights the curve
    // and can trigger strict off-hint rejection on playing video (#2510).
    // After a proof that did not end the capture the page may be a step up or a notch down.
    if (!auto_ || phase_ == Phase::Off || stats_.pxPerNotch <= 0 || snaps || afterProof_) {
        chainHinted_ = false;
        lastHintAt_ = t;
        TrackerHint hint;
        hint.stepLeft = unmeasured;
        return hint;
    }
    double share = 0;
    if (settledHint_) {
        share = pending_;
    } else if (pending_ != 0 && stepSentAt_ >= 0) {
        const int64_t sent = stepSentAt_ - answerLateMs_;  // the page went on during a late answer
        const int64_t from = std::max(lastHintAt_, sent);
        const int64_t end = sent + std::max(opts_.animationMs, animationMs_);
        if (t >= end || end <= from) share = pending_;
        else if (t > from) share = pending_ * double(t - from) / double(end - from);
    }
    pending_ -= share;
    attributed_ += share;
    lastHintAt_ = t;
    const long long target = std::llround(attributed_);
    const int offset = int(target - emitted_);
    emitted_ = target;
    const int unc = settledHint_ ? std::max(12, int(std::lround(0.10 * std::abs(share))))
                                 : int(std::lround(0.35 * std::abs(share))) + 4;
    TrackerHint hint{true, offset, unc};
    if (stepSentAt_ >= 0) hint.stepLeft = std::max(0, int(std::ceil(pending_ + attributed_)));
    if (phase_ == Phase::Settle) hint.stepMoved = stepMoved_;
    hint.settledStep = settledHint_;
    if ((phase_ == Phase::Settle || phase_ == Phase::Step) && unplacedNotches_ > 0) {
        hint.notchPixels = notchPixels_;
        hint.sentNotches = unplacedNotches_;
    }
    return hint;
}

void ScrollSession::account(const TrackResult& r, int64_t t) {
    const auto resetChain = [&] {
        emitted_ = 0;
        attributed_ = 0;
        chainHinted_ = true;
    };
    // The tracker lost the page and found it again: a frame placed, or one
    // proved where the last placed frame was. A frame let through as still
    // with nothing proved has not found it.
    if (r.state == TrackState::Lost) lostSincePlaced_ = true;
    else if (lostSincePlaced_ && (r.status == TrackStatus::Placed || (r.status == TrackStatus::NoMovement && !r.hintsKept))) {
        lostSincePlaced_ = false;
        if (!auto_ || phase_ == Phase::Off) ++stats_.foundAgain;
    }
    if (r.status == TrackStatus::Placed || r.status == TrackStatus::NoMovement)
        ownWay_.furthest = std::max(ownWay_.furthest, ownWay_.position = r.position);
    if (r.status == TrackStatus::Skipped || r.recovered) ownWay_.unplaced = ownWay_.lost = true;
    // One that may show the page on its way counts as skipped here: only the next frames say where the page is (#4592).
    lastSkipped_ = r.status == TrackStatus::Skipped || r.passing;
    if (!r.passing) passingSince_ = -1;
    else if (passingSince_ < 0) passingSince_ = clock_.nowMs();
    // Whether this frame showed the page where the last placed frame had it.
    lastShowedStill_ = (r.status == TrackStatus::NoMovement && !r.passing) || (r.status == TrackStatus::Placed && r.offset == 0);
    ownWay_.still = lastShowedStill_;
    // And whether it proved it: not a frame the tracker let through as still
    // without proving it (hintsKept). Only such a frame shows the rest the
    // first distance per notch is measured between (#1535).
    lastProvedStill_ = (r.status == TrackStatus::NoMovement && !r.hintsKept) || (r.status == TrackStatus::Placed && r.offset == 0);
    // A jump up under auto-scroll is the user's scrolling only if the next
    // frame agrees: the page stays up, or goes on up. A frame that falls back
    // down onto auto-scroll's way was one picture out of place. On a starved
    // X server a grab caught the page half repainted, and the tracker placed
    // it 418 px up against a hint of 25 ± 13. The next frames were back on the
    // page's way, but the wheel had been handed back to nobody (#1535).
    const auto settleUp = [&](bool fellBack) {
        if (!upPending_) return;
        upPending_ = false;
        if (fellBack) upSinceStep_ = 0;
        else if (auto_ && phase_ != Phase::Off && phase_ != Phase::Recover) handBack(HandBack::Scrolled);
    };
    if ((r.status == TrackStatus::NoMovement && !r.passing) || (r.status == TrackStatus::Placed && r.offset <= 0)) settleUp(false);
    else if (r.status == TrackStatus::Placed) settleUp(true);
    switch (r.status) {
        case TrackStatus::Placed: {
            const long long d = r.offset;
            if (stepSentAt_ >= 0) {
                // What the page really did, against what the hints since the last placed frame said.
                // Not their rounded sum: up to half a pixel would be lost at each frame (#4465).
                pending_ -= chainHinted_ ? double(d) - attributed_ : double(d);
                if ((stepNotches_ > 0 && pending_ < 0) || (stepNotches_ < 0 && pending_ > 0)) pending_ = 0;
            }
            resetChain();
            if (d > 0) {
                // Keep a working margin (including the opposite margin after a
                // sticky side list took the first one); if something sticks there
                // later, lookAtEnd() falls back to the centre then (#4556).
                provesEnd_ = false;
            }
            if (d != 0) {
                // A single wheel send can be drawn in several frames. Keep
                // only the unaccounted whole notches of that same send.
                if (d > 0 && notchPixels_ > 0 && d % notchPixels_ == 0 && d / notchPixels_ < unplacedNotches_)
                    unplacedNotches_ -= int(d / notchPixels_);
                else
                    unplacedNotches_ = 0;
                // A screen that still showed the page further down when its top was proved (#4473: Firefox on Budgie
                // X11) jumps up, above the row the image began with, where a person who scrolls down and up again
                // does not get. It comes with the pointer or the wheel, and is no answer to the step nor
                // a sign that the page still answers.
                const long long lateUp = topUndrawn_ && d < 0 ? std::min<long long>(-d, r.addedTop) : 0;
                ownWay_.from -= lateUp;
                ownWay_.base -= lateUp;
                const bool lateOnly = lateUp > 0 && lateUp == -d;
                if (!lateOnly) {
                    movedYet_ = true;
                    sidePaneStep_ = false;
                }
                lastActivity_ = t;
                if (auto_) ++stats_.movedByPutgd;
                else ++stats_.movedByUser;
                if (auto_ && phase_ != Phase::Off) {
                    stepMoved_ += d + lateUp;
                    lastStepMove_ = std::abs(d);
                    lastMoveAt_ = t;
                    if (stepFirstMoveAt_ < 0 && stepSentAt_ >= 0 && !lateOnly) stepFirstMoveAt_ = t;
                    owed_ -= double(d + lateUp);
                    if (d > 0) {
                        cutShort_ = false;
                        missedStep_ = missedStep_ || stillSince_;
                        stillSince_ = false;
                        movedDown_ = true;
                        sidePaneStep_ = skippedSidePane_ = acceptSidePane_ = false;
                        std::vector<uint8_t>{}.swap(preSidePane_);
                    }
                    // The page went up while auto-scroll turns it down: the user scrolled.
                    // A person's wheel takes the page up over several frames and by a
                    // few notches; one jump back of a page that lays itself out anew
                    // (a header that shrinks, a banner) is not that. A frame found again
                    // after skipped ones went wherever the user had taken it.
                    // Nor is the proof's own step up (#3229), where the page did not come back down.
                    const bool ownStepUp = afterProof_ && (stats_.pxPerNotch <= 0 || -stepMoved_ <= (proofNotches_ + 1) * stats_.pxPerNotch);
                    // Nor is a late screen's jump to the page's top.
                    if (d < 0 && phase_ != Phase::Recover && !r.recovered && !ownStepUp) upSinceStep_ += double(-d - lateUp);
                    if (d < 0 && upSinceStep_ >= std::max(height_ / 4.0, 2 * stats_.pxPerNotch) && phase_ != Phase::Recover) upPending_ = true;
                }
                lastStill_ = false;
                stillRun_ = 0;
            } else {
                lastStill_ = true;
                ++stillRun_;
            }
            followOwn(r);
            break;
        }
        case TrackStatus::NoMovement:
            // The page did not move. A frame proved still starts the tracker's
            // sum of hints again, so what the hints gave this stretch is owed
            // again. One still by the tracker's fallback (nothing proved) keeps
            // its sum for the next frame, and so does the session: handing it
            // out again counted it twice, and the tracker expected the page
            // further than the step could take it (#1543's review).
            if (!r.hintsKept) {
                if (chainHinted_) pending_ += attributed_;
                resetChain();
            }
            lastStill_ = !r.passing;
            stillRun_ = r.passing ? 0 : stillRun_ + 1;
            break;
        case TrackStatus::Skipped:
            lastStill_ = false;
            stillRun_ = 0;
            break;
        case TrackStatus::CapReached: capped_ = true; break;
        case TrackStatus::Invalid: sizeChanged_ = true; break;
    }
}

bool ScrollSession::pump(int ms) {
    const int64_t until = clock_.nowMs() + ms;
    for (;;) {
        const int64_t left = until - clock_.nowMs();
        if (left <= 0) return true;
        if (auto frame = source_.nextFrame(int(left))) feed(*frame);
        else if (source_.lost()) return false;
        else expireSkips(clock_.nowMs());
    }
}

// No frame came: frames skipped before it may be Lost by now (#2064), and one
// that waited for another is placed (#3037).
void ScrollSession::expireSkips(int64_t now) {
    tracker_->expire(now);
    accountWaited();
    if (tracker_->state() == TrackState::Lost) lostSincePlaced_ = true;
}

// A frame that waited for another, once it is placed (#3037).
void ScrollSession::accountWaited() {
    const auto waited = tracker_->takeWaited();
    if (!waited) return;
    if (opts_.onFrame) opts_.onFrame(*waited, {}, clock_.nowMs());
    account(*waited, clock_.nowMs());
}

void ScrollSession::placeWaiting() {
    tracker_->placeWaiting(clock_.nowMs());
    accountWaited();
}

void ScrollSession::applyRequests() {
    const int64_t now = clock_.nowMs();
    if (opts_.activity) {
        const unsigned a = opts_.activity();
        if (a != seenActivity_) { seenActivity_ = a; lastActivity_ = now; }
    }
    if (!opts_.request) return;
    const auto [serial, on] = opts_.request();
    if (serial == seenSerial_) return;
    // Every request counts one. More than one since the last look, the latest
    // "on" while auto-scroll still runs here: an "off" came in between that
    // this loop never saw, and the main thread took the watch and the rest
    // down with it. It is taken as off, then on again, so that the run
    // prepares them again (beforeAuto) before its next step (CodeRabbit on
    // #1536).
    const bool missedOff = on && auto_ && serial - seenSerial_ >= 2;
    seenSerial_ = serial;
    lastActivity_ = now;
    if (on && !missedOff) {
        if (!auto_) startAuto();
        return;
    }
    if (phase_ == Phase::ToTop) endToTop(false, putgd::strings::record::scroll_session::scroll_was_turned_off_on().toStdString());
    if (holdingStep_) releaseHeld(false);
    tracker_->clearHeld();
    std::vector<uint8_t>{}.swap(holdPixels_);
    if (auto_) checkOwnWay();  // before the person scrolls
    auto_ = false;
    phase_ = Phase::Off;
    pausedBy_ = HandBack::None;
    pending_ = 0;
    stepSentAt_ = -1;
    if (missedOff) {
        startAuto();
        return;
    }
    progress(true);
}

void ScrollSession::startAuto() {
    if (auto_ || stopping()) return;
    placeWaiting();  // The movement it shows is the person's.
    if (!readyChecked_) {
        readyChecked_ = true;
        if (!injector_.waitReady(*stop_)) {
            if (!stopping()) {
                notReady_ = true;
                stats_.lastError = putgd::strings::record::scroll_session::a_modifier_key_stayed_down().toStdString();
            }
            return;
        }
    }
    // Lost: from here auto-scroll would only take the page further away. The
    // user brings it back where the image can find it again.
    if (tracker_->state() == TrackState::Lost) {
        pausedBy_ = HandBack::Lost;
        progress(true);
        return;
    }
    if (opts_.beforeAuto) {
        const size_t before = wheelPoints(frameW_, frameH_).size();
        away_ = opts_.beforeAuto();
        // The points moved with the rest: start again at the first.
        if (wheelPoints(frameW_, frameH_).size() != before) { wheelAt_ = 0; provesEnd_ = false; }
    }
    if (stopping()) return;
    auto_ = true;
    pausedBy_ = HandBack::None;
    recoversWithoutGrowth_ = 0;
    ++stats_.autoRuns;
    unplacedNotches_ = 0;
    // The person may have scrolled meanwhile: the way is compared from here on.
    compareFromHere();
    unfitSteps_ = 0;
    stillSteps_ = 0;
    patience_ = 1;
    recoverTries_ = 0;
    triesHere_ = 0;
    proofs_ = 0;
    if (provesEnd_) wheelAt_ = centreIndex();
    answered_ = afterProof_ = stillSince_ = provesEnd_ = cutShort_ = sidePaneStep_ = skippedSidePane_ = acceptSidePane_ = false;
    std::vector<uint8_t>{}.swap(preSidePane_);
    if (movedYet_) marginDigest_.clear();
    owed_ = asked_ = 0;
    stepSentAt_ = -1;
    pending_ = 0;
    holdingStep_ = false;
    settledHint_ = false;
    holdChanged_ = false;
    heldContinuous_ = false;
    holdStillChangeRun_ = 0;
    holdWheelAt_ = -1;
    holdNoted_ = 0;
    holdLastNotedAt_ = -1;
    tracker_->clearHeld();
    holdPixels_.clear();
    holdBaseDigest_.clear();
    holdPrevDigest_.clear();
    lastFedDigest_.clear();
    const int64_t now = clock_.nowMs();
    if (opts_.fromTop && !movedYet_ && !toTopDone_) {
        phase_ = Phase::ToTop;
        stats_.topAsked = true;
        toTopStart_ = toTopRested_ = now;
        toTopSent_ = -1;
        toTopNotchesNow_ = opts_.toTopNotches;
        toTopStill_ = 0;
        toTopPointsTried_ = 1;
        toTopMoved_ = toTopLostStep_ = false;
        checkDigest_.clear();
        prevDigest_.clear();
        toTopAnim_.clear();
        toTopAnimMask_.clear();
        toTopAnimBase_.clear();
        toTopMovedBands_.clear();
        toTopMovedDigest_.clear();
        toTopAnimFrames_ = 0;
        toTopAnimFailed_ = false;
        toTopAnimProbed_ = false;
        toTopMaskScrolled_ = false;
        toTopRows_ = 0;
        // The screen as it is now is the way's first look.
        if (!lastPixels_.empty()) {
            digestRows(FrameView{lastPixels_.data(), lastPixelsW_, lastPixelsH_, std::ptrdiff_t(lastPixelsW_) * 4}, digest_);
            toTopRows_ = lastPixelsH_;
        } else {
            digest_.clear();
        }
        // Observe briefly before the first wheel injection so an already-playing
        // video at rest is masked during a known-stationary interval (#2510).
        // Keep a bounded grace extension (+400 ms) only when a slow source has
        // delivered exactly one frame so far.
        toTopAnimObserveFrom_ = now;
        toTopAnimUntil_ = now + 200;
        toTopAnimMaxUntil_ = now + 600;
        nextStepAt_ = now;
    } else {
        phase_ = Phase::Step;
        nextStepAt_ = now;
    }
    progress(true);
}

void ScrollSession::handBack(HandBack why) {
    if (!auto_) return;
    if (phase_ == Phase::ToTop) endToTop(false, why == HandBack::Pointer ? putgd::strings::record::scroll_session::the_way_to_the_top().toStdString() : putgd::strings::record::scroll_session::top_interrupted().toStdString());
    if (holdingStep_) releaseHeld(false);
    tracker_->clearHeld();
    std::vector<uint8_t>{}.swap(holdPixels_);
    std::vector<uint8_t>{}.swap(preSidePane_);
    checkOwnWay();  // before the person scrolls
    auto_ = false;
    phase_ = Phase::Off;
    pausedBy_ = why;
    handBackAt_ = clock_.nowMs();
    ++stats_.handBacks;
    pending_ = 0;
    stepSentAt_ = -1;
    progress(true);
}

int ScrollSession::responseWaitMs(int currentResponseMs) const {
    const int slowest = std::max(stats_.maxResponseMs, currentResponseMs);
    return std::clamp(std::max(opts_.responseMs, int(std::lround(opts_.responseFactor * slowest))), opts_.responseMs, opts_.responseMaxMs);
}

int ScrollSession::planNotches() const {
    // The first step learns the distance per notch; a still step is asked again with one.
    if (!movedDown_ || stillSteps_ > 0 || stats_.pxPerNotch <= 0) return 1;
    int n = int(std::floor(height_ * opts_.stepFraction / stats_.pxPerNotch));
    n = std::clamp(n, 1, opts_.maxNotches);
    if (stepCap_ > 0) n = std::min(n, stepCap_);
    // A late paint can hide the whole step when it moves one period.
    // Shorten only if the smaller step breaks that exact repeat (#1547).
    if (n > 1 && tracker_->repeatsAt(int(std::lround(n * stats_.pxPerNotch))) &&
        !tracker_->repeatsAt(int(std::lround(stats_.pxPerNotch)))) return 1;
    return n;
}

bool ScrollSession::injected(bool sent) {
    if (sent) return true;
    if (pausedNow()) handBack(HandBack::Pointer);
    else if (!stopping()) {
        failed_ = true;
        stats_.lastError = putgd::strings::record::scroll_session::the_desktop_refused_the_scroll().toStdString();
    }
    return false;
}

// Motion inside the wheel opening goes to the page. Recheck at the last
// completed placement before the next action. A sample says nothing about
// motion after it was taken.
bool ScrollSession::pointerStillHere(WheelStage stage) {
    if (interrupted()) return false;
    const auto reply = std::make_shared<std::atomic<PointerCheck>>(PointerCheck::Pending);
    // An idle desktop answers within about 100 ms, a busy one took over 600
    // (#3110). Nothing is sent meanwhile, and the wait is bounded even if the
    // GUI or IPC stalls.
    const auto began = clock_.nowMs();
    const auto deadline = began + opts_.pointerAnswerMs;
    opts_.checkPointer(reply);
    for (;;) {
        // Observe the reply before the flags that may have caused it. A
        // cancelled request is not evidence of motion or lost IPC.
        const auto status = reply->load();
        const auto left = deadline - clock_.nowMs();
        const bool moved = pausedNow() || status == PointerCheck::Moved;
        if (interrupted()) return false;
        if (moved) { handBack(HandBack::Pointer); return false; }
        // A clear reply on the last tick is usable, one after it is not.
        if (status == PointerCheck::Unavailable || left < 0 ||
            (left == 0 && status == PointerCheck::Pending)) {
            const bool taken = pausedNow();
            if (!interrupted()) handBack(taken ? HandBack::Pointer : HandBack::PointerUnavailable);
            return false;
        }
        if (status == PointerCheck::Clear) {
            // Do not spend the page's response budget waiting for the
            // compositor. Before the wheel none of the wait is the page's.
            // After it the page is already moving, unseen: up to 250 ms count
            // as its time, and only the rest of a late answer does not.
            auto waited = clock_.nowMs() - began;
            if (stage == WheelStage::AfterSend) waited = std::max<int64_t>(0, waited - 250);
            answerLateMs_ = stage == WheelStage::AfterSend ? waited : 0;
            if (stepSentAt_ >= 0) stepSentAt_ += waited;
            if (toTopSent_ >= 0) toTopSent_ += waited;
            if (proofSentAt_ >= 0) proofSentAt_ += waited;
            return !interrupted();
        }
        if (!pump(int(std::min<int64_t>(left, 5)))) return false;
    }
}

// One wheel step with the pointer's visit (#1514): in beside the wheel point,
// onto it once the application has seen it enter, the step, a moment for the
// application to take it with the pointer on it, and back to the rest. A pause
// ends the visit where it is: no wheel step and no way out follow, the pointer
// is the user's.
//
// The second move goes somewhere else than the first so that the application
// sees the pointer move at the wheel point, not only arrive there. Firefox
// sends every wheel event of a run to the element under the first one, until
// the pointer moves within the window or the wheel has been still for 1.5 s.
// A pointer that leaves for put.gd's bar and comes back is not moving within
// the window, and steps come faster than that. A move to the same place is no
// event at all on KWin. So a page whose first wheel point was over a part that
// does not scroll never moved under a later point either (#2408: a chat page
// with a fixed side pane under the entry point).
// To the left: the watch's holes are placed in logical pixels, and where the
// scale is above 1 the point near the right edge (12 frame pixels at least)
// lies right of its hole's centre, never left (Sol on #2411).
RunPoint ScrollSession::besidePoint(RunPoint at, int width) {
    return {at.x >= besideOffset ? at.x - besideOffset : std::min(std::max(0, width - 1), at.x + besideOffset), at.y};
}
bool ScrollSession::visit(int notches) {
    const RunPoint at = wheelPoint();
    const RunPoint beside = besidePoint(at, frameW_);
    std::optional<RunPoint> returnTo = away_;
    if (opts_.pointer && opts_.restForVisit) {
        if (const auto near = opts_.restForVisit(at)) returnTo = near;
    }
    const auto leave = [&] {
        if (opts_.pointer && returnTo && !pausedNow()) injector_.movePointer(returnTo->x, returnTo->y);
    };
    // Every way out of a visit ends the blind interval, also one that sends
    // nothing more (a pause by the mouse, a refused injection): frames after
    // it are the page's again (CodeRabbit on #1528).
    const auto finishVisit = [&](bool sent) {
        if (opts_.blindVisits)
            blindUntil_ = opts_.pointerOffPage && stopping() ? INT64_MAX : clock_.nowMs() + 60;
        visitedAt_ = clock_.nowMs();
        return sent;
    };
    if (opts_.blindVisits) blindUntil_ = INT64_MAX;
    if (opts_.pointer) {
        if (!injected(injector_.movePointer(beside.x, beside.y))) return finishVisit(false);
        pump(opts_.pointerSettleMs);
        if (opts_.checkPointer) {
            if (!pointerStillHere(WheelStage::BeforeSend) || stopping()) return finishVisit(false);
        } else if (!auto_ || stopping()) { leave(); return finishVisit(false); }
        if (pausedNow()) { handBack(HandBack::Pointer); return finishVisit(false); }
        if (!injected(injector_.movePointer(at.x, at.y))) return finishVisit(false);
    }
    // The placement itself can take a compositor round trip. The earlier
    // observation beside the point no longer authorizes a wheel event.
    if (opts_.pointer && opts_.checkPointer) {
        if (!pointerStillHere(WheelStage::BeforeSend) || stopping()) return finishVisit(false);
    } else if (!auto_ || stopping()) { leave(); return finishVisit(false); }
    leftOutAt_ = -1;
    changedAt_ = -1;
    // What the pointer lit up on its way in is no movement either.
    toTopChanged_ = toTopMaskScrolled_ = false;
    if (!injected(injector_.scroll(notches))) return finishVisit(false);
    if (holdingStep_) {
        if (tracker_->state() != TrackState::Following || tracker_->hasLate() || stepFirstMoveAt_ >= 0 || lastSkipped_ || lastFedDigest_.empty()) {
            holdingStep_ = false;
        } else {
            holdWheelAt_ = clock_.nowMs();
            holdBaseDigest_ = lastFedDigest_;
        }
    }
    sentOwn(notches);
    toTopTurned_ = phase_ == Phase::ToTop;
    // A late frame can arrive during the next pointer approach, before
    // that visit sends anything. Remember only the last successful send,
    // at the distance measured then, less any notches already placed.
    unplacedNotches_ = notches;
    notchPixels_ = stats_.pxPerNotch > 0 && stats_.pxPerNotch <= INT_MAX ? int(stats_.pxPerNotch) : 0;
    if (notchPixels_ != stats_.pxPerNotch) notchPixels_ = 0;
    ++stats_.steps;
    stats_.notches += std::abs(notches);
    if (opts_.onStep) opts_.onStep(notches, at);
    if (opts_.pointer && returnTo) {
        pump(opts_.leaveDelayMs);
        if (phase_ == Phase::Prove || (phase_ == Phase::Settle && stillSteps_ > 0) || (phase_ == Phase::ToTop && toTopStill_ > 0)) stayUntilAnswered();
        // The page already owns this step. If the user moved during delivery,
        // leave the pointer with them and keep the step in the accounting.
        if (opts_.checkPointer && !pointerStillHere(WheelStage::AfterSend)) return finishVisit(true);
        leave();
    }
    return finishVisit(true);
}

void ScrollSession::observe(const FrameView& view) {
    digestRows(view, scratchDigest_);
    if (!watched_.empty() && differingRows(scratchDigest_, watched_) > samePictureRows) changedAt_ = clock_.nowMs();
    std::swap(watched_, scratchDigest_);
}

// A Qt application that is busy while the pointer comes, turns the wheel and
// leaves reads all of it at once, and drops the wheel (#3229: on Plasma two
// such steps looked like the end of a text view, two thirds down). So after a
// step that moved nothing, and at each further wheel point on the way to the
// top (#2725), the pointer stays until the page answers, or until
// shortly before the step counts as still: what a resting pointer brings up
// is gone again by then. The first step does not wait, for that same reason.
void ScrollSession::stayUntilAnswered() {
    const bool proving = phase_ == Phase::Prove;
    const int wait = proving ? std::min(opts_.responseMaxMs, responseWaitMs() * patience_) : responseWaitMs() * patience_;
    const int64_t until = clock_.nowMs() + (opts_.blindVisits ? 250 : std::max(0, wait - 300));
    if (!proving) watched_.clear();
    staying_ = true;
    while (changedAt_ < 0 && (proving || stepFirstMoveAt_ < 0) && clock_.nowMs() < until && !interrupted() && !pausedNow())
        if (!pump(int(std::min<int64_t>(15, until - clock_.nowMs())))) break;
    staying_ = false;
}

void ScrollSession::autoTick() {
    const int64_t now = clock_.nowMs();
    // The page answered a step just after that one counted as still: it settles as
    // any other. Else the page's end is compared with the screen from before. Only a
    // step down that took the page down, and the rest of its way is still to come.
    if (phase_ == Phase::Step && stillSteps_ > 0 && stepSentAt_ >= 0 && stepNotches_ > 0 && stepFirstMoveAt_ >= 0 && stepMoved_ > 0) {
        phase_ = Phase::Settle;
        if (owed_ > 0) pending_ = owed_;
    }
    if (phase_ == Phase::Step) {
        if (now < nextStepAt_) return;
        if (!movedDown_ && !acceptSidePane_ && wheelAt_ == 0 && inMargin() && marginDigest_.empty())
            if (const auto fresh = source_.freshFrame(500)) digestRows(fresh->view, marginDigest_);
        const int notches = planNotches();
        // Sent before the visit: the frames of the visit already belong to this step.
        stepSentAt_ = clock_.nowMs();
        // Only a step that began with the page at rest measures the distance
        // per notch; the first one only from a rest a frame proved. After a
        // step that settled unmeasured, the page may still have been on its
        // way: 29 px seen, then 171 after the next 100 px notch (#1535).
        // Nor does the first one after the way to the top: the screen may show the page further down than it is, with
        // no jump up to tell. 114 px less 87 passed for 26, the next steps went past a screen and lost rows (#4473).
        stepFromRest_ = restedBefore_ && !topUndrawn_ && (stats_.pxPerNotch > 0 || lastProvedStill_);
        seenDigest_.clear();
        stepNotches_ = notches;
        stepMoved_ = 0;
        lastStepMove_ = 0;
        stepFirstMoveAt_ = lastMoveAt_ = -1;
        upSinceStep_ = 0;
        upPending_ = false;
        lastStill_ = false;
        stillRun_ = 0;
        passingSince_ = -1;
        afterProof_ = false;
        if (stats_.pxPerNotch > 0) {
            const double px = notches * stats_.pxPerNotch;
            pending_ += px;
            owed_ = restedBefore_ ? px : owed_ + px;
            asked_ = restedBefore_ ? px : asked_ + px;
        }
        phase_ = Phase::Settle;
        holdingStep_ = notches > 0 && stats_.pxPerNotch > 0 && height_ > 0 &&
                       !lastFedDigest_.empty() &&
                       notches * stats_.pxPerNotch <= 0.5 * height_ &&
                       !tracker_->repeatsAt(int(std::lround(notches * stats_.pxPerNotch))) &&
                       !heldContinuous_ && !tracker_->hasLate() &&
                       tracker_->state() == TrackState::Following &&
                       stillSteps_ == 0 && !afterProof_ && !provesEnd_ && restedBefore_ &&
                       opts_.nextAtShare <= 0;
        if (holdingStep_) {
            holdChanged_ = false;
            holdWheelAt_ = -1;
            holdFirstChangeAt_ = holdChangedAt_ = holdLastFrameAt_ = holdFrameT_ = -1;
            holdStillRun_ = 0;
            holdNoted_ = 0;
            holdLastNotedAt_ = -1;
            tracker_->clearHeld();
            holdPixels_.clear();
            holdPrevDigest_.clear();
            holdBaseDigest_ = lastFedDigest_;
        }
        if (!visit(notches)) {
            holdingStep_ = false;
            holdWheelAt_ = -1;
            stepSentAt_ = -1;
            pending_ = 0;
            if (auto_) phase_ = Phase::Step;
            return;
        }
        return;
    }
    if (phase_ == Phase::Prove) { proofTick(); return; }
    if (phase_ != Phase::Settle && phase_ != Phase::Recover) return;
    if (holdingStep_) {
        if (holdChanged_) {
            const bool stillChanging = holdChangedAt_ - holdFirstChangeAt_ >= 300;
            const bool rested = holdStillRun_ >= opts_.restFrames && now - holdChangedAt_ >= opts_.settleMs;
            const bool quiet = opts_.restQuietMs > 0 && now - holdChangedAt_ >= opts_.restQuietMs &&
                               now - holdLastFrameAt_ >= opts_.restQuietMs &&
                               now - holdFirstChangeAt_ >= holdAnimMs_;
            if (stillChanging || now - stepSentAt_ >= opts_.stepTimeoutMs) {
                if (stillChanging && ++holdStillChangeRun_ >= 2) heldContinuous_ = true;
                releaseHeld(false);
                if (heldContinuous_) std::vector<uint8_t>{}.swap(holdPixels_);
            } else if ((rested || quiet) && (!opts_.blindVisits || now > blindUntil_)) {
                if (!holdBaseDigest_.empty() && !holdPrevDigest_.empty() &&
                    differingRows(holdPrevDigest_, holdBaseDigest_) <= samePictureRows) {
                    holdChanged_ = false;
                    holdFirstChangeAt_ = holdChangedAt_ = -1;
                    holdStillRun_ = 0;
                    holdNoted_ = 0;
                    holdLastNotedAt_ = -1;
                    tracker_->clearHeld();
                    return;
                }
                holdStillChangeRun_ = 0;
                releaseHeld(true);
                if (upPending_ && auto_ && !capped_ && !sizeChanged_ && !stopping()) {
                    if (auto fresh = source_.freshFrame(2000)) feed(*fresh);
                    if (upPending_ || !auto_) return;
                }
            } else {
                return;
            }
        } else if ((!opts_.blindVisits || now > blindUntil_) &&
                   now - stepSentAt_ >= int64_t(responseWaitMs()) * patience_) {
            releaseHeld(false);
        } else {
            return;
        }
        if (capped_ || sizeChanged_ || !auto_) return;
    }
    if (phase_ == Phase::Settle && onItsWay(now)) return;
    if (stepFirstMoveAt_ >= 0) {
        const bool quiet = opts_.restQuietMs > 0 && lastMoveAt_ >= 0 && now - lastMoveAt_ >= opts_.restQuietMs && now - lastFrameAt_ >= opts_.restQuietMs;
        const bool rested = lastStill_ && stillRun_ >= opts_.restFrames && now - lastMoveAt_ >= opts_.settleMs;
        const bool timedOut = now - stepSentAt_ >= opts_.stepTimeoutMs;
        if (rested || quiet || timedOut) {
            const bool measuring = phase_ == Phase::Settle && stepNotches_ > 0 && stats_.pxPerNotch <= 0;
            // A slow desktop can repeat the first few pixels of a notch before
            // drawing the rest (#3612). On a late reply even doubling the
            // step is risky. On a prompt reply guard only larger jumps so
            // ordinary two- and three-notch steps keep their pace.
            const int response = int(stepFirstMoveAt_ - stepSentAt_);
            const int jump = response > opts_.settleMs ? 2 : 4;
            const bool largeJump = measuring && opts_.maxNotches >= jump && double(jump) * stepMoved_ <= height_ * opts_.stepFraction;
            // On a slow stream the later steps can split too. Don't charge
            // the missing part to the next step when this one hasn't even
            // reached the lower measurement bound in settled().
            const bool partial = phase_ == Phase::Settle && response > opts_.settleMs &&
                                 stepMoved_ < 0.7 * stepNotches_ * stats_.pxPerNotch;
            // Leave time for the fresh frame below even when the response
            // window spans the entire step on a change-only stream.
            if ((largeJump || partial) && stepMoved_ > 0 && now - stepSentAt_ < opts_.stepTimeoutMs - opts_.settleMs &&
                now - stepFirstMoveAt_ <= responseWaitMs(response)) return;
            // The step that measures the distance per notch rests only where
            // the screen shows it: no frame for a while is also a source that
            // stalled while the page went on. A starved X server's grabs
            // stalled 80 ms in every 100; the first step was taken as settled
            // after its first frame, at 27 px a notch instead of 100, the next
            // went 8 notches, past what a frame can follow, and the page was
            // lost (#1535). It waits for a fresh frame, no longer than the
            // step has left. Only a frame that proves the page still measures
            // the distance (settled); a step whose time runs out without one,
            // with frames or none, settles unmeasured and a later step
            // measures again. Later steps keep the distance within bounds of
            // the first one. A step sent from a rest nothing proved measures
            // nothing, but it asks for the frame too: that frame proves the
            // rest the next step measures from. Without it, on a stream that
            // sends only changes, every step after one that settled unmeasured
            // began unproved, and the whole capture went one notch a step
            // (#2000: 78 steps for 24 after a 3.5 s stall).
            if (measuring && quiet && !rested && !timedOut) {
                const int64_t movedAt = lastMoveAt_;
                const int wait = int(std::min<int64_t>(opts_.freshAtDoneMs > 0 ? opts_.freshAtDoneMs : 1500, opts_.stepTimeoutMs - (now - stepSentAt_)));
                auto fresh = source_.freshFrame(std::max(1, wait));
                if (fresh) feed(*fresh);
                if (!auto_ || phase_ != Phase::Settle || lastMoveAt_ != movedAt) return;  // it moved on: not at rest yet
                if (fresh && lastProvedStill_) settled(clock_.nowMs());
                return;  // no frame, or one that proves nothing: wait on, until the step's time is up
            }
            if (quiet && !lastSkipped_) ownWay_.still = true;  // a stream that sends only changes
            settled(now);
            return;
        }
        // Most of the step has moved: the next goes now. A browser's smooth
        // scroll eases out for half a second and more; the frames of its tail
        // and of the next step overlap as well as any.
        const double expected = std::abs(stepNotches_) * stats_.pxPerNotch;
        if (phase_ == Phase::Settle && opts_.nextAtShare > 0 && stillSteps_ == 0 && expected > 0 && double(stepMoved_) >= opts_.nextAtShare * expected && tracker_->state() != TrackState::Lost) {
            stats_.maxResponseMs = std::max(stats_.maxResponseMs, int(stepFirstMoveAt_ - stepSentAt_));
            if (stepCap_ > 0 && ++goodSteps_ >= 6) stepCap_ = 0;
            restedBefore_ = false;
            phase_ = Phase::Step;
            nextStepAt_ = now + opts_.stepGapMs;
        }
        return;
    }
    // While lost the tracker looks for the frame in the whole image and may
    // take a second a frame: a step back is judged on a few frames, not a time.
    if (phase_ == Phase::Recover && (now - stepSentAt_ < std::max<int64_t>(responseWaitMs(), opts_.recoverWaitMs) || framesSinceStep_ < 3)) {
        if (now - stepSentAt_ < 4 * int64_t(opts_.recoverWaitMs)) return;
    }
    // A second notch sent before the first frame arrives would mix both
    // answers into the initial measurement. Give only the first probe the
    // same extra patience as a retry at the end of the page.
    const bool firstProbe = phase_ == Phase::Settle && stats_.steps - stats_.toTopSteps == 1;
    if (now - stepSentAt_ < int64_t(responseWaitMs()) * (firstProbe ? 2 : patience_)) return;
    // A page that redraws once per step has shown the step only in a frame
    // left out as the visit's (#2820). The pointer is off the page now: one
    // look at the screen before the step counts as still. Done, Cancel or the
    // mouse may have come meanwhile, so the loop goes round first.
    if (leftOutAt_ >= 0 && now <= blindUntil_) return;
    if (const int64_t leftOutAt = std::exchange(leftOutAt_, -1); leftOutAt >= 0) {
        if (auto fresh = source_.freshFrame(2000)) feed(*fresh);
        // It moved in the frame left out, not now: the wait is no answer time.
        if (stepFirstMoveAt_ >= 0) stepFirstMoveAt_ = lastMoveAt_ = std::max(leftOutAt, stepSentAt_);
        return;
    }
    stillStep(now);
}

// Whether the last frame may have shown the page on its way through the step
// (#4592). The step isn't over then, though no frame comes any more on a screen
// that sends only changes: once the page would have gone on, a fresh frame tells.
bool ScrollSession::onItsWay(int64_t now) {
    if (passingSince_ < 0 || now - stepSentAt_ >= opts_.stepTimeoutMs) return false;
    if (now - passingSince_ < scroll::kStepPassesMs) return true;
    auto fresh = source_.freshFrame(500);
    if (!fresh) passingSince_ = -1;
    else feed(*fresh);
    return bool(fresh);
}

void ScrollSession::startRecover() {
    // Lost again and again with the image no taller: whatever the tracker
    // says it found in between was no way on (a page that keeps laying
    // itself out, a picture it cannot hold). The user takes it from here.
    if (phase_ != Phase::Recover && ++recoversWithoutGrowth_ > opts_.recoverTries) {
        recoversWithoutGrowth_ = 0;
        handBack(HandBack::Lost);
        return;
    }
    // Back by the last forward step, again at every try: the tracker finds
    // that picture in the image.
    if (phase_ != Phase::Recover) backNotches_ = std::max(1, std::abs(stepNotches_));
    phase_ = Phase::Recover;
    unfitSteps_ = 0;
    ++stats_.stepsBack;
    const int notches = -backNotches_;
    framesSinceStep_ = 0;
    stepSentAt_ = clock_.nowMs();
    stepNotches_ = notches;
    stepMoved_ = 0;
    lastStepMove_ = 0;
    stepFirstMoveAt_ = lastMoveAt_ = -1;
    lastStill_ = false;
    stillRun_ = 0;
    pending_ = stats_.pxPerNotch > 0 ? notches * stats_.pxPerNotch : 0;
    owed_ = asked_ = 0;
    cutShort_ = false;
    if (!visit(notches)) { stepSentAt_ = -1; pending_ = 0; if (auto_) phase_ = Phase::Step; }
}

// A step is over: what it owed is dropped, and the tracker forgets what the
// hints since its last placed frame still hold, or the next step's hints add
// to them (#1543's review). Not while lost: then that sum is where the page
// went.
void ScrollSession::dropOwed() {
    pending_ = 0;
    if (tracker_->state() == TrackState::Lost) return;
    // The step's last frame was skipped (one frame: the tracker is not lost
    // yet), so the tracker's reference has not advanced and where the page
    // went since it is not known. What the hints said stays with the tracker,
    // and with the session's chain, and the next step's add to it. Dropped, a
    // step that moved unseen leaves the next frame a step short, and on content
    // that repeats every step that is a place that fits: the image lost a
    // period (CodeRabbit on #1536). After a frame placed or taken still they
    // are dropped, as before: a step that moved nothing must not add to the
    // next (#1544).
    if (lastSkipped_) return;
    tracker_->forgetHints();
    emitted_ = 0;
    attributed_ = 0;
    chainHinted_ = true;
}

void ScrollSession::settled(int64_t now) {
    if (stepFirstMoveAt_ >= 0) stats_.maxResponseMs = std::max(stats_.maxResponseMs, int(stepFirstMoveAt_ - stepSentAt_));
    dropOwed();
    // The first distance per notch only from a step that ends on a frame
    // that proves the page still: not one whose time ran out while the page
    // moved on, nor one the tracker let through as still unproved (#1535).
    const bool measure = stepFromRest_ && (stats_.pxPerNotch > 0 || lastProvedStill_);
    restedBefore_ = true;
    cutShort_ = phase_ == Phase::Settle && !lastSkipped_ && endedOnTheWay();
    owed_ = asked_ = 0;
    if (phase_ == Phase::Settle) topUndrawn_ = false;
    if (phase_ == Phase::Settle && measure && stepNotches_ > 0 && stepMoved_ > 0) {
        const double sample = double(stepMoved_) / stepNotches_;
        // A short step (the last, partial one at the end) keeps the distance per
        // notch, and so does one that moved far more than a notch can: a page
        // that laid itself out anew during the step (GitHub in Chrome gave
        // 540 px for a notch of 180, and every later step was one notch).
        if (stats_.pxPerNotch <= 0 || (sample >= 0.7 * stats_.pxPerNotch && sample <= 1.5 * stats_.pxPerNotch)) stats_.pxPerNotch = sample;
        // How long the step took. Not where one movement was seen, after a late
        // pointer answer: the page may have been at rest long before.
        if (lastMoveAt_ >= 0 && (answerLateMs_ == 0 || lastMoveAt_ > stepFirstMoveAt_)) {
            animationMs_ = std::clamp(std::max(int(0.7 * animationMs_), int(lastMoveAt_ - stepSentAt_ + answerLateMs_)), 120, 1500);
            if (stepFirstMoveAt_ >= 0)
                holdAnimMs_ = std::clamp(std::max(int(0.7 * holdAnimMs_), int(lastMoveAt_ - stepFirstMoveAt_)), 0, 250);
        }
    }
    fitsAfter_ = std::clamp(unfitSteps_, fitsAfter_, 6);
    unfitSteps_ = 0;
    stillSteps_ = 0;
    patience_ = 1;
    if (tracker_->state() == TrackState::Lost) {
        if (phase_ == Phase::Recover && ++recoverTries_ >= opts_.recoverTries) { handBack(HandBack::Lost); return; }
        startRecover();
        return;
    }
    if (phase_ == Phase::Recover) {
        // Found again: smaller steps from here.
        recoverTries_ = 0;
        stepCap_ = std::max(1, planNotches() / 2);
        goodSteps_ = 0;
    } else if (stepCap_ > 0 && ++goodSteps_ >= 6) {
        stepCap_ = 0;
    }
    phase_ = Phase::Step;
    nextStepAt_ = now + opts_.stepGapMs;
}

void ScrollSession::stillStep(int64_t now) {
    unplacedNotches_ = 0;
    dropOwed();
    if (phase_ == Phase::Recover) {
        if (tracker_->state() != TrackState::Lost) { recoverTries_ = 0; phase_ = Phase::Step; nextStepAt_ = now; return; }
        if (++recoverTries_ >= opts_.recoverTries) { handBack(HandBack::Lost); return; }
        startRecover();
        return;
    }
    if (tracker_->state() == TrackState::Lost) {
        startRecover();
        return;
    }
    // The picture moved, but only to the page's top (account): this step says nothing of the page's end. The image
    // grows with every such jump, so they come to an end.
    if (lastMoveAt_ >= 0) {
        phase_ = Phase::Step;
        nextStepAt_ = now + opts_.stepGapMs;
        return;
    }
    unfitSteps_ = lastProvedStill_ ? 0 : unfitSteps_ + 1;
    if (!movedDown_) {
        // Nothing has scrolled under the wheel yet: two single notches at each of its points,
        // except when step 1 in a margin moved only a side pane (#4556, #4782) or an inside
        // margin moved nothing (wallpaper / WM gap), jumping straight to the centre right away.
        const int limit = wheelAt_ == 0 && (startedInInsideMargin() || sidePaneStep_) ? 1 : 2;
        if (++triesHere_ >= limit) {
            triesHere_ = 0;
            if (++wheelAt_ >= centreIndex() + 3) {
                wheelAt_ = 0;
                if (std::exchange(skippedSidePane_, false) && !movedYet_) {
                    sidePaneStep_ = false;
                    acceptSidePane_ = true;
                    stillSince_ = false;
                    phase_ = Phase::Step;
                    stepSentAt_ = -1;
                    stepNotches_ = 0;
                    if (!preSidePane_.empty() && preSidePaneW_ == width_ && preSidePaneH_ == height_) {
                        canvas_.clear();
                        tracker_ = std::make_unique<scroll::ScrollTracker>(canvas_, opts_.tracker);
                        if (!opts_.excluded.empty()) tracker_->setExcluded(opts_.excluded);
                        opening_ = {};
                        ownWay_ = {};
                        const FrameView saved{preSidePane_.data(), preSidePaneW_, preSidePaneH_, std::ptrdiff_t(preSidePaneW_) * 4};
                        feedTracker(saved, now);
                        std::vector<uint8_t>{}.swap(preSidePane_);
                        if (const auto fresh = source_.freshFrame(2000)) feedTracker(fresh->view, fresh->timestampMs);
                    }
                    nextStepAt_ = clock_.nowMs();
                    return;
                }
                handBack(HandBack::NoMovement);
                return;
            }
            // Step 1 in a margin moved only a side pane (#4556, #4782): re-anchor the
            // tracker on the current screen so the shifted side pane is never stitched
            // as vertical movement before the centre step turns the main page.
            if (wheelAt_ == centreIndex() && sidePaneStep_) {
                skippedSidePane_ = true;
                if (tracker_->totals().placed <= 1) {
                    sidePaneStep_ = false;
                    if (width_ > 0 && height_ > 0 && canvas_.bottom() - canvas_.top() == height_) {
                        preSidePaneW_ = width_;
                        preSidePaneH_ = height_;
                        preSidePane_.resize(size_t(width_) * size_t(height_) * 4);
                        for (int y = 0; y < height_; ++y) {
                            if (!canvas_.readRow(canvas_.top() + y, &preSidePane_[size_t(y) * size_t(width_) * 4])) {
                                std::vector<uint8_t>{}.swap(preSidePane_);
                                break;
                            }
                        }
                    }
                    canvas_.clear();
                    tracker_ = std::make_unique<scroll::ScrollTracker>(canvas_, opts_.tracker);
                    if (!opts_.excluded.empty()) tracker_->setExcluded(opts_.excluded);
                    opening_ = {};
                    ownWay_ = {};
                    if (const auto fresh = source_.freshFrame(2000)) feedTracker(fresh->view, fresh->timestampMs);
                }
            }
        }
        stillSince_ = triesHere_ > 0;  // another wheel point says nothing of this one
        phase_ = Phase::Step;
        nextStepAt_ = now;
        return;
    }
    stillSince_ = true;
    ++stillSteps_;
    if (stillSteps_ >= 2 && !inMargin() && wheelAt_ != centreIndex()) {
        // Still twice, but only here: the wheel may be over a part
        // that scrolls by itself once the page has moved (Python's
        // documentation has a side bar that sticks and then takes the wheel
        // at the left edge; a false end at 1,071 of 110,440 px, 2026-11-14).
        // The end is proved at the centre, which keeps the wheel from here on.
        proveEndAt(centreIndex(), now);
        return;
    }
    // What the second step in the margin is compared with (lookAtEnd).
    if (stillSteps_ == 1 && inMargin()) {
        if (seenDigest_.empty())
            if (const auto fresh = source_.freshFrame(2000)) digestRows(fresh->view, seenDigest_);
        marginDigest_ = seenDigest_;
    }
    if (stillSteps_ >= 2) { lookAtEnd(); return; }
    // Once more, one notch with twice the patience: a busy page may answer late.
    patience_ = 2;
    phase_ = Phase::Step;
    nextStepAt_ = now + opts_.stepGapMs;
}

void ScrollSession::proveEndAt(int point, int64_t now) {
    wheelAt_ = point;
    provesEnd_ = true;
    stillSince_ = false;  // no lost step: the wheel may have been over another part
    stillSteps_ = 0;
    patience_ = 1;
    phase_ = Phase::Step;
    nextStepAt_ = now + opts_.stepGapMs;
}

void ScrollSession::lookAtEnd() {
    const bool answered = std::exchange(answered_, false);  // in the proof just made, no earlier one
    // The end of the page: twice the page did not move after a step. The
    // screen itself must agree, not only the stream: a stream that sent
    // nothing then (damage-driven, the screen still) has no frame from
    // after the steps, and one that went stale sends its last picture
    // again with new times (KWin resent it every second while Chrome went
    // on scrolling). Every end is taken from a fresh frame of the screen
    // (CodeRabbit on #1528).
    auto fresh = source_.freshFrame(2000);
    if (!fresh) {
        stats_.lastError = putgd::strings::record::scroll_session::the_frame_source_gave_no().toStdString();
        handBack(HandBack::NoMovement);
        return;
    }
    lastShowedStill_ = false;  // an ignored frame cannot confirm the previous one
    feed(*fresh);
    if (stepFirstMoveAt_ >= 0) { stillSteps_ = 0; return; }  // it had moved after all: settle as usual
    // Only a frame that shows the page where it was proves the end. A
    // stream that went quiet while the page moved (the restarted stream's
    // first frame came 56 s later showing the page elsewhere: a GitHub
    // pull request in Chrome ended at 37,096 of 44,491 px, 2026-11-14)
    // proves nothing.
    if (!lastShowedStill_) {
        stillSteps_ = 0;
        patience_ = 1;
        if (tracker_->state() == TrackState::Lost) startRecover();
        else { phase_ = Phase::Step; nextStepAt_ = clock_.nowMs(); }
        return;
    }
    // In a margin of the page the wheel may be over a part that scrolls by itself
    // too, but there it is seen: the step changed something on the screen, and the
    // end is proved at the centre. Where nothing changed, and the page's last step
    // was cut short, the page is at its end, and no box at the centre is turned
    // (#4583). Else a side bar may have kept the wheel to itself (Python's in
    // Chrome), and the page's other margin has to stand still as well.
    if (inMargin()) {
        digestRows(fresh->view, scratchDigest_);
        const int changed = differingRows(scratchDigest_, marginDigest_);
        const bool stands = lastProvedStill_ && changed <= samePictureRows;
        std::swap(scratchDigest_, marginDigest_);
        const bool cut = cutShort_ || endedOnTheWay();
        if (opts_.onMarginEnd) opts_.onMarginEnd(lastProvedStill_, changed, cut);
        if (!stands || (!provesEnd_ && !cut)) {
            proveEndAt(stands && wheelAt_ == 0 ? otherMarginIndex() : centreIndex(), clock_.nowMs());
            return;
        }
    }
    // A fallback NoMovement keeps the reference because the new
    // picture could not be placed. Further wheel steps risk losing
    // more of the page. Leave Done and Cancel to the user (#2626).
    // Nor is it the end where the way to the top moved the page and no step
    // down does: the page has stopped answering (#2725).
    if ((!lastProvedStill_ || !movedYet_) && !lastFrameBlank_) {
        // Calc at 125% draws every row at its place on the screen in that place's
        // own shades: only after four notches does the sheet fit again, and how far one
        // moves it is never known. As many as it took before are still sent, one at a time (#4650).
        if (movedYet_ && stats_.pxPerNotch <= 0 && unfitSteps_ > 0 && unfitSteps_ <= fitsAfter_) {
            phase_ = Phase::Step;
            nextStepAt_ = clock_.nowMs();
            return;
        }
        handBack(HandBack::NoMovement);
        return;
    }
    // Where a still step was followed by movement before, standing still does
    // not prove the end: the page has to answer the wheel as well (#3229).
    if (missedStep_ && !answered && !lastFrameBlank_) {
        if (proofs_ >= proofRounds) handBack(HandBack::NoMovement);
        else startProof(fresh->view);
        return;
    }
    // Frames that show nothing move nothing either: a blank stretch taller
    // than the region looks like the end, and the wheel may still be moving
    // the page under it. Not called the end of the page then (the capture
    // stops, as it cannot follow), and the result says so.
    if (lastFrameBlank_) stats_.endBlank = true;
    else stats_.reachedEnd = true;
    pageEnd_ = true;
    // Not a frame from after a proof, which may show more than the page.
    screen_ = proofs_ > 0 ? keptScreen() : fresh->view;
    phase_ = Phase::Off;
}

// The page must answer a step up and, one notch more down, come back to the
// picture it stood at. Not at its end it goes on by that notch. It takes its
// steps in order, so a late answer to the one before shows here too. None of
// these frames go to the tracker: what a page shows only on the way up (a
// header that comes back) stays out of the image.
void ScrollSession::startProof(const FrameView& end) {
    keepScreen(end);
    digestRows(end, endDigest_);
    watched_ = endDigest_;
    ++proofs_;
    // An ordinary step, and more each time it goes unanswered. With the notch
    // more it stays below the region's height, where Qt cuts a turn off.
    proofNotches_ = proofs_;
    if (stats_.pxPerNotch > 0) {
        const int step = std::clamp(int(height_ * opts_.stepFraction / stats_.pxPerNotch), 1, opts_.maxNotches);
        proofNotches_ = std::max(1, std::min(step * proofs_, int(0.9 * height_ / stats_.pxPerNotch) - 1));
        // Not a step after which a page that repeats looks the same.
        while (proofNotches_ > 1 && tracker_->repeatsAt(int(std::lround(proofNotches_ * stats_.pxPerNotch)))) --proofNotches_;
    }
    proofBack_ = false;
    proofSentAt_ = -1;
    phase_ = Phase::Prove;
}

void ScrollSession::proofTick() {
    const int64_t now = clock_.nowMs();
    if (proofSentAt_ < 0) {
        // GTK 4 on Plasma gives the first 100 px up to the edge it was
        // scrolled past, more than a small region's step, unless told that the wheel rests.
        if (proofs_ > 1 && !proofBack_ && injector_.rest() && !pump(opts_.settleMs * 2)) return;
        if (interrupted() || pausedNow()) return;
        proofSentAt_ = clock_.nowMs();
        patience_ = proofBack_ ? 1 : proofs_;
        // Unanswered, the step up may have been lost: one notch cannot take the page out of sight.
        if (!visit(!proofBack_ ? -proofNotches_ : answered_ ? proofNotches_ + 1 : 1)) proofSentAt_ = -1;
        unplacedNotches_ = 0;
        return;
    }
    // As for any step: a page that redraws once has shown it only in a frame left out (#2820).
    if (now <= blindUntil_) return;
    const auto look = [&] {
        leftOutAt_ = -1;
        if (auto fresh = source_.freshFrame(2000)) feed(*fresh);
    };
    if (leftOutAt_ >= 0) { look(); return; }
    const auto away = [&] { return differingRows(watched_, endDigest_) > samePictureRows; };
    const bool rested = changedAt_ < 0 || now - changedAt_ >= std::clamp(2 * stats_.maxResponseMs, opts_.settleMs, opts_.responseMs);
    const bool late = now - proofSentAt_ >= std::min(opts_.responseMaxMs, responseWaitMs() * patience_);
    if (!proofBack_) {
        // What the pointer lit up on its way in, before the wheel, is no answer.
        const auto answered = [&] { return changedAt_ >= 0 && away(); };
        if (!late && !(answered() && rested)) return;
        if (!answered()) look();  // the stream may have gone quiet: the screen itself
        // Nor is a video that plays on.
        answered_ = answered() && (rested || looksLikeVerticalScroll(watched_, endDigest_));
        proofBack_ = true;
        proofSentAt_ = -1;
        return;
    }
    if (answered_ && rested && !away()) {
        stats_.reachedEnd = true;
        pageEnd_ = true;
        screen_ = keptScreen();
        phase_ = Phase::Off;
        return;
    }
    if (!late) return;
    // Not answered, or not back where it was: the tracker says where the page is now.
    phase_ = Phase::Settle;
    afterProof_ = true;
    stepSentAt_ = now;
    stepNotches_ = 1;
    stepFromRest_ = false;
    stepMoved_ = lastStepMove_ = 0;
    stepFirstMoveAt_ = lastMoveAt_ = -1;
    upSinceStep_ = 0;
    upPending_ = false;
    patience_ = 1;
    lookAtEnd();
}

// The way to the top (fromTop): the frames are not the image's, so only
// their digests are compared; the image starts again at the top.
void ScrollSession::observeToTop(const FrameView& view, int64_t t) {
    digestRows(view, scratchDigest_);
    toTopRows_ = view.height;
    // Invalidate stale moved-band evidence whenever a coordinate's content
    // changes (e.g., fixed chrome appearing over rows that previously scrolled),
    // and record only content proved to arrive via a nonzero vertical page
    // displacement `dy` during an active upward wheel step (#2510).
    if (toTopMovedBands_.size() == scratchDigest_.size() && toTopMovedDigest_.size() == scratchDigest_.size()) {
        for (size_t i = 0; i < scratchDigest_.size(); ++i)
            if (toTopMovedBands_[i] && scratchDigest_[i] != toTopMovedDigest_[i]) toTopMovedBands_[i] = 0;
    } else if (!toTopMovedBands_.empty()) {
        toTopMovedBands_.clear();
        toTopMovedDigest_.clear();
    }
    if (toTopSent_ >= 0 && !digest_.empty() && digest_.size() == scratchDigest_.size()) {
        const int dy = findVerticalShift(scratchDigest_, digest_);
        if (dy != 0) {
            toTopMoved_ = true;
            const int rows = int(scratchDigest_.size() / kToTopBands);
            if (toTopMovedBands_.size() != scratchDigest_.size()) {
                toTopMovedBands_.assign(scratchDigest_.size(), 0);
                toTopMovedDigest_.assign(scratchDigest_.size(), 0);
            }
            for (int y = 1; y < rows; ++y) {
                const int py = y + dy;
                const size_t row = size_t(y) * kToTopBands;
                if (py < 0 || py >= rows) continue;
                const size_t prow = size_t(py) * kToTopBands;
                for (int b = 0; b < kToTopBands; ++b) {
                    const uint64_t cv = scratchDigest_[row + size_t(b)];
                    // Reject stationary bands (including periodic fixed chrome
                    // whose period divides dy) and ambiguous periodic bands
                    // that repeat at dy within the same frame (#2510).
                    if (cv == digest_[row + size_t(b)] || cv == scratchDigest_[prow + size_t(b)]) {
                        toTopMovedBands_[row + size_t(b)] = 0;
                        continue;
                    }
                    if (cv == digest_[prow + size_t(b)] && cv != scratchDigest_[(size_t(y) - 1) * kToTopBands + size_t(b)]) {
                        toTopMovedBands_[row + size_t(b)] = 1;
                        toTopMovedDigest_[row + size_t(b)] = cv;
                    }
                }
            }
        }
    }
    if (toTopSent_ < 0 && toTopAnimUntil_ >= 0 && t >= toTopAnimObserveFrom_) {
        if (toTopAnimBase_.empty()) {
            toTopAnimBase_ = scratchDigest_;
            toTopAnimMask_.assign(scratchDigest_.size(), 0);
            toTopAnimFrames_ = 1;
            toTopAnimFailed_ = false;
        } else if (scratchDigest_.size() == toTopAnimBase_.size()) {
            ++toTopAnimFrames_;
            if (!digest_.empty() && digest_.size() == scratchDigest_.size() &&
                looksLikeVerticalScroll(scratchDigest_, digest_)) {
                toTopAnimFailed_ = true;
            } else {
                for (size_t i = 0; i < scratchDigest_.size(); ++i)
                    if (scratchDigest_[i] != toTopAnimBase_[i] ||
                        (digest_.size() == scratchDigest_.size() && scratchDigest_[i] != digest_[i]))
                        toTopAnimMask_[i] = 1;
            }
        }
    } else if (!digest_.empty() && toTopSent_ >= 0) {
        const bool diffNow = differingRows(scratchDigest_, digest_, &toTopAnim_) > samePictureRows;
        const bool maskScrolled = !diffNow && !toTopAnim_.empty() && digest_.size() == scratchDigest_.size() &&
                                  looksLikeVerticalScroll(scratchDigest_, digest_);
        if (diffNow || maskScrolled) {
            if (!toTopChanged_) toTopFirstAt_ = t;
            toTopChanged_ = true;
            toTopChangedAt_ = changedAt_ = t;
            if (maskScrolled) toTopMaskScrolled_ = true;
        }
    }
    prevDigest_ = digest_;
    std::swap(digest_, scratchDigest_);
    keepScreen(view);
}

void ScrollSession::keepScreen(const FrameView& view) {
    lastPixelsW_ = view.width;
    lastPixelsH_ = view.height;
    lastPixels_.resize(size_t(view.width) * view.height * 4);
    for (int y = 0; y < view.height; ++y) std::memcpy(&lastPixels_[size_t(y) * view.width * 4], view.row(y), size_t(view.width) * 4);
}

void ScrollSession::toTopTick() {
    const int64_t now = clock_.nowMs();
    if (toTopSent_ < 0) {
        if (now - toTopStart_ >= opts_.toTopLimitMs) { endToTop(false, putgd::strings::record::scroll_session::the_page_was_still_scrolling().toStdString()); return; }
        if (toTopAnimUntil_ >= 0) {
            if (now < toTopAnimUntil_) return;
            if (toTopAnimFrames_ == 1 && now < toTopAnimMaxUntil_) return;
            toTopAnimUntil_ = -1;
            toTopAnimMaxUntil_ = -1;
            bool anyMasked = false;
            for (uint8_t m : toTopAnimMask_) if (m) { anyMasked = true; break; }
            if (!toTopAnimFailed_ && anyMasked && toTopAnimFrames_ >= 2 &&
                !toTopAnimBase_.empty() && digest_.size() == toTopAnimBase_.size() &&
                everyMaskedColHasEvidence(digest_, toTopAnimBase_, toTopAnimMask_, opts_.tracker.minEvidenceRows,
                                          toTopMoved_ ? &toTopMovedBands_ : nullptr)) {
                toTopAnim_ = toTopAnimMask_;
                checkDigest_ = digest_;
                toTopStill_ = 0;
                toTopRested_ = now;
            } else if (toTopAnimProbed_) {
                // Either scrolling finished during the pause or kept scrolling
                // vertically: never mask scrolling rows; resume upward steps.
                toTopMoved_ = true;
                toTopStill_ = 0;
                toTopAnim_.clear();
                if (!anyMasked) toTopRested_ = now;
                checkDigest_ = digest_;
                toTopAnimProbed_ = false;
            }
            toTopAnimBase_.clear();
            toTopAnimMask_.clear();
            toTopAnimFrames_ = 0;
            toTopAnimFailed_ = false;
        }
        if (now < nextStepAt_) return;
        if (now - toTopRested_ >= opts_.toTopRestlessMs) { endToTop(false, putgd::strings::record::scroll_session::the_page_never_came_to().toStdString()); return; }
        if (digest_.empty()) return;  // the first look at the screen
        if (checkDigest_.empty()) checkDigest_ = digest_;
        toTopSent_ = now;
        toTopMovedBefore_ = toTopMoved_;
        toTopChanged_ = false;
        toTopChangedAt_ = -1;
        toTopMaskScrolled_ = false;
        toTopTurned_ = false;
        if (!visit(-toTopNotchesNow_)) { toTopSent_ = -1; return; }
        ++stats_.toTopSteps;
        return;
    }
    const auto still = [&] {
        toTopSent_ = -1;
        // The picture is as it was: rows that lit up and went out among others
        // like them only looked scrolled.
        toTopMoved_ = toTopMovedBefore_;
        stillSince_ = true;
        if (toTopNotchesNow_ > opts_.toTopNotches) {
            // A larger step that moved nothing proves nothing: the plain step decides.
            toTopNotchesNow_ = opts_.toTopNotches;
            return;
        }
        if (++toTopStill_ < (toTopLostStep_ ? 4 : 2)) { nextStepAt_ = now + 400; return; }
        // Twice still where no step of the way has moved the page: the wheel
        // may be over a part that takes no wheel, which says nothing of the
        // top. The top is proved only where the wheel is known to move the
        // page, or once every wheel point has been tried (one more still step
        // at each) and moved nothing: a page that does not scroll here, or
        // its top.
        const int points = centreIndex() + 3;
        if (!toTopMoved_ && toTopPointsTried_ < points) {
            ++toTopPointsTried_;
            wheelAt_ = (wheelAt_ + 1) % points;
            stillSince_ = false;  // another wheel point says nothing of this one
            toTopStill_ = 1;
            nextStepAt_ = now;
            return;
        }
        // Twice still: the screen itself must agree, not only the stream.
        auto fresh = source_.freshFrame(2000);
        if (!fresh) { endToTop(false, putgd::strings::record::scroll_session::top_frame_stale().toStdString()); return; }
        feed(*fresh);
        if (phase_ != Phase::ToTop) return;
        const bool freshMoved = differingRows(digest_, checkDigest_, &toTopAnim_) > samePictureRows ||
                                (!toTopAnim_.empty() && checkDigest_.size() == digest_.size() &&
                                 looksLikeVerticalScroll(digest_, checkDigest_));
        if (freshMoved) {
            toTopStill_ = 0;
            toTopMoved_ = true;
            toTopAnim_.clear();
            checkDigest_ = digest_;
            return;
        }
        endToTop(true, {});
    };
    // Until the pointer has been gone for a moment, what it lit up still shows.
    const bool gone = now - visitedAt_ >= opts_.settleMs;
    if (toTopChanged_) {
        const bool rested = gone && now - toTopChangedAt_ >= opts_.settleMs;
        if (!rested && now - toTopSent_ < opts_.stepTimeoutMs) return;
        if (!toTopMaskScrolled_ && differingRows(digest_, checkDigest_, &toTopAnim_) <= samePictureRows) {
            if (rested) toTopRested_ = now;
            still();
            return;
        }
        // If the step timed out without settling and no bands settled to new
        // static content (and frames do not look like vertical scrolling), stop
        // injecting wheel steps and observe during a known-stationary zero-input
        // window before masking any in-place video. Never treat an in-flight
        // step timeout as proof of the top (#2510).
        if (!rested && !toTopMaskScrolled_ && !toTopAnimProbed_ && !prevDigest_.empty() &&
            settledChangedRows(digest_, prevDigest_, checkDigest_) <= samePictureRows &&
            !looksLikeVerticalScroll(digest_, prevDigest_)) {
            toTopSent_ = -1;
            toTopAnimProbed_ = true;
            toTopAnimObserveFrom_ = now + opts_.settleMs;
            toTopAnimUntil_ = now + 2 * opts_.settleMs;
            toTopAnimMaxUntil_ = toTopAnimUntil_ + 400;
            toTopAnimBase_.clear();
            toTopAnimMask_.clear();
            toTopAnimFrames_ = 0;
            toTopAnimFailed_ = false;
            nextStepAt_ = now;
            progress();
            return;
        }
        // It moved: bigger steps while it keeps moving. After a still step
        // at this wheel point that one was lost, and two prove no top any more.
        if (std::exchange(stillSince_, false)) toTopLostStep_ = true;
        if (toTopFirstAt_ >= 0) stats_.maxResponseMs = std::max(stats_.maxResponseMs, int(toTopFirstAt_ - toTopSent_));
        toTopSent_ = -1;
        toTopStill_ = 0;
        toTopMoved_ = true;
        toTopAnim_.clear();
        toTopAnimProbed_ = false;
        toTopMaskScrolled_ = false;
        if (rested) toTopRested_ = now;
        checkDigest_ = digest_;
        toTopNotchesNow_ = std::min(2 * toTopNotchesNow_, std::max(opts_.toTopNotches, opts_.toTopMaxNotches));
        progress();
        return;
    }
    if (now - toTopSent_ < responseWaitMs() || !gone || now <= blindUntil_) return;
    // As for the image's steps: a page that redraws once has shown it only in
    // a frame left out (#2820). It answered then, not now.
    if (const int64_t leftOutAt = std::exchange(leftOutAt_, -1); leftOutAt >= 0) {
        if (auto fresh = source_.freshFrame(2000)) feed(*fresh);
        if (toTopChanged_) toTopFirstAt_ = std::max(leftOutAt, toTopSent_);
        return;
    }
    // The answer to the step before may have come while the pointer was on its way in.
    if (differingRows(digest_, checkDigest_, &toTopAnim_) > samePictureRows) {
        toTopChanged_ = true;
        toTopChangedAt_ = toTopSent_;
        toTopFirstAt_ = -1;
        return;
    }
    toTopRested_ = now;
    still();
}

void ScrollSession::endToTop(bool proved, const std::string& gaveUp) {
    if (phase_ != Phase::ToTop) return;
    const int64_t now = clock_.nowMs();
    stats_.toTopMs = now - toTopStart_;
    stats_.topReached = proved;
    topUndrawn_ = proved && stats_.toTopSteps > 0;
    if (!proved) stats_.toTopGaveUp = gaveUp;
    toTopDone_ = true;
    stillSince_ = false;  // of the way up, not of the image's steps
    // An overscrolled view springs back where the desktop can say the wheel stopped.
    if (stats_.toTopSteps > 0 && auto_ && !stopping() && !pausedNow() && injector_.rest()) pump(opts_.settleMs * 2);
    phase_ = auto_ ? Phase::Step : Phase::Off;
    nextStepAt_ = now;
    // Where no step of the way moved the page, auto-scroll looks for a wheel
    // point that does, from the first.
    if (!toTopMoved_) wheelAt_ = 0;
    resetTracker();
    // A step still under way, as where the mouse takes over: the page glides
    // on, up to 40 notches in a few frames, faster than any two of them can be
    // joined. The image then waits for the page to rest (#3099).
    landing_ = !proved && !stopping() && toTopSent_ >= 0 && toTopTurned_;
    landingChangedAt_ = toTopChanged_ ? toTopChangedAt_ : -1;
    landingResponseMs_ = stats_.maxResponseMs;
    if (landing_ && toTopChanged_ && toTopFirstAt_ >= 0) landingResponseMs_ = std::max(landingResponseMs_, int(toTopFirstAt_ - toTopSent_));
    if (!landing_) beginImage();
    progress(true);
}

// The image starts with the screen as it is now.
void ScrollSession::beginImage() {
    landing_ = false;
    if (lastPixels_.empty()) return;
    const FrameView view{lastPixels_.data(), lastPixelsW_, lastPixelsH_, std::ptrdiff_t(lastPixelsW_) * 4};
    if (!movedDown_) digestRows(view, marginDigest_);
    feedTracker(view, clock_.nowMs());
}

void ScrollSession::observeLanding(const FrameView& view, int64_t t) {
    digestRows(view, scratchDigest_);
    if (differingRows(scratchDigest_, digest_, &toTopAnim_) > samePictureRows) {
        const bool first = std::exchange(landingChangedAt_, t) < 0;
        // Down is the person's own scrolling already: from here the image follows it.
        if (findVerticalShift(scratchDigest_, digest_) > 0) {
            beginImage();
            feedTracker(view, t);
            return;
        }
        if (first) landingResponseMs_ = std::max(landingResponseMs_, int(t - toTopSent_));
    }
    std::swap(digest_, scratchDigest_);
    keepScreen(view);
}

void ScrollSession::landingTick() {
    const auto resting = [&] {
        const int64_t now = clock_.nowMs();
        // A slow browser draws one step in parts, further apart the slower it answers (#3426).
        const int restMs = std::max(opts_.settleMs, int(std::lround(opts_.responseFactor * landingResponseMs_)));
        if (now - toTopSent_ >= opts_.stepTimeoutMs) return true;
        return landingChangedAt_ >= 0 ? now - landingChangedAt_ >= restMs : now - toTopSent_ >= responseWaitMs();
    };
    if (clock_.nowMs() <= blindUntil_ || !resting()) return;
    // The screen itself must agree, not only a stream that sends little.
    // A change that only this frame shows came at a time nobody saw: it says nothing of the page's pace.
    const int response = landingResponseMs_;
    if (auto fresh = source_.freshFrame(500)) feed(*fresh);
    landingResponseMs_ = response;
    if (landing_ && !sizeChanged_ && resting()) {
        beginImage();
        progress(true);
    }
}

void ScrollSession::resetTracker() {
    canvas_.clear();
    tracker_ = std::make_unique<scroll::ScrollTracker>(canvas_, opts_.tracker);
    if (!opts_.excluded.empty()) tracker_->setExcluded(opts_.excluded);
    opening_ = {};
    movedYet_ = false;
    ownBack_ = false;
    ownWay_ = {};
    // Known to move the page under the wheel only where a step of the way did;
    // movement in a margin may have been a side pane, so re-check on step 1 (#4782).
    movedDown_ = toTopMoved_ && !digest_.empty() && !(wheelAt_ == 0 && inMargin());
    sidePaneStep_ = skippedSidePane_ = acceptSidePane_ = false;
    pending_ = 0;
    emitted_ = 0;
    attributed_ = 0;
    chainHinted_ = true;
    holdingStep_ = false;
    settledHint_ = false;
    holdChanged_ = false;
    heldContinuous_ = false;
    holdStillChangeRun_ = 0;
    holdWheelAt_ = -1;
    holdAnimMs_ = 0;
    holdNoted_ = 0;
    holdLastNotedAt_ = -1;
    if (tracker_) tracker_->clearHeld();
    holdPixels_.clear();
    holdBaseDigest_.clear();
    holdPrevDigest_.clear();
    lastFedDigest_.clear();
}

SessionState ScrollSession::state() const {
    if (phase_ == Phase::ToTop) return SessionState::ScrollingToTop;
    if (tracker_->state() == TrackState::Lost) return SessionState::Lost;
    if (auto_) return SessionState::AutoScrolling;
    // Auto-scroll gave up lost and the user has brought the page back where
    // the image finds it: paused (by Lost) until Auto-scroll goes on.
    if (pausedBy_ != HandBack::None) return SessionState::Paused;
    if (!movedYet_) return SessionState::Waiting;
    return SessionState::Following;
}

// Scrolling back finds the page again after any other loss. Here the capture has
// to start below the video, so it is said only while the image holds little
// more than the first screen.
bool ScrollSession::lostToVideo() const {
    return tracker_->state() == TrackState::Lost && opening_.seen() && 2 * tracker_->height() <= 3LL * height_;
}

void ScrollSession::progress(bool force) {
    const auto& totals = tracker_->totals();
    SessionProgress p;
    p.state = state();
    p.driver = auto_ ? Driver::Putgd : Driver::User;
    p.pausedBy = pausedBy_;
    p.lostToVideo = p.state == SessionState::Lost && lostToVideo();
    p.height = endsHere() ? tracker_->heightHere() : tracker_->height();
    p.placed = totals.placed;
    p.skipped = totals.skipped;
    p.steps = stats_.steps;
    p.pixelsPerNotch = stats_.pxPerNotch;
    p.picture = totals.placed > 0 || (landing_ && !lastPixels_.empty());
    p.serial = seenSerial_;
    const int64_t now = clock_.nowMs();
    const bool changed = p.state != shown_.state || p.driver != shown_.driver || p.pausedBy != shown_.pausedBy || p.lostToVideo != shown_.lostToVideo || p.picture != shown_.picture;
    const bool grew = p.height != shown_.height || p.placed != shown_.placed || p.skipped != shown_.skipped || p.steps != shown_.steps;
    if (!force && !changed && !(grew && now - shownAt_ >= 100)) return;
    shown_ = p;
    shownAt_ = now;
    if (opts_.onProgress) opts_.onProgress(p);
}
}
