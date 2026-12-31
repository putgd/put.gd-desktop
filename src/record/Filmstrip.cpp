#include "Filmstrip.h"
#include "ClipExporter.h"
#include "DebugLog.h"
#include "FrameScaler.h"
#include "HwDecode.h"
#include <QFile>
#include <QHash>
#include <QMetaObject>
#include <QMutex>
#include <QMutexLocker>
#include <QThread>
#include <QWaitCondition>
#include <algorithm>
#include <atomic>
#include <deque>
#include <limits>
#include <optional>
#include <vector>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
}
#include "putgd/strings/record.h"

namespace putgd::record {
namespace {
constexpr AVRational microseconds{1, 1000000};
constexpr int maximumTiles = 48;
struct FrameDeleter {
    void operator()(AVFrame* f) const noexcept { av_frame_free(&f); }
};
using FramePtr = std::unique_ptr<AVFrame, FrameDeleter>;

QString avText(int code) { char text[AV_ERROR_MAX_STRING_SIZE] = {}; av_strerror(code, text, sizeof text); return QString::fromUtf8(text); }

bool isSoftwareFrame(const AVFrame* frame) {
    if (!frame || !frame->data[0] || frame->width < 1 || frame->height < 1) return false;
    if (frame->hw_frames_ctx != nullptr) return false;
    if (!frame->buf[0]) return false;
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(AVPixelFormat(frame->format));
    return desc && !(desc->flags & AV_PIX_FMT_FLAG_HWACCEL);
}

qint64 softwareFrameBytes(const AVFrame* frame) {
    if (!isSoftwareFrame(frame)) return 0;
    qint64 bufBytes = 0;
    for (int i = 0; i < AV_NUM_DATA_POINTERS; ++i) {
        if (frame->buf[i] && frame->buf[i]->size > 0) bufBytes += qint64(frame->buf[i]->size);
    }
    for (int i = 0; i < frame->nb_extended_buf; ++i) {
        if (frame->extended_buf && frame->extended_buf[i] && frame->extended_buf[i]->size > 0) {
            bufBytes += qint64(frame->extended_buf[i]->size);
        }
    }
    const int imgBytes = av_image_get_buffer_size(AVPixelFormat(frame->format), frame->width, frame->height, 1);
    return std::max(bufBytes, imgBytes > 0 ? qint64(imgBytes) : qint64(0));
}

bool scaleToPreview(FrameScaler& scaler, const AVFrame* frame, const QSize& sourceSize, int maxEdge, QImage& out) {
    const QSize full = sourceSize.isValid() ? sourceSize : QSize(frame->width, frame->height);
    const QSize size = recording::outputSize(full, maxEdge);
    if (size.isEmpty()) return false;
    const bool sameSize = size.width() == frame->width && size.height() == frame->height;
    return scaler.scale(frame, size, sameSize ? ScaleFilter::Point : ScaleFilter::Area, out);
}

// Bounded cache of preview frames (without covers) for one GOP. Enforces a
// firm byte cap (default 32 MiB) and hard frame ceiling (kMaxCachedFrames = 12),
// storing either pre-scaled RGB32 QImages or compact already-transferred
// software AVFrames (never hardware surfaces) scaled lazily on cache hit.
struct GopFrameCache {
    static constexpr int kMaxCachedFrames = FrameSkimmer::maxGopCacheFrames;

    struct Entry {
        qint64 pts = 0;         // frame->best_effort_timestamp (stream units)
        qint64 minTarget = 0;   // lowest stream target answered by this frame
        QSize sourceSize;       // unscaled video size (for cover/overlay scaling)
        QImage image;           // scaled RGB32 preview image at maxEdge, pre-overlay
        FramePtr swFrame;       // transferred software AVFrame (NEVER hw_frames_ctx) for lazy scale
        qint64 bytes = 0;       // exact image.sizeInBytes() or softwareFrameBytes()
    };

    qint64 maxBytes = FrameSkimmer::defaultGopCacheBytes;
    qint64 keyPos = -1;
    qint64 keyPts = AV_NOPTS_VALUE;
    int maxEdge = 0;
    bool valid = false;
    bool reachedEof = false;
    qint64 totalBytes = 0;
    qint64 peakBytes = 0;
    std::deque<Entry> frames;
    std::vector<qint64> gopPts;  // sorted decoded frame PTS in this GOP (8 B/frame)

    void clear() {
        frames.clear();
        gopPts.clear();
        keyPos = -1;
        keyPts = AV_NOPTS_VALUE;
        maxEdge = 0;
        valid = false;
        reachedEof = false;
        totalBytes = 0;
    }
    void clearImages() {
        frames.clear();
        totalBytes = 0;
        reachedEof = false;
    }
    void setMaxBytes(qint64 bytes) {
        maxBytes = std::max<qint64>(0, bytes);
        if (maxBytes == 0) { clear(); return; }
        while (!frames.empty() && (totalBytes > maxBytes || int(frames.size()) > kMaxCachedFrames)) {
            totalBytes -= frames.front().bytes;
            frames.pop_front();
        }
    }
    int frameCapacity(const QSize& targetSize, qint64 swFrameBytesHint = 0) const {
        if (!targetSize.isValid() || targetSize.isEmpty() || maxBytes <= 0) return 0;
        const qint64 rgbBytes = qint64(targetSize.width()) * qint64(targetSize.height()) * 4;
        if (rgbBytes <= 0) return 0;
        qint64 cap = 0;
        if (swFrameBytesHint > 0 && swFrameBytesHint <= rgbBytes) {
            if (rgbBytes <= maxBytes) {
                cap = 1 + (maxBytes - rgbBytes) / swFrameBytesHint;
            } else if (swFrameBytesHint <= maxBytes) {
                cap = maxBytes / swFrameBytesHint;
            }
        } else if (rgbBytes <= maxBytes) {
            cap = maxBytes / rgbBytes;
        }
        return int(std::clamp<qint64>(cap, 0, kMaxCachedFrames));
    }
    void recordPts(qint64 pts) {
        if (pts == AV_NOPTS_VALUE) return;
        if (gopPts.empty() || pts > gopPts.back()) gopPts.push_back(pts);
    }
    std::optional<qint64> exactWindowStart(qint64 target, int cap) const {
        if (cap <= 0 || gopPts.empty()) return std::nullopt;
        const auto it = std::lower_bound(gopPts.begin(), gopPts.end(), target);
        if (it == gopPts.end()) return std::nullopt;
        const size_t idx = size_t(it - gopPts.begin());
        const size_t start = idx + 1 > size_t(cap) ? idx + 1 - size_t(cap) : 0;
        return gopPts[start];
    }
    // Evict oldest frames from the front before allocating/inserting the next
    // entry so transient memory never exceeds maxBytes or kMaxCachedFrames.
    void reserveSpace(qint64 nextBytes) {
        if (nextBytes <= 0 || nextBytes > maxBytes) return;
        while (!frames.empty()
               && (totalBytes + nextBytes > maxBytes || int(frames.size()) >= kMaxCachedFrames)) {
            totalBytes -= frames.front().bytes;
            frames.pop_front();
        }
    }
    bool pushImage(qint64 pts, qint64 minTarget, const QSize& sourceSize, QImage image) {
        if (pts == AV_NOPTS_VALUE || image.isNull()) return false;
        const qint64 bytes = qint64(image.sizeInBytes());
        if (bytes <= 0 || bytes > maxBytes) return false;
        if (!frames.empty() && pts <= frames.back().pts) return false;
        reserveSpace(bytes);
        totalBytes += bytes;
        peakBytes = std::max(peakBytes, totalBytes);
        frames.push_back({pts, minTarget, sourceSize, std::move(image), FramePtr{}, bytes});
        return true;
    }
    bool pushFrame(qint64 pts, qint64 minTarget, const QSize& sourceSize, FramePtr frame, qint64 bytes = 0) {
        if (pts == AV_NOPTS_VALUE || !frame || !isSoftwareFrame(frame.get())) return false;
        Q_ASSERT(frame->hw_frames_ctx == nullptr);
        if (bytes <= 0) bytes = softwareFrameBytes(frame.get());
        if (bytes <= 0 || bytes > maxBytes) return false;
        if (!frames.empty() && pts <= frames.back().pts) return false;
        reserveSpace(bytes);
        totalBytes += bytes;
        peakBytes = std::max(peakBytes, totalBytes);
        frames.push_back({pts, minTarget, sourceSize, {}, std::move(frame), bytes});
        return true;
    }
    int cachedSwFrameCount() const {
        int count = 0;
        for (const Entry& e : frames) {
            if (e.swFrame && e.swFrame->hw_frames_ctx == nullptr) ++count;
        }
        return count;
    }
    int cachedHwFrameCount() const {
        int count = 0;
        for (const Entry& e : frames) {
            if (e.swFrame && e.swFrame->hw_frames_ctx != nullptr) ++count;
        }
        return count;
    }
    const Entry* find(qint64 target, int edge) const {
        if (!valid || maxEdge != edge || frames.empty()) return nullptr;
        const auto it = std::lower_bound(
            frames.begin(), frames.end(), target,
            [](const Entry& e, qint64 t) { return e.pts < t; });
        if (it != frames.end()) return (it->minTarget <= target && target <= it->pts) ? &*it : nullptr;
        if (reachedEof && target >= frames.back().pts) return &frames.back();
        return nullptr;
    }
};

// One open clip with a video decoder (GPU first, automatic software fallback),
// used by one worker thread.
struct Source {
    explicit Source(const std::atomic_bool* stop) : stop_(stop) {}
    ~Source() { close(); av_packet_free(&packet); }
    Source(const Source&) = delete;
    Source& operator=(const Source&) = delete;

    struct PendingKey {
        qint64 pos = -1;
        qint64 pts = AV_NOPTS_VALUE;
    };

    AVFormatContext* format = nullptr;
    VideoDecoder decoder;
    AVPacket* packet = av_packet_alloc();
    int stream = -1;
    qint64 origin = 0;
    AVRational timeBase{1, 1};
    bool pending = false;  // packet holds a verified key packet not yet sent
    bool drained = false;  // the decoder was sent end of stream; it needs a seek before more
    std::deque<PendingKey> pendingKeys;  // key packets sent to decoder not yet output in PTS order
    qint64 lastSwFrameBytes = 0;
    int lastSwFrameEdge = 0;
    QString path;

    static int interrupted(void* opaque) { return static_cast<const std::atomic_bool*>(opaque)->load() ? 1 : 0; }
    void close() {
        av_packet_unref(packet);
        pending = false;
        drained = false;
        pendingKeys.clear();
        lastSwFrameBytes = 0;
        lastSwFrameEdge = 0;
        decoder.close();
        if (format) avformat_close_input(&format);
        stream = -1;
    }
    // An empty string on success, otherwise what failed; *reason as FrameSkimmer::frameFailed's.
    QString open(const QString& clip, const HwDecodeHooks& hooks = {}, QString* reason = nullptr) {
        close();
        QString unused;QString& why = reason ? *reason : unused;why.clear();
        path = clip;
        format = avformat_alloc_context();
        if (!format) return why = QStringLiteral("unreadable"), putgd::strings::record::failure::clip_open();
        // A closing review window must not wait for a slow open or read.
        format->interrupt_callback = {&Source::interrupted, const_cast<std::atomic_bool*>(stop_)};
        int rc = avformat_open_input(&format, QFile::encodeName(clip).constData(), nullptr, nullptr);
        if (rc < 0) return why = QStringLiteral("unreadable"), putgd::strings::record::filmstrip::cannot_open_the_working_clip_reason(avText(rc));
        if ((rc = avformat_find_stream_info(format, nullptr)) < 0) return why = QStringLiteral("unreadable"), putgd::strings::record::filmstrip::cannot_read_the_working_clip_reason(avText(rc));
        const AVCodec* found = nullptr;
        stream = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, &found, 0);
        if (stream < 0 || !found) return why = QStringLiteral("no_video"), putgd::strings::record::failure::no_video();
        const AVStream* track = format->streams[stream];
        if (const QString error = decoder.open(track, hooks); !error.isEmpty()) return error;
        timeBase = track->time_base;
        origin = track->start_time == AV_NOPTS_VALUE ? 0 : track->start_time;
        return {};
    }
    // Reopens the container at byte 0 without tearing down the active decoder
    // (preserving any GPU context or previous software fallback).
    bool reopenFormat() {
        av_packet_unref(packet);
        pending = false;
        drained = false;
        pendingKeys.clear();
        if (format) avformat_close_input(&format);
        format = avformat_alloc_context();
        if (!format) return false;
        format->interrupt_callback = {&Source::interrupted, const_cast<std::atomic_bool*>(stop_)};
        if (avformat_open_input(&format, QFile::encodeName(path).constData(), nullptr, nullptr) < 0) return false;
        if (avformat_find_stream_info(format, nullptr) < 0) { avformat_close_input(&format); return false; }
        const int best = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (best < 0 || !decoder.context() || format->streams[best]->codecpar->codec_id != decoder.context()->codec_id) {
            avformat_close_input(&format);
            return false;
        }
        stream = best;
        const AVStream* track = format->streams[stream];
        timeBase = track->time_base;
        origin = track->start_time == AV_NOPTS_VALUE ? 0 : track->start_time;
        avcodec_flush_buffers(decoder.context());
        return true;
    }
    qint64 streamTime(qint64 us) const { return origin + av_rescale_q(us, microseconds, timeBase); }
    // The indexed keyframe at or before a stream time, or nullopt when the index
    // has none (the caller then seeks).
    std::optional<qint64> indexedKeyframe(qint64 target) const {
        if (!format || stream < 0) return std::nullopt;
        AVStream* track = format->streams[stream];
        const int at = av_index_search_timestamp(track, target, AVSEEK_FLAG_BACKWARD);
        if (at < 0) return std::nullopt;
        const AVIndexEntry* entry = avformat_index_get_entry(track, at);
        if (!entry) return std::nullopt;
        return entry->timestamp;
    }
    qint64 clipTime(qint64 ts) const { return av_rescale_q(ts - origin, timeBase, microseconds); }
    bool isFirstKeyframe(qint64 keyPts, qint64 keyPos) const {
        if (!format || stream < 0) return false;
        AVStream* track = format->streams[stream];
        const int n = avformat_index_get_entries_count(track);
        if (n <= 0) return false;
        const AVIndexEntry* first = nullptr;
        for (int i = 0; i < n; ++i) {
            const AVIndexEntry* e = avformat_index_get_entry(track, i);
            if (e && (e->flags & AVINDEX_KEYFRAME)) { first = e; break; }
        }
        if (!first) first = avformat_index_get_entry(track, 0);
        if (!first) return false;
        if (keyPos >= 0 && first->pos >= 0 && keyPos <= first->pos) return true;
        return keyPts != AV_NOPTS_VALUE && keyPts <= first->timestamp;
    }
    qint64 estimatedFrameDuration() const {
        if (!format || stream < 0) return 0;
        AVStream* track = format->streams[stream];
        auto usable = [](AVRational r) { return r.num > 0 && r.den > 0 && double(r.num) / r.den <= 240.0; };
        AVRational rate = usable(track->avg_frame_rate) ? track->avg_frame_rate
                        : usable(track->r_frame_rate)   ? track->r_frame_rate
                                                        : av_guess_frame_rate(format, track, nullptr);
        if (!usable(rate)) return 0;
        return std::max<qint64>(1, av_rescale_q(1, av_inv_q(rate), timeBase));
    }
    int readVideo() {
        int status;
        while ((status = av_read_frame(format, packet)) >= 0 && packet->stream_index != stream) av_packet_unref(packet);
        return status;
    }
    // Seeks backward to the keyframe at or before target (stream units) and
    // leaves its packet pending. When the demuxer lands anywhere else (a first
    // Matroska cluster with no cue point overshoots) the clip is reopened and
    // starts from its first packet, as ClipExporter's Input::seekTo does.
    bool seekKey(qint64 target, qint64* keyPtsOut = nullptr, qint64* keyPosOut = nullptr, bool* reopenedOut = nullptr) {
        if (keyPtsOut) *keyPtsOut = AV_NOPTS_VALUE;
        if (keyPosOut) *keyPosOut = -1;
        if (reopenedOut) *reopenedOut = false;
        if (!decoder.context()) return false;
        // A reopen that failed left no container: the file may be readable again by now (#3114).
        if (!format && !reopenFormat()) return false;
        av_packet_unref(packet);
        pending = false;
        drained = false;
        pendingKeys.clear();
        const int sought = av_seek_frame(format, stream, target, AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(decoder.context());
        if (sought >= 0 && readVideo() >= 0 && packet->pts != AV_NOPTS_VALUE && packet->pts <= target && (packet->flags & AV_PKT_FLAG_KEY)) {
            if (keyPtsOut) *keyPtsOut = packet->pts;
            if (keyPosOut) *keyPosOut = packet->pos >= 0 ? packet->pos : -1;
            return pending = true;
        }
        if (!reopenFormat()) return false;
        if (readVideo() < 0 || !(packet->flags & AV_PKT_FLAG_KEY)) return false;
        if (keyPtsOut) *keyPtsOut = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
        if (keyPosOut) *keyPosOut = packet->pos >= 0 ? packet->pos : -1;
        if (reopenedOut) *reopenedOut = true;
        return pending = true;
    }
    // Seeks to the keyframe at or before target and decodes that key packet
    // alone (drained), downscaling on the GPU when available, transferring to
    // system memory, and falling back to software on any hardware failure.
    bool decodeKey(qint64 target, const QSize& targetSize, AVFrame* out, qint64& keyPts) {
        while (true) {
            if (stop_->load()) return false;
            if (!seekKey(target)) return false;
            keyPts = packet->pts;
            int rc = avcodec_send_packet(decoder.context(), packet);
            av_packet_unref(packet);
            pending = false;
            if (rc >= 0) {
                avcodec_send_packet(decoder.context(), nullptr);
                rc = avcodec_receive_frame(decoder.context(), out);
            }
            if (rc >= 0) rc = decoder.transferToSoftware(out, targetSize, false);
            if (rc >= 0) return true;
            av_frame_unref(out);
            if (!decoder.usingHardware() || stop_->load() || !format || stream < 0) return false;
            if (!decoder.fallback(format->streams[stream], "decode_key", rc)) return false;
        }
    }
    // From the pending keyframe (or current decoder position when forward is
    // true) forward to the first frame at or after target (the last frame when
    // the clip ends first), as previewFrame decodes it. Only backward seeks
    // populate the trailing window of preview frames in `gopCache` (compact
    // already-transferred software AVFrames scaled lazily on hit, or pre-scaled
    // QImages when smaller, strictly bounded by gopCache.maxBytes and
    // kMaxCachedFrames), so forward steps and random seeks transfer and scale
    // only the chosen target frame while still recording GOP PTS values
    // (8 B/frame). Falls back silently to software on any hardware error or
    // persistently slow GPU transfer.
    template <typename Abort, typename Yield>
    bool decodeFrame(qint64 target, bool forward, bool movingBackward, bool lastDirectionBackward,
                     int maxEdge, qint64 prevDecoderPts,
                     GopFrameCache& gopCache, FrameScaler& scaler,
                     AVFrame* out, QImage& outImage, QSize& sourceSize, qint64& framePts,
                     int& totalDecodedOut, int& totalScaledOut, int& seeksOut,
                     bool& usedFillWindowOut,
                     const Abort& abort, const Yield& yield,
                     bool& partial, bool& seekFailed, bool& switchedDecoder) {
        bool useForward = forward;
        bool retryFillWindow = false;
        seekFailed = false;
        switchedDecoder = false;
        totalDecodedOut = 0;
        totalScaledOut = 0;
        seeksOut = 0;
        usedFillWindowOut = false;
        while (true) {
            if (abort()) { av_frame_unref(out); outImage = {}; return false; }
            outImage = {};
            av_frame_unref(out);

            qint64 keyPts = gopCache.keyPts;
            qint64 keyPos = gopCache.keyPos;
            bool reopenedToStart = false;
            bool havePrevPts = false;
            qint64 prevPts = 0;
            bool fillWindow = false;

            if (!useForward) {
                ++seeksOut;
                if (!seekKey(target, &keyPts, &keyPos, &reopenedToStart)) {
                    gopCache.clear();
                    seekFailed = true;
                    return false;
                }
                const bool sameKey = (keyPos >= 0 && gopCache.keyPos >= 0)
                    ? (gopCache.keyPos == keyPos)
                    : (keyPts != AV_NOPTS_VALUE && gopCache.keyPts == keyPts);
                const bool sameGop = gopCache.valid && gopCache.maxEdge == maxEdge && sameKey;
                const bool prevGop = (keyPos >= 0 && gopCache.keyPos >= 0)
                    ? (keyPos < gopCache.keyPos)
                    : (keyPts != AV_NOPTS_VALUE && gopCache.keyPts != AV_NOPTS_VALUE && keyPts < gopCache.keyPts);
                const bool prevGopWhileSteppingBack = lastDirectionBackward && movingBackward
                    && gopCache.valid && gopCache.maxEdge == maxEdge && prevGop;
                fillWindow = retryFillWindow || (sameGop && movingBackward) || prevGopWhileSteppingBack;
                retryFillWindow = false;
                if (sameGop) {
                    // Same GOP, earlier window: drop old cached frames first so
                    // peak RSS never spikes, while retaining gopPts for exact windowing.
                    gopCache.clearImages();
                } else {
                    gopCache.clear();
                    gopCache.keyPos = keyPos;
                    gopCache.keyPts = keyPts;
                    gopCache.maxEdge = maxEdge;
                    gopCache.valid = (keyPts != AV_NOPTS_VALUE);
                }
                if (!reopenedToStart && isFirstKeyframe(keyPts, keyPos)) reopenedToStart = true;
            } else {
                havePrevPts = true;
                prevPts = prevDecoderPts;
                if (!gopCache.valid || gopCache.maxEdge != maxEdge) {
                    gopCache.clearImages();
                    gopCache.maxEdge = maxEdge;
                    gopCache.valid = (gopCache.keyPts != AV_NOPTS_VALUE);
                }
            }
            usedFillWindowOut = fillWindow;

            const QSize codecSize = (format && stream >= 0 && format->streams[stream]->codecpar)
                ? QSize(format->streams[stream]->codecpar->width, format->streams[stream]->codecpar->height)
                : QSize();
            const QSize estTargetSize = codecSize.isValid() && !codecSize.isEmpty()
                ? recording::outputSize(codecSize, maxEdge)
                : QSize();
            const qint64 swHint = (lastSwFrameEdge == maxEdge) ? lastSwFrameBytes : 0;
            const int byteCap = gopCache.frameCapacity(estTargetSize, swHint);
            const double lastTransferMs = decoder.lastTransferMs();
            const int latencyCap = lastTransferMs > 0.0
                ? std::clamp(int(std::min(60.0 / lastTransferMs, double(GopFrameCache::kMaxCachedFrames))),
                             4, GopFrameCache::kMaxCachedFrames)
                : GopFrameCache::kMaxCachedFrames;
            const int estCap = std::min(byteCap, latencyCap);
            qint64 cacheFromPts = std::numeric_limits<qint64>::max();
            if (fillWindow && gopCache.valid && gopCache.maxBytes > 0) {
                if (estCap > 0) {
                    if (const auto exact = gopCache.exactWindowStart(target, estCap)) {
                        cacheFromPts = *exact;
                    } else {
                        const qint64 frameDur = estimatedFrameDuration();
                        if (frameDur > 0) {
                            // (estCap - 1) intervals + 1 frame margin for unseen GOPs.
                            const qint64 marginFrames = qint64(estCap);
                            const qint64 span = (marginFrames <= std::numeric_limits<qint64>::max() / frameDur)
                                ? marginFrames * frameDur
                                : std::numeric_limits<qint64>::max();
                            cacheFromPts = (span < std::numeric_limits<qint64>::max()
                                            && target > std::numeric_limits<qint64>::min() + span)
                                ? (target - span)
                                : std::numeric_limits<qint64>::min();
                        } else {
                            cacheFromPts = std::numeric_limits<qint64>::min();
                        }
                    }
                } else if (!estTargetSize.isValid() || estTargetSize.isEmpty()) {
                    cacheFromPts = std::numeric_limits<qint64>::min();
                }
            }

            bool hwError = false;
            const char* hwStep = "decode";
            int hwRc = 0;
            int decodedCount = 0;
            int scaledCount = 0;
            bool reachedEof = false;
            bool haveScaled = false;
            bool outTransferred = false;
            bool pushedLast = false;
            qint64 lastMinTarget = 0;
            const bool have = decodeTo(
                target, maxEdge, havePrevPts, prevPts, keyPts, reopenedToStart,
                cacheFromPts, gopCache, scaler,
                out, outImage, sourceSize, framePts, lastMinTarget, haveScaled, outTransferred, pushedLast,
                decodedCount, scaledCount, reachedEof, abort, yield, partial, hwError, hwStep, hwRc);
            totalDecodedOut += decodedCount;
            totalScaledOut += scaledCount;
            if (abort()) { av_frame_unref(out); outImage = {}; return false; }

            if (!have && !hwError && useForward && reachedEof) {
                // Forward decode from prevDecoderPts hit EOF with no newer
                // frames: prevDecoderPts was already the clip's last frame.
                if (gopCache.valid && gopCache.maxEdge == maxEdge && !gopCache.frames.empty()
                    && gopCache.frames.back().pts == prevDecoderPts) {
                    gopCache.reachedEof = true;
                    const auto& last = gopCache.frames.back();
                    sourceSize = last.sourceSize;
                    framePts = last.pts;
                    if (!last.image.isNull()) {
                        outImage = last.image;
                        return true;
                    }
                    if (last.swFrame && scaleToPreview(scaler, last.swFrame.get(), last.sourceSize, maxEdge, outImage)) {
                        ++totalScaledOut;
                        return true;
                    }
                }
                useForward = false;
                continue;
            }

            if (have && !hwError && !haveScaled) {
                if (!sourceSize.isValid()) sourceSize = QSize(out->width, out->height);
                const QSize targetSize = recording::outputSize(sourceSize, maxEdge);
                int rc = 0;
                if (!outTransferred) {
                    rc = decoder.transferToSoftware(out, targetSize, decodedCount <= 4);
                    if (rc >= 0) outTransferred = true;
                }
                if (rc >= 0) {
                    const qint64 swBytes = softwareFrameBytes(out);
                    if (swBytes > 0) {
                        lastSwFrameBytes = swBytes;
                        lastSwFrameEdge = maxEdge;
                    }
                    if (gopCache.valid && !partial && framePts != AV_NOPTS_VALUE) {
                        const qint64 expectedBytes = (targetSize.isValid() && !targetSize.isEmpty())
                            ? qint64(targetSize.width()) * qint64(targetSize.height()) * 4
                            : 0;
                        if (pushedLast) {
                            // Already cached as a compact software AVFrame (e.g.
                            // EOF reached after refill); scale outImage now.
                            QImage scaled;
                            if (scaleToPreview(scaler, out, sourceSize, maxEdge, scaled)) {
                                ++totalScaledOut;
                                outImage = std::move(scaled);
                                haveScaled = true;
                            }
                        } else if (expectedBytes > 0 && expectedBytes <= gopCache.maxBytes) {
                            gopCache.reserveSpace(expectedBytes);
                            QImage scaled;
                            if (scaleToPreview(scaler, out, sourceSize, maxEdge, scaled)) {
                                ++totalScaledOut;
                                pushedLast = gopCache.pushImage(framePts, lastMinTarget, sourceSize, scaled);
                                outImage = std::move(scaled);
                                haveScaled = true;
                            }
                        } else if (isSoftwareFrame(out) && swBytes > 0 && swBytes <= gopCache.maxBytes) {
                            gopCache.reserveSpace(swBytes);
                            FramePtr cachedFrame(av_frame_alloc());
                            if (cachedFrame && av_frame_ref(cachedFrame.get(), out) >= 0) {
                                pushedLast = gopCache.pushFrame(framePts, lastMinTarget, sourceSize, std::move(cachedFrame), swBytes);
                            }
                        }
                    }
                } else {
                    av_frame_unref(out);
                    hwError = true;
                    hwStep = "transfer";
                    hwRc = rc;
                }
            }

            if (have && !hwError) {
                if (reachedEof && !partial && pushedLast && gopCache.valid && !gopCache.frames.empty()) {
                    gopCache.reachedEof = true;
                }
                if (decoder.hardwareTooSlow() && format && stream >= 0
                    && decoder.fallback(format->streams[stream], "slow_transfer", 0)) {
                    switchedDecoder = true;
                    lastSwFrameBytes = 0;
                    lastSwFrameEdge = 0;
                    gopCache.clear();
                }
                return true;
            }
            if (hwError && decoder.usingHardware() && format && stream >= 0
                && decoder.fallback(format->streams[stream], hwStep, hwRc)) {
                av_frame_unref(out);
                outImage = {};
                lastSwFrameBytes = 0;
                lastSwFrameEdge = 0;
                gopCache.clear();
                useForward = false;
                retryFillWindow = fillWindow;
                switchedDecoder = true;
                continue;
            }
            gopCache.clear();
            return false;
        }
    }
    template <typename Abort, typename Yield>
    bool decodeTo(qint64 target, int maxEdge, bool havePrevPts, qint64 prevPts,
                  qint64 keyPts, bool reopenedToStart, qint64 cacheFromPts,
                  GopFrameCache& gopCache, FrameScaler& scaler,
                  AVFrame* out, QImage& outImage, QSize& sourceSize,
                  qint64& framePts, qint64& lastMinTarget, bool& haveScaled,
                  bool& outTransferred, bool& pushedLast,
                  int& decodedCount, int& scaledCount, bool& reachedEof,
                  const Abort& abort, const Yield& yield,
                  bool& partial, bool& hwError, const char*& hwStep, int& hwRc) {
        partial = false;
        hwError = false;
        decodedCount = 0;
        scaledCount = 0;
        reachedEof = false;
        haveScaled = false;
        outTransferred = false;
        pushedLast = false;
        FramePtr frame(av_frame_alloc());
        bool have = false, done = false, eofSent = false;
        while (!done) {
            if (abort()) return false;
            // The pending key packet (from seekKey) is sent first, then the ones read after it.
            int rc = 0;
            if (pending) pending = false;
            else {
                rc = readVideo();
                if (rc >= 0 && (packet->flags & AV_PKT_FLAG_KEY)) {
                    const qint64 pktKeyPos = packet->pos >= 0 ? packet->pos : -1;
                    const qint64 pktKeyPts = packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
                    if (pktKeyPts != AV_NOPTS_VALUE) {
                        const bool sameAsBack = !pendingKeys.empty()
                            && ((pktKeyPos >= 0 && pendingKeys.back().pos >= 0)
                                ? (pendingKeys.back().pos == pktKeyPos)
                                : (pendingKeys.back().pts == pktKeyPts));
                        if (!sameAsBack) pendingKeys.push_back({pktKeyPos, pktKeyPts});
                    }
                }
            }
            if (rc == AVERROR_EOF) { avcodec_send_packet(decoder.context(), nullptr); drained = true; eofSent = true; }
            else if (rc < 0) return have;
            else {
                rc = avcodec_send_packet(decoder.context(), packet);
                // A full decoder takes the packet again once drained below; dropping
                // it would decode later frames from the wrong reference.
                if (rc == AVERROR(EAGAIN)) pending = true;
                else {
                    av_packet_unref(packet);
                    if (rc < 0) {
                        if (decoder.usingHardware()) { hwError = true; hwStep = "send_packet"; hwRc = rc; }
                        return have;
                    }
                }
            }
            for (;;) {
                rc = avcodec_receive_frame(decoder.context(), frame.get());
                if (rc == AVERROR(EAGAIN)) break;
                if (rc == AVERROR_EOF) { if (eofSent) reachedEof = true; done = true; break; }
                if (rc < 0) {
                    if (decoder.usingHardware()) { hwError = true; hwStep = "receive_frame"; hwRc = rc; }
                    done = true;
                    break;
                }
                ++decodedCount;
                const qint64 pts = frame->best_effort_timestamp;
                if (pts != AV_NOPTS_VALUE) {
                    while (!pendingKeys.empty() && pts >= pendingKeys.front().pts) {
                        const PendingKey pk = pendingKeys.front();
                        pendingKeys.pop_front();
                        gopCache.keyPos = pk.pos;
                        gopCache.keyPts = pk.pts;
                        gopCache.gopPts.clear();
                        gopCache.valid = (pk.pts != AV_NOPTS_VALUE);
                    }
                    if (gopCache.valid) gopCache.recordPts(pts);
                }

                qint64 minTarget = pts;
                if (havePrevPts) {
                    minTarget = (prevPts < std::numeric_limits<qint64>::max()) ? (prevPts + 1) : prevPts;
                } else if (reopenedToStart) {
                    minTarget = std::numeric_limits<qint64>::min();
                } else if (keyPts != AV_NOPTS_VALUE) {
                    minTarget = keyPts;
                }
                if (pts != AV_NOPTS_VALUE && (!havePrevPts || pts > prevPts)) {
                    prevPts = pts;
                    havePrevPts = true;
                }

                const bool hitTarget = (pts != AV_NOPTS_VALUE) && (pts >= target);
                const bool yielded = !hitTarget && yield();
                const QSize rawSize(frame->width, frame->height);
                const QSize dstSize = recording::outputSize(rawSize, maxEdge);
                const qint64 expectedBytes = (dstSize.isValid() && !dstSize.isEmpty())
                    ? qint64(dstSize.width()) * qint64(dstSize.height()) * 4
                    : 0;
                const qint64 minFrameBytes = (dstSize.isValid() && !dstSize.isEmpty())
                    ? qint64(dstSize.width()) * qint64(dstSize.height())
                    : 0;
                const bool canCache = gopCache.valid && pts != AV_NOPTS_VALUE
                    && gopCache.maxBytes > 0
                    && ((expectedBytes > 0 && expectedBytes <= gopCache.maxBytes)
                        || (minFrameBytes > 0 && minFrameBytes <= gopCache.maxBytes));
                const bool wantCacheNow = canCache && !yielded
                    && (pts >= cacheFromPts || hitTarget);

                if (wantCacheNow) {
                    outImage = {};
                    const bool sampleSpeed = hitTarget && decodedCount <= 4;
                    const int trc = decoder.transferToSoftware(frame.get(), dstSize, sampleSpeed);
                    if (trc < 0) {
                        av_frame_unref(frame.get());
                        hwError = true;
                        hwStep = "transfer";
                        hwRc = trc;
                        done = true;
                        break;
                    }
                    const qint64 swBytes = softwareFrameBytes(frame.get());
                    if (swBytes > 0) {
                        lastSwFrameBytes = swBytes;
                        lastSwFrameEdge = maxEdge;
                    }
                    const bool canLazyCache = !hitTarget
                        && isSoftwareFrame(frame.get())
                        && swBytes > 0
                        && swBytes <= gopCache.maxBytes
                        && (expectedBytes <= 0 || swBytes <= expectedBytes);

                    if (canLazyCache) {
                        gopCache.reserveSpace(swBytes);
                        FramePtr cachedFrame(av_frame_alloc());
                        if (cachedFrame && av_frame_ref(cachedFrame.get(), frame.get()) >= 0) {
                            pushedLast = gopCache.pushFrame(pts, minTarget, rawSize, std::move(cachedFrame), swBytes);
                        } else {
                            pushedLast = false;
                        }
                        av_frame_unref(out);
                        av_frame_move_ref(out, frame.get());
                        outTransferred = true;
                        sourceSize = rawSize;
                        framePts = pts;
                        lastMinTarget = minTarget;
                        have = true;
                        haveScaled = false;
                    } else if (expectedBytes > 0 && expectedBytes <= gopCache.maxBytes) {
                        gopCache.reserveSpace(expectedBytes);
                        QImage scaled;
                        if (scaleToPreview(scaler, frame.get(), rawSize, maxEdge, scaled)) {
                            ++scaledCount;
                            pushedLast = gopCache.pushImage(pts, minTarget, rawSize, scaled);
                            av_frame_unref(out);
                            if (hitTarget) {
                                // Retain the single already-transferred software
                                // AVFrame for same-playhead maxEdge switches.
                                av_frame_move_ref(out, frame.get());
                            } else {
                                av_frame_unref(frame.get());
                            }
                            outTransferred = true;
                            outImage = std::move(scaled);
                            sourceSize = rawSize;
                            framePts = pts;
                            lastMinTarget = minTarget;
                            have = true;
                            haveScaled = true;
                        } else {
                            av_frame_unref(out);
                            av_frame_move_ref(out, frame.get());
                            outTransferred = true;
                            outImage = {};
                            sourceSize = rawSize;
                            framePts = pts;
                            lastMinTarget = minTarget;
                            have = true;
                            haveScaled = false;
                            pushedLast = false;
                        }
                    } else if (isSoftwareFrame(frame.get()) && swBytes > 0 && swBytes <= gopCache.maxBytes) {
                        gopCache.reserveSpace(swBytes);
                        FramePtr cachedFrame(av_frame_alloc());
                        if (cachedFrame && av_frame_ref(cachedFrame.get(), frame.get()) >= 0) {
                            pushedLast = gopCache.pushFrame(pts, minTarget, rawSize, std::move(cachedFrame), swBytes);
                        } else {
                            pushedLast = false;
                        }
                        av_frame_unref(out);
                        av_frame_move_ref(out, frame.get());
                        outTransferred = true;
                        outImage = {};
                        sourceSize = rawSize;
                        framePts = pts;
                        lastMinTarget = minTarget;
                        have = true;
                        haveScaled = false;
                    } else {
                        av_frame_unref(out);
                        av_frame_move_ref(out, frame.get());
                        outTransferred = true;
                        outImage = {};
                        sourceSize = rawSize;
                        framePts = pts;
                        lastMinTarget = minTarget;
                        have = true;
                        haveScaled = false;
                        pushedLast = false;
                    }
                } else {
                    av_frame_unref(out);
                    av_frame_move_ref(out, frame.get());
                    outTransferred = false;
                    outImage = {};
                    sourceSize = rawSize;
                    framePts = pts;
                    lastMinTarget = minTarget;
                    have = true;
                    haveScaled = false;
                    pushedLast = false;
                }

                if (hitTarget) {
                    if (eofSent) {
                        // The decoder was already flushed (e.g. a 1-frame clip or
                        // a frame-threaded decoder draining at stream end). Drain
                        // any remaining buffered frames into `frame` (without
                        // transferring or scaling) so `reachedEof` is set only
                        // when this target frame is truly the clip's last frame.
                        bool sawAfterTarget = false;
                        for (;;) {
                            if (abort()) { av_frame_unref(frame.get()); return false; }
                            av_frame_unref(frame.get());
                            const int drainRc = avcodec_receive_frame(decoder.context(), frame.get());
                            if (drainRc == AVERROR_EOF) {
                                reachedEof = !sawAfterTarget;
                                break;
                            }
                            if (drainRc < 0) break;
                            sawAfterTarget = true;
                            const qint64 tailPts = frame->best_effort_timestamp;
                            if (gopCache.valid && tailPts != AV_NOPTS_VALUE
                                && (pendingKeys.empty() || tailPts < pendingKeys.front().pts)) {
                                gopCache.recordPts(tailPts);
                            }
                        }
                        av_frame_unref(frame.get());
                    }
                    done = true;
                    break;
                }
                if (yielded) { partial = true; done = true; break; }
            }
        }
        if (!hwError && decoder.usingHardware() && decoder.hardwareRejected()) {
            hwError = true;
            hwStep = "format_rejected";
            hwRc = 0;
        }
        return have;
    }
private:
    const std::atomic_bool* stop_;
};

// Stops and joins a worker thread; one decode in progress is all it waits for.
template <typename Worker>
void shutdownWorker(Worker& w) {
    {
        QMutexLocker lock(&w.mutex);
        w.quit = true;
        w.wake.wakeAll();
    }
    w.wait();
}
}

// ---- Filmstrip ----

struct Filmstrip::Private final : QThread {
    explicit Private(Filmstrip* o) : owner(o) {}
    ~Private() override { shutdownWorker(*this); }

    Filmstrip* owner;
    mutable QMutex mutex;
    QWaitCondition wake;
    std::atomic_bool quit{false};
    // Guarded by mutex.
    bool openRequested = false, opened = false;
    QString clip;
    qint64 durationUs = 0;
    std::vector<qint64> keyframes;  // sorted, unique, clip time
    QSize tileSize;
    QHash<qint64, QImage> cache;    // keyframe time -> tile at tileSize
    struct Item { qint64 keyframe; QList<qint64> times; };
    std::deque<Item> queue;
    Stats stats;
    HwDecodeHooks decodeHooks;
    QString decoderLabel;

    qint64 keyframeLocked(qint64 t) const {
        const auto next = std::upper_bound(keyframes.begin(), keyframes.end(), t);
        return next == keyframes.begin() ? t : *(next - 1);
    }
    // Emits on the owner's thread, queued.
    void deliver(qint64 requested, qint64 keyframe, const QImage& tile) {
        QMetaObject::invokeMethod(owner, [o = owner, requested, keyframe, tile] { emit o->tileReady(requested, keyframe, tile); }, Qt::QueuedConnection);
    }
    void report(const QString& message) {
        QMetaObject::invokeMethod(owner, [o = owner, message] { emit o->failed(message); }, Qt::QueuedConnection);
    }
    void learnLocked(qint64 keyframe) {
        const auto at = std::lower_bound(keyframes.begin(), keyframes.end(), keyframe);
        if (at == keyframes.end() || *at != keyframe) keyframes.insert(at, keyframe);
    }

    void run() override {
        Source source(&quit);
        FrameScaler scaler;
        FramePtr decoded(av_frame_alloc());
        while (true) {
            Item item;
            QSize size;
            QString clipPath;
            qint64 openDuration = 0;
            HwDecodeHooks hooks;
            bool open = false;
            {
                QMutexLocker lock(&mutex);
                while (!quit && !openRequested && !(opened && !queue.empty())) wake.wait(&mutex);
                if (quit) break;
                if (openRequested) { openRequested = false; clipPath = clip; openDuration = durationUs; hooks = decodeHooks; open = true; }
                else { item = std::move(queue.front()); queue.pop_front(); size = tileSize; }
            }
            if (open) {
                const QString error = source.open(clipPath, hooks);
                if (!error.isEmpty()) {
                    if (!quit) report(error);
                    QMutexLocker lock(&mutex);
                    opened = false;
                    decoderLabel.clear();
                    queue.clear();
                    continue;
                }
                debugLog(QStringLiteral("filmstrip decoder: %1").arg(source.decoder.label()));
                // Matroska reads its cue index on the first seek, not at open:
                // before that the index holds one entry and every time would
                // look like part of the first GOP.
                av_seek_frame(source.format, source.stream, source.streamTime(std::max<qint64>(0, openDuration / 2)), AVSEEK_FLAG_BACKWARD);
                std::vector<qint64> found;
                AVStream* track = source.format->streams[source.stream];
                for (int i = 0, n = avformat_index_get_entries_count(track); i < n; ++i) {
                    const AVIndexEntry* entry = avformat_index_get_entry(track, i);
                    if (entry && (entry->flags & AVINDEX_KEYFRAME)) found.push_back(source.clipTime(entry->timestamp));
                }
                std::sort(found.begin(), found.end());
                found.erase(std::unique(found.begin(), found.end()), found.end());
                QMutexLocker lock(&mutex);
                keyframes = std::move(found);
                decoderLabel = source.decoder.label();
                opened = true;
                continue;
            }
            // A request made while the previous decode ran may have cached it.
            {
                QMutexLocker lock(&mutex);
                const qint64 known = keyframeLocked(item.times.first());
                const auto hit = cache.constFind(known);
                if (hit != cache.constEnd() && size == tileSize) {
                    const QImage tile = *hit;
                    stats.cached += int(item.times.size());
                    lock.unlock();
                    for (const qint64 t : std::as_const(item.times)) deliver(t, known, tile);
                    continue;
                }
            }
            qint64 keyPts = 0;
            const bool decodedOk = source.decodeKey(source.streamTime(std::max<qint64>(0, item.times.first())), size, decoded.get(), keyPts);
            {
                const QString active = source.decoder.label();
                QMutexLocker lock(&mutex);
                if (decoderLabel != active) decoderLabel = active;
            }
            if (!decodedOk) continue;
            const qint64 keyUs = source.clipTime(keyPts);
            // Straight to the tile size; the scaler and its buffer outlive one tile.
            QImage tile;
            const bool scaledOk = scaler.scale(decoded.get(), size, ScaleFilter::Bilinear, tile);
            av_frame_unref(decoded.get());
            if (!scaledOk) continue;
            {
                QMutexLocker lock(&mutex);
                if (quit) break;
                learnLocked(keyUs);
                if (size != tileSize) continue;  // asked for another size meanwhile
                if (cache.contains(keyUs)) stats.cached += int(item.times.size());
                else { cache.insert(keyUs, tile); ++stats.decoded; }
            }
            for (const qint64 t : std::as_const(item.times)) deliver(t, keyUs, tile);
        }
    }
};

Filmstrip::Filmstrip(QObject* parent) : QObject(parent), d_(std::make_unique<Private>(this)) {
    d_->start();
}
Filmstrip::~Filmstrip() = default;  // Private's destructor stops and joins the worker.

void Filmstrip::open(const QString& clip, qint64 durationUs, const QSize&) {
    QMutexLocker lock(&d_->mutex);
    d_->clip = clip;
    d_->durationUs = durationUs;
    d_->openRequested = true;
    d_->opened = false;
    d_->keyframes.clear();
    d_->cache.clear();
    d_->queue.clear();
    d_->wake.wakeAll();
}
void Filmstrip::request(const QList<qint64>& timesUs, const QSize& tileSize) {
    if (tileSize.width() < 1 || tileSize.height() < 1) return;
    struct Hit { qint64 requested, keyframe; QImage tile; };
    QList<Hit> hits;
    {
        QMutexLocker lock(&d_->mutex);
        if (tileSize != d_->tileSize) { d_->cache.clear(); d_->tileSize = tileSize; }
        if (!d_->queue.empty()) ++d_->stats.replaced;
        d_->queue.clear();
        int count = 0;
        for (qint64 t : timesUs) {
            if (++count > maximumTiles) break;
            t = std::clamp<qint64>(t, 0, std::max<qint64>(0, d_->durationUs));
            const qint64 keyframe = d_->keyframeLocked(t);
            if (const auto hit = d_->cache.constFind(keyframe); hit != d_->cache.constEnd()) {
                hits.append({t, keyframe, *hit});
                ++d_->stats.cached;
                continue;
            }
            const auto same = std::find_if(d_->queue.begin(), d_->queue.end(), [&](const Private::Item& i) { return i.keyframe == keyframe; });
            if (same != d_->queue.end()) same->times.append(t);
            else d_->queue.push_back({keyframe, {t}});
        }
        d_->wake.wakeAll();
    }
    for (const auto& hit : std::as_const(hits)) d_->deliver(hit.requested, hit.keyframe, hit.tile);
}
void Filmstrip::cancel() {
    QMutexLocker lock(&d_->mutex);
    d_->queue.clear();
}
QImage Filmstrip::tile(qint64 timeUs) const {
    QMutexLocker lock(&d_->mutex);
    return d_->cache.value(d_->keyframeLocked(timeUs));
}
qint64 Filmstrip::keyframeAtOrBefore(qint64 timeUs) const {
    QMutexLocker lock(&d_->mutex);
    return d_->keyframeLocked(timeUs);
}
Filmstrip::Stats Filmstrip::stats() const {
    QMutexLocker lock(&d_->mutex);
    return d_->stats;
}
QString Filmstrip::decoder() const {
    QMutexLocker lock(&d_->mutex);
    return d_->decoderLabel;
}
void Filmstrip::setDecodeHooksForTest(const HwDecodeHooks& hooks) {
    QMutexLocker lock(&d_->mutex);
    d_->decodeHooks = hooks;
}

// ---- FrameSkimmer ----

struct FrameSkimmer::Private final : QThread {
    explicit Private(FrameSkimmer* o) : owner(o) {}
    ~Private() override { shutdownWorker(*this); }

    FrameSkimmer* owner;
    mutable QMutex mutex;
    QWaitCondition wake;
    std::atomic_bool quit{false};
    std::atomic_bool newer{false};      // a request is waiting behind the one in flight
    std::atomic<quint64> cancelled{0};  // advances on cancel(): answers older than it are dropped
    // Guarded by mutex.
    bool openRequested = false, opened = false, havePending = false, openFailed = false;
    QString clip, openError, openReason, decoderLabel;
    HwDecodeHooks decodeHooks;
    QSize canvas;
    qint64 pendingTime = 0;
    FrameOverlays pendingEdit;
    int pendingEdge = 0;
    qint64 gopCacheMaxBytes = FrameSkimmer::defaultGopCacheBytes;
    FrameSkimmer::Stats stats;

    void fail(qint64 requested, quint64 generation, const QString& message, const QString& reason = {}) {
        QMetaObject::invokeMethod(owner, [o = owner, d = this, generation, requested, message, reason] {
            if (d->cancelled.load() == generation) emit o->frameFailed(requested, message, reason);
        }, Qt::QueuedConnection);
    }
    void run() override {
        Source source(&quit);
        FramePtr frame(av_frame_alloc());
        // The last decoded software AVFrame: allows instant re-scaling on
        // same-playhead maxEdge switches (Fit <-> 100%) and serves as a
        // fallback when a single frame exceeds gopCache.maxBytes or caching is
        // disabled.
        FramePtr kept(av_frame_alloc());
        bool haveKept = false, decoderValid = false, keptDownscaled = false;
        bool haveLastPts = false, lastDirectionBackward = false;
        qint64 keptRequest = 0, keptPts = 0, decoderPts = 0, lastDeliveredPts = 0;
        int keptEdge = 0;
        QSize keptSourceSize;
        GopFrameCache gopCache;
        FrameScaler scaler;
        const auto syncCacheStats = [&] {
            QMutexLocker lock(&mutex);
            stats.cachedFrames = int(gopCache.frames.size());
            stats.cachedSwFrames = gopCache.cachedSwFrameCount();
            stats.cachedHwFrames = gopCache.cachedHwFrameCount();
            stats.cacheBytes = gopCache.totalBytes;
            stats.peakCacheBytes = std::max(stats.peakCacheBytes, gopCache.peakBytes);
        };
        while (true) {
            qint64 time = 0;
            FrameOverlays edit;
            int edge = 0;
            QSize canvasSize;
            QString clipPath;
            HwDecodeHooks hooks;
            quint64 generation = 0;
            qint64 cacheLimit = FrameSkimmer::defaultGopCacheBytes;
            bool open = false;
            {
                QMutexLocker lock(&mutex);
                while (!quit && !openRequested && !(opened && havePending)) wake.wait(&mutex);
                if (quit) break;
                cacheLimit = gopCacheMaxBytes;
                if (openRequested) { openRequested = false; clipPath = clip; hooks = decodeHooks; open = true; }
                else {
                    havePending = false;
                    newer = false;
                    time = pendingTime;
                    edit = pendingEdit;
                    edge = pendingEdge;
                    canvasSize = canvas;
                    generation = cancelled.load();
                }
            }
            if (gopCache.maxBytes != cacheLimit) {
                gopCache.setMaxBytes(cacheLimit);
                syncCacheStats();
            }
            if (open) {
                av_frame_unref(kept.get());
                haveKept = decoderValid = keptDownscaled = false;
                haveLastPts = lastDirectionBackward = false;
                keptEdge = 0;
                keptSourceSize = {};
                gopCache.clear();
                QString reason;
                const QString error = source.open(clipPath, hooks, &reason);
                if (error.isEmpty()) debugLog(QStringLiteral("skimmer decoder: %1").arg(source.decoder.label()));
                QMutexLocker lock(&mutex);
                opened = error.isEmpty();
                openFailed = !opened;
                openError = error;
                openReason = reason;
                decoderLabel = opened ? source.decoder.label() : QString();
                stats.cachedFrames = 0;
                stats.cachedSwFrames = 0;
                stats.cachedHwFrames = 0;
                stats.cacheBytes = 0;
                if (!opened) {
                    // A request waiting for the open is answered with the reason.
                    if (havePending && !quit) fail(pendingTime, cancelled.load(), error, reason);
                    havePending = false;
                    if (!quit) QMetaObject::invokeMethod(owner, [o = owner, error] { emit o->failed(error); }, Qt::QueuedConnection);
                }
                continue;
            }
            const auto abort = [&] { return quit.load() || cancelled.load() != generation; };
            const auto yield = [&] { return newer.load(); };
            const qint64 target = source.streamTime(std::max<qint64>(0, time));
            const bool movingBackward = haveLastPts && target < lastDeliveredPts;
            bool partial = false;
            bool fromCache = false;
            int extraScaled = 0;
            QImage baseImage;
            QSize baseSourceSize;
            qint64 chosenPts = 0;

            if (const auto* hit = gopCache.find(target, edge)) {
                baseSourceSize = hit->sourceSize;
                chosenPts = hit->pts;
                if (!hit->image.isNull()) {
                    baseImage = hit->image;
                } else if (hit->swFrame) {
                    if (!scaleToPreview(scaler, hit->swFrame.get(), hit->sourceSize, edge, baseImage)) {
                        syncCacheStats();
                        if (!abort()) fail(time, generation, putgd::strings::record::failure::frame_conversion());
                        continue;
                    }
                    extraScaled = 1;
                } else {
                    syncCacheStats();
                    if (!abort()) fail(time, generation, putgd::strings::record::failure::frame_conversion());
                    continue;
                }
                fromCache = true;
                if (movingBackward) lastDirectionBackward = true;
                else if (haveLastPts && target > lastDeliveredPts) lastDirectionBackward = false;
                haveLastPts = true;
                lastDeliveredPts = chosenPts;
            } else if (haveKept && keptRequest <= target && target <= keptPts && (!keptDownscaled || edge <= keptEdge)) {
                chosenPts = keptPts;
                baseSourceSize = keptSourceSize;
                if (gopCache.valid && gopCache.maxEdge != edge) {
                    gopCache.clearImages();
                    gopCache.maxEdge = edge;
                }
                if (!scaleToPreview(scaler, kept.get(), keptSourceSize, edge, baseImage)) {
                    syncCacheStats();
                    if (!abort()) fail(time, generation, putgd::strings::record::failure::frame_conversion());
                    continue;
                }
                extraScaled = 1;
                if (gopCache.valid && gopCache.maxBytes > 0 && keptPts != AV_NOPTS_VALUE) {
                    const qint64 bytes = qint64(baseImage.sizeInBytes());
                    if (bytes > 0 && bytes <= gopCache.maxBytes) {
                        gopCache.pushImage(keptPts, keptRequest, keptSourceSize, baseImage);
                    }
                }
                fromCache = true;
                haveLastPts = true;
                lastDeliveredPts = chosenPts;
            } else {
                const auto key = decoderValid && target > decoderPts ? source.indexedKeyframe(target) : std::nullopt;
                const bool forward = key && *key <= decoderPts && !source.drained;
                qint64 pts = 0;
                QSize sourceSize;
                bool seekFailed = false;
                bool switchedDecoder = false;
                bool usedFillWindow = false;
                int decodedCount = 0;
                int scaledCount = 0;
                int seekCount = 0;
                const bool decoded = source.decodeFrame(
                    target, forward, movingBackward, lastDirectionBackward,
                    edge, decoderPts, gopCache, scaler,
                    frame.get(), baseImage, sourceSize, pts,
                    decodedCount, scaledCount, seekCount, usedFillWindow,
                    abort, yield, partial, seekFailed, switchedDecoder);
                {
                    const QString active = source.decoder.label();
                    QMutexLocker lock(&mutex);
                    if (decoderLabel != active) decoderLabel = active;
                    stats.framesDecoded += decodedCount;
                    stats.framesScaled += scaledCount;
                    stats.seeks += seekCount;
                    stats.cachedFrames = int(gopCache.frames.size());
                    stats.cachedSwFrames = gopCache.cachedSwFrameCount();
                    stats.cachedHwFrames = gopCache.cachedHwFrameCount();
                    stats.cacheBytes = gopCache.totalBytes;
                    stats.peakCacheBytes = std::max(stats.peakCacheBytes, gopCache.peakBytes);
                }
                if (abort()) { decoderValid = false; continue; }
                if (seekFailed) {
                    av_frame_unref(kept.get());
                    haveKept = decoderValid = keptDownscaled = false;
                    haveLastPts = lastDirectionBackward = false;
                    fail(time, generation, putgd::strings::record::failure::clip_read(), QStringLiteral("unreadable"));
                    continue;
                }
                if (!decoded) {
                    av_frame_unref(kept.get());
                    haveKept = decoderValid = keptDownscaled = false;
                    haveLastPts = lastDirectionBackward = false;
                    fail(time, generation, putgd::strings::record::failure::frame_decode(), QStringLiteral("no_frame"));
                    continue;
                }
                chosenPts = pts;
                baseSourceSize = sourceSize;
                decoderPts = pts;
                decoderValid = !source.drained && !switchedDecoder;
                if (frame->data[0]) {
                    av_frame_unref(kept.get());
                    av_frame_move_ref(kept.get(), frame.get());
                    haveKept = true;
                    keptSourceSize = sourceSize;
                    keptDownscaled = kept->width < sourceSize.width() || kept->height < sourceSize.height();
                    keptEdge = edge;
                    // A partial frame answers only its own time.
                    keptRequest = partial ? pts : target;
                    keptPts = pts;
                }
                if (baseImage.isNull()) {
                    if (!haveKept || !scaleToPreview(scaler, kept.get(), keptSourceSize, edge, baseImage)) {
                        if (!abort()) fail(time, generation, putgd::strings::record::failure::frame_conversion());
                        continue;
                    }
                    extraScaled = 1;
                }
                if (!partial) {
                    if (usedFillWindow) lastDirectionBackward = true;
                    else if (!movingBackward) lastDirectionBackward = false;
                    haveLastPts = true;
                    lastDeliveredPts = chosenPts;
                }
            }
            if (fromCache || extraScaled > 0) {
                QMutexLocker lock(&mutex);
                if (fromCache) ++stats.cacheHits;
                stats.framesScaled += extraScaled;
                stats.cachedFrames = int(gopCache.frames.size());
                stats.cachedSwFrames = gopCache.cachedSwFrameCount();
                stats.cachedHwFrames = gopCache.cachedHwFrameCount();
                stats.cacheBytes = gopCache.totalBytes;
                stats.peakCacheBytes = std::max(stats.peakCacheBytes, gopCache.peakBytes);
            }
            const qint64 frameUs = source.clipTime(chosenPts);
            QImage image = std::move(baseImage);
            const QSize full = baseSourceSize.isValid() ? baseSourceSize : image.size();
            if (!edit.masks.isEmpty()) {
                paintReviewOverlays(image, edit, canvasSize.isEmpty() ? full : canvasSize, frameUs, time);
            }
            if (abort()) continue;
            // A cancel that lands after the post still drops the answer: checked again on delivery.
            const quint64 revision = edit.revision;
            const bool exact = !partial;
            QMetaObject::invokeMethod(owner, [o = owner, d = this, generation, time, frameUs, image, revision, exact] {
                if (d->cancelled.load() == generation) emit o->frameReady(time, frameUs, image, revision, exact);
            }, Qt::QueuedConnection);
        }
    }
};

FrameSkimmer::FrameSkimmer(QObject* parent) : QObject(parent), d_(std::make_unique<Private>(this)) {
    d_->start();
}
FrameSkimmer::~FrameSkimmer() = default;

void FrameSkimmer::open(const QString& clip, const QSize& canvas) {
    QMutexLocker lock(&d_->mutex);
    d_->clip = clip;
    d_->canvas = canvas;
    d_->openRequested = true;
    d_->opened = false;
    d_->openFailed = false;
    d_->havePending = false;
    d_->wake.wakeAll();
}
void FrameSkimmer::request(qint64 timeUs, const FrameOverlays& edit, int maxEdge) {
    QMutexLocker lock(&d_->mutex);
    if (d_->openFailed) {
        // The clip could not be opened: every request is answered with why.
        d_->fail(timeUs, d_->cancelled.load(), d_->openError, d_->openReason);
        return;
    }
    d_->pendingTime = timeUs;
    d_->pendingEdit = edit;
    d_->pendingEdge = std::max(1, maxEdge);
    d_->havePending = true;
    d_->newer = true;
    d_->wake.wakeAll();
}
void FrameSkimmer::cancel() {
    QMutexLocker lock(&d_->mutex);
    d_->havePending = false;
    d_->newer = false;
    d_->cancelled.fetch_add(1);
}
void FrameSkimmer::setGopCacheMaxBytes(qint64 maxBytes) {
    QMutexLocker lock(&d_->mutex);
    d_->gopCacheMaxBytes = std::max<qint64>(0, maxBytes);
}
bool FrameSkimmer::failedToOpen() const {
    QMutexLocker lock(&d_->mutex);
    return d_->openFailed;
}
QString FrameSkimmer::decoder() const {
    QMutexLocker lock(&d_->mutex);
    return d_->decoderLabel;
}
FrameSkimmer::Stats FrameSkimmer::stats() const {
    QMutexLocker lock(&d_->mutex);
    return d_->stats;
}
void FrameSkimmer::setDecodeHooksForTest(const HwDecodeHooks& hooks) {
    QMutexLocker lock(&d_->mutex);
    d_->decodeHooks = hooks;
}
}
