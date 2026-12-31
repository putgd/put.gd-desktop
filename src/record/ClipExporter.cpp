#include "editor/VideoBlur.h"
#include "Annotation.h"
#include "VaapiFrames.h"
#include "AdaptiveRate.h"
#include "ClipExporter.h"
#include "DebugLog.h"
#include "FrameScaler.h"
#include "core/KeptSpans.h"
#include <QFile>
#include <QFileInfo>
#include <QPainter>
#include <QStringList>
#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <vector>
#include <cstring>
#include <memory>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/samplefmt.h>
}
#include "putgd/strings/record.h"

namespace putgd::record {
namespace {
QString avError(int code) { char text[AV_ERROR_MAX_STRING_SIZE] = {}; av_strerror(code, text, sizeof text); return QString::fromUtf8(text); }
Error fail(const QString& code, const QString& message, int av = 0) { return {code, av ? message + ": " + avError(av) : message, {}}; }
// The same, with details.reason naming what failed for code (the review window's frame error): "unreadable",
// "no_video" or "no_frame".
Error fail(const QString& code, const QString& message, int av, const char* reason) { auto e = fail(code, message, av); e.details["reason"] = QString::fromLatin1(reason); return e; }
// Closes a buffer source. AVERROR_EOF only means the graph already ended, for example at the trim end.
int flushSource(AVFilterContext* source) {
    const int rc = av_buffersrc_add_frame_flags(source, nullptr, 0);
    return rc >= 0 || rc == AVERROR_EOF ? 0 : rc;
}
constexpr AVRational microseconds{1, 1000000};
// A mask's output intervals, in output frames (ticks of 1/fps), as one
// timeline expression, one gte(t,a)*lt(t,b) term per interval. Frame n is at
// t = n/fps, which can land a hair either side of the exact value: the bounds
// sit half a frame early, so a frame falls on the side it belongs to.
QString enable(const QList<recording::Span>& ticks, int fps) {
    QStringList terms;
    auto bound = [fps](qint64 tick) { return QString::number((double(tick) - 0.5) / fps, 'f', 9); };
    for (const auto& part : ticks) terms << QStringLiteral("gte(t\\,%1)*lt(t\\,%2)").arg(bound(part.start), bound(part.end));
    return QStringLiteral("enable='%1'").arg(terms.join('+'));
}

struct Input {
    AVFormatContext* format = nullptr;
    AVCodecContext* video = nullptr;
    AVCodecContext* audio = nullptr;
    AVPacket* pending = nullptr;  // first packet after a verified seek
    int videoIndex = -1, audioIndex = -1;
    ~Input() { if (pending) av_packet_free(&pending); if (video) avcodec_free_context(&video); if (audio) avcodec_free_context(&audio); if (format) avformat_close_input(&format); }
    // Reads the next packet, serving a pending one first.
    int read(AVPacket* packet) {
        if (pending) { av_packet_move_ref(packet, pending); av_packet_free(&pending); return 0; }
        return av_read_frame(format, packet);
    }
    // Seeks backward to the target video time and verifies the first video
    // packet precedes it; a Matroska clip whose first cluster has no cue point
    // otherwise lands on the next keyframe, so that case reads from the start.
    void seekTo(qint64 targetUs, const QString& path, bool wantAudio) {
        const auto timeBase = format->streams[videoIndex]->time_base;
        const auto origin = format->streams[videoIndex]->start_time == AV_NOPTS_VALUE ? 0 : format->streams[videoIndex]->start_time;
        const auto target = origin + av_rescale_q(targetUs, {1, 1000000}, timeBase);
        // A failed seek can still leave the demuxer parked elsewhere, and a
        // successful one may land on a cluster that starts mid-GOP, so the first
        // packet is checked whatever av_seek_frame reported.
        const int sought = av_seek_frame(format, videoIndex, target, AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(video);
        if (audio) avcodec_flush_buffers(audio);
        AVPacket* packet = av_packet_alloc();
        bool restart = sought < 0;
        while (!restart && av_read_frame(format, packet) >= 0) {
            if (packet->stream_index != videoIndex) { av_packet_unref(packet); continue; }
            // Decoding must start on a keyframe at or before the target; a cluster
            // boundary inside a GOP would make the decoder drop frames until the next one.
            if (packet->pts != AV_NOPTS_VALUE && packet->pts <= target && (packet->flags & AV_PKT_FLAG_KEY)) { pending = packet; debugLog(QStringLiteral("seek ok: first key pts %1 target %2").arg(packet->pts).arg(target)); return; }
            debugLog(QStringLiteral("seek unusable: first pts %1 key %2 target %3").arg(packet->pts).arg(bool(packet->flags & AV_PKT_FLAG_KEY)).arg(target));
            restart = true;
        }
        av_packet_free(&packet);
        // Overshot or unseekable: start over from the beginning of the file.
        avformat_close_input(&format);
        if (video) avcodec_free_context(&video);
        if (audio) avcodec_free_context(&audio);
        videoIndex = audioIndex = -1;
        pending = nullptr;
        open(path, wantAudio);
        debugLog(QStringLiteral("seek restart from start (sought=%1)").arg(sought));
    }
    Error open(const QString& path, bool wantAudio) {
        int rc = avformat_open_input(&format, QFile::encodeName(path).constData(), nullptr, nullptr);
        if (rc < 0) return fail("recording_export_failed", putgd::strings::record::failure::clip_open(), rc, "unreadable");
        if ((rc = avformat_find_stream_info(format, nullptr)) < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_read_the_working_clip(), rc, "unreadable");
        const AVCodec* decoder = nullptr;
        videoIndex = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, &decoder, 0);
        if (videoIndex < 0 || !decoder) return fail("recording_export_failed", putgd::strings::record::failure::no_video(), 0, "no_video");
        video = avcodec_alloc_context3(decoder);
        if (!video || avcodec_parameters_to_context(video, format->streams[videoIndex]->codecpar) < 0) return fail("recording_export_failed", putgd::strings::record::failure::clip_decode());
        debugLog(QStringLiteral("decoder: %1 (%2) threads auto").arg(decoder->name, decoder->long_name));
        // libavcodec decodes on one thread unless told otherwise; a 3 MP H.264
        // clip then feeds even a GPU encoder at well under real time.
        video->thread_count = 0;
        video->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
        if (avcodec_open2(video, decoder, nullptr) < 0) return fail("recording_export_failed", putgd::strings::record::failure::clip_decode());
        if (wantAudio) {
            const AVCodec* audioDecoder = nullptr;
            audioIndex = av_find_best_stream(format, AVMEDIA_TYPE_AUDIO, -1, -1, &audioDecoder, 0);
            if (audioIndex >= 0 && audioDecoder) {
                audio = avcodec_alloc_context3(audioDecoder);
                if (!audio || avcodec_parameters_to_context(audio, format->streams[audioIndex]->codecpar) < 0 || avcodec_open2(audio, audioDecoder, nullptr) < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_decode_the_clip_audio());
            } else audioIndex = -1;
        }
        return {};
    }
};
// #4290: MP4 and WebM are limited-range YUV with the BT.601 matrix and BT.709
// primaries and transfer at every size, and say so. Without tags browsers guess,
// and most take HD for BT.709. The BT.709 matrix is no better: Chrome with
// hardware decoding on Linux ignores the tag and takes it for BT.601. It gets the
// primaries right only when they are tagged. An animated WebP has no tags and is
// BT.601 by its format; a GIF is RGB.
bool tagsColor(const RecordingConfig& config) { return config.format == "mp4" || config.format == "webm"; }
// Options for every scale filter of a tagged export's graph, those libavfilter
// inserts on its own included, so its YUV is what the tags say. FFmpeg 6.1 leaves
// that YUV untagged between filters and takes it for BT.601, which it is.
constexpr const char* taggedScalers = "out_color_matrix=bt601:out_range=tv";
struct Graph {
    AVFilterGraph* graph = nullptr;
    AVFilterContext* source = nullptr;
    AVFilterContext* palette = nullptr;
    AVFilterContext* sink = nullptr;
    ~Graph() { if (graph) avfilter_graph_free(&graph); }
    Error build(const QString& description, const AVCodecContext* decoder, AVRational timeBase, bool withPalette, const AVFrame* paletteFrame = nullptr, const char* scalers = nullptr) {
        graph = avfilter_graph_alloc();
        if (!graph || (scalers && !(graph->scale_sws_opts = av_strdup(scalers)))) return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_allocate_a_filter_graph());
        const auto args = QStringLiteral("video_size=%1x%2:pix_fmt=%3:time_base=%4/%5:pixel_aspect=1/1").arg(decoder->width).arg(decoder->height).arg(int(decoder->pix_fmt)).arg(timeBase.num).arg(timeBase.den);
        int rc = avfilter_graph_create_filter(&source, avfilter_get_by_name("buffer"), "in", args.toUtf8().constData(), nullptr, graph);
        if (rc < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_create_the_video_source(), rc);
        if (withPalette) {
            const auto pal = QStringLiteral("video_size=%1x%2:pix_fmt=%3:time_base=1/1:pixel_aspect=1/1").arg(paletteFrame->width).arg(paletteFrame->height).arg(int(paletteFrame->format));
            if ((rc = avfilter_graph_create_filter(&palette, avfilter_get_by_name("buffer"), "pal", pal.toUtf8().constData(), nullptr, graph)) < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_create_the_palette_source(), rc);
        }
        if ((rc = avfilter_graph_create_filter(&sink, avfilter_get_by_name("buffersink"), "out", nullptr, nullptr, graph)) < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_create_the_video_sink(), rc);
        AVFilterInOut* outputs = avfilter_inout_alloc();
        AVFilterInOut* inputs = avfilter_inout_alloc();
        outputs->name = av_strdup("in"); outputs->filter_ctx = source; outputs->pad_idx = 0; outputs->next = nullptr;
        if (withPalette) { AVFilterInOut* second = avfilter_inout_alloc(); second->name = av_strdup("pal"); second->filter_ctx = palette; second->pad_idx = 0; second->next = nullptr; outputs->next = second; }
        inputs->name = av_strdup("out"); inputs->filter_ctx = sink; inputs->pad_idx = 0; inputs->next = nullptr;
        rc = avfilter_graph_parse_ptr(graph, description.toUtf8().constData(), &inputs, &outputs, nullptr);
        avfilter_inout_free(&inputs);
        avfilter_inout_free(&outputs);
        if (rc < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::invalid_video_filter_graph(), rc);
        if ((rc = avfilter_graph_config(graph, nullptr)) < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_configure_the_video_filter(), rc);
        return {};
    }
};
struct AudioGraph {
    AVFilterGraph* graph = nullptr;
    AVFilterContext* source = nullptr;
    AVFilterContext* sink = nullptr;
    ~AudioGraph() { if (graph) avfilter_graph_free(&graph); }
    Error build(const QString& description, const AVCodecContext* decoder, AVRational timeBase, int frameSize) {
        graph = avfilter_graph_alloc();
        char layout[64] = {};
        av_channel_layout_describe(&decoder->ch_layout, layout, sizeof layout);
        const auto args = QStringLiteral("time_base=%1/%2:sample_rate=%3:sample_fmt=%4:channel_layout=%5").arg(timeBase.num).arg(timeBase.den).arg(decoder->sample_rate).arg(av_get_sample_fmt_name(decoder->sample_fmt)).arg(QString::fromUtf8(layout));
        int rc = avfilter_graph_create_filter(&source, avfilter_get_by_name("abuffer"), "in", args.toUtf8().constData(), nullptr, graph);
        if (rc < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_create_the_audio_source(), rc);
        if ((rc = avfilter_graph_create_filter(&sink, avfilter_get_by_name("abuffersink"), "out", nullptr, nullptr, graph)) < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_create_the_audio_sink(), rc);
        AVFilterInOut* outputs = avfilter_inout_alloc();
        AVFilterInOut* inputs = avfilter_inout_alloc();
        outputs->name = av_strdup("in"); outputs->filter_ctx = source; outputs->pad_idx = 0; outputs->next = nullptr;
        inputs->name = av_strdup("out"); inputs->filter_ctx = sink; inputs->pad_idx = 0; inputs->next = nullptr;
        rc = avfilter_graph_parse_ptr(graph, description.toUtf8().constData(), &inputs, &outputs, nullptr);
        avfilter_inout_free(&inputs);
        avfilter_inout_free(&outputs);
        if (rc < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::invalid_audio_filter_graph(), rc);
        if ((rc = avfilter_graph_config(graph, nullptr)) < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_configure_the_audio_filter(), rc);
        if (frameSize > 0) av_buffersink_set_frame_size(sink, unsigned(frameSize));
        return {};
    }
};
qint64 streamOrigin(const AVStream* stream) { return stream->start_time == AV_NOPTS_VALUE ? 0 : stream->start_time; }
// #1613: the kept spans moved onto the clip's own frame grid. A span keeps the
// frames whose timestamps fall inside it, so it really starts on its first kept
// frame and ends where the first frame after it starts (or at the clip end when
// none follows). Laid end to end on those bounds, each kept frame lasts what it
// lasted in the clip and a seam is one frame step like any other: nothing is
// repeated, dropped or shifted there. Video selection, output timestamps, mask
// intervals, the audio layout and progress all read this one map; it differs
// from the edit's own KeptSpans by less than a frame per span bound, and the
// audio heard is the edit's own kept time only (KeptAudio, #1635).
//
// Frames do not always come at the capture rate: after the adaptive rate steps
// down the encoder never sees videorate's repeats (#1045), and a static
// compositor stream resends only once a second. When a span's first frame lies
// more than one floor interval (1/AdaptiveRate::floorFps) past its start S,
// snapping would drop the narration over that still picture, so the span
// starts at S instead and opens on the frame on screen at S: the last frame
// before S, which may lie in a cut or before the trim (`held`). That is the
// right picture for that moment, so audio and video stay in sync. A span whose
// start has no frame before it at all still snaps forward. The mirror holds at
// a span's end E (the trim end, or a cut's start): when the frame after E comes
// more than one floor interval later, the span ends at E exactly, the last kept
// frame shown until E and the audio stopped there, so nothing after E (above
// all, nothing a cut removed) reaches the output.
//
// #1635: the output is whole frames at the output rate (ticks of 1/fps). Span
// i ends on tick round(K_i × fps), K_i the edit's kept time up to its end, so
// the output lasts the kept time the review clock shows, rounded to a frame,
// however many seams there are; every span that has any keeps at least one
// tick while the total allows. A frame lands on the tick nearest its time from
// its span's start; the last picture of a span that rounds past the span's
// last tick still gets that tick when the picture there is only a repeat. An
// animation keeps at least one tick and no more than fit in the edit's kept
// time, the length its limit is checked on.
//
// Container times are rounded (Matroska counts milliseconds) while the review
// snaps edges to round(k / fps) µs, so a frame's time can sit up to half a
// container tick (slackUs) before the edge it truly lies on: frame 154 of a
// 30 fps clip is stored at 5133 ms for 5.133333 s. Edges are compared with
// that slack, so such a frame counts as on the edge, not before it.
struct FrameGrid {
    recording::KeptSpans map;       // snapped source spans
    std::vector<qint64> keyframes;  // keyframe times the scan saw (µs from the video origin), ascending
    // Per map span: the time of the frame it opens on when that frame lies before its start.
    std::vector<std::optional<qint64>> held;
    // Every frame time the scans saw; complete over each mask's kept parts and a
    // little past them (maskTicks needs the frame after each).
    std::set<qint64> frames;
    qint64 slackUs = 0;
    int fps = 0;
    std::vector<qint64> firstTick, ticks;  // per map span: its first output tick and its length in ticks
    qint64 totalTicks = 0;
    // The keyframe decoding has to start from to reach `us`.
    qint64 keyframeAtOrBefore(qint64 us) const {
        const auto it = std::upper_bound(keyframes.begin(), keyframes.end(), us);
        return it == keyframes.begin() ? std::numeric_limits<qint64>::min() : *std::prev(it);
    }
    // The first frame time span i needs decoded: its held frame, or its start.
    qint64 decodeFrom(qsizetype i) const { return held[size_t(i)] ? *held[size_t(i)] : map.spans()[i].start; }
    qint64 outputUs() const { return av_rescale(totalTicks, 1000000, fps); }
    // Lays the spans on the output grid at `rate` by the edit's kept time.
    void layOut(int rate, const recording::KeptSpans& kept, bool animation) {
        fps = rate;
        const auto& spans = map.spans();
        const qsizetype n = spans.size();
        auto round = [this](qint64 us) { return (us * fps + 500000) / 1000000; };
        std::vector<qint64> bound(size_t(n), 0);
        for (qsizetype i = 0; i < n; ++i) bound[size_t(i)] = round(i + 1 == n ? kept.outputDuration() : kept.toOutput(spans[i].end));
        qint64 total = n ? bound.back() : 0;
        if (animation) total = std::min(total, kept.outputDuration() * fps / 1000000);
        // An animation whose spans would all round to nothing keeps one frame.
        totalTicks = n ? std::max<qint64>(1, total) : 0;
        // Monotone, ending on the total. A span with at least one output frame of
        // kept time keeps a tick while there are enough; a shorter one may get
        // none (cumulative rounding gives its time to its neighbours).
        std::vector<qint64> needs(size_t(n), 0);
        qint64 needed = 0, before = 0;
        for (qsizetype i = 0; i < n; ++i) {
            const qint64 upTo = i + 1 == n ? kept.outputDuration() : kept.toOutput(spans[i].end);
            needed += needs[size_t(i)] = (upTo - before) * fps >= 1000000 ? 1 : 0;
            before = upTo;
        }
        const bool reserve = totalTicks >= needed;
        qint64 previous = 0, later = needed;
        for (qsizetype i = 0; i < n; ++i) {
            later -= needs[size_t(i)];
            const qint64 lo = previous + (reserve ? needs[size_t(i)] : 0), hi = totalTicks - (reserve ? later : 0);
            bound[size_t(i)] = i + 1 == n ? totalTicks : std::clamp(bound[size_t(i)], lo, hi);
            previous = bound[size_t(i)];
        }
        firstTick.assign(size_t(n), 0);
        ticks.assign(size_t(n), 0);
        for (qsizetype i = 0; i < n; ++i) {
            firstTick[size_t(i)] = i ? bound[size_t(i - 1)] : 0;
            ticks[size_t(i)] = bound[size_t(i)] - firstTick[size_t(i)];
        }
    }
    // Invert the same per-span layout that driveVideo uses. Adding two
    // rounded durations can otherwise lose a microsecond at a trim or seam.
    qint64 drawingTime(qint64 tick, int captureFps) const {
        const auto it = std::upper_bound(firstTick.begin(), firstTick.end(), tick);
        const auto i = size_t(std::distance(firstTick.begin(), it) - 1);
        const auto& span = map.spans()[qsizetype(i)];
        const auto offset = tick - firstTick[i];
        // Matroska stores milliseconds. Recover the original frame edge when
        // it falls within that rounding error and round the sum only once.
        const auto first = av_rescale(span.start, captureFps, 1000000);
        const auto edge = av_rescale(first, 1000000, captureFps);
        const auto at = std::abs(edge - span.start) <= slackUs
            ? av_rescale(first * fps + offset * captureFps, 1000000, qint64(fps) * captureFps)
            : span.start + av_rescale(offset, 1000000, fps);
        return std::min(at, span.end - 1);
    }
    // The output tick a frame of span i at source time us lands on; past the
    // span's last tick (firstTick + ticks) when it rounds beyond the span.
    qint64 tickOf(qsizetype i, qint64 us) const {
        const qint64 offset = (std::max<qint64>(0, us - map.spans()[i].start) * fps + 500000) / 1000000;
        return firstTick[size_t(i)] + std::min(offset, ticks[size_t(i)]);
    }
    // #1635: the output ticks a mask covers. A cover applies to an output frame
    // when the frame's display interval [tick, next tick), mapped back into its
    // span, overlaps the cover, or when the cover is active at the source time
    // of the picture the frame shows. A frame shown on past its own time (a
    // frame gap, a span held on the frame before its start) keeps the cover it
    // was captured under; a cover inside a gap covers the still picture under
    // it; and a frame a container presents a little late (a GIF counts
    // centiseconds) is covered for its whole interval.
    //
    // #1635: the container presents frame n from its own rounded time
    // (presentUs: a GIF counts centiseconds, so its second 15 fps frame shows at
    // 70 ms, not 66.7 ms), so a frame is covered when either that interval or
    // its ideal one overlaps the cover's output part in its span. A picture time
    // within the container slack of either bound counts as inside, and so does
    // a picture whose display overlaps the cover anywhere: uncertainty is
    // covered, and covers only ever grow. The output parts are the cover's kept parts laid out as the
    // span's frames are (from its first tick); for an edit on the frame grid
    // they are the review clock's own (KeptSpans::outputParts), and they never
    // drift from the frames when an edge falls between frames.
    QList<recording::Span> maskTicks(const RecordingMask& mask, qint64 presentUnitUs) const {
        QList<recording::Span> parts;
        const auto& spans = map.spans();
        auto active = [&](qint64 picture) { return mask.start - slackUs <= picture && picture < mask.end + slackUs; };
        auto idealUs = [&](qint64 tick) -> qint64 { return av_rescale(tick, 1000000, fps); };
        auto presentUs = [&](qint64 tick) -> qint64 { return presentUnitUs > 1 ? av_rescale(idealUs(tick), 1, presentUnitUs) * presentUnitUs : idealUs(tick); };
        for (qsizetype i = 0; i < spans.size(); ++i) {
            const auto& span = spans[i];
            const qint64 first = firstTick[size_t(i)], end = first + ticks[size_t(i)];
            if (ticks[size_t(i)] == 0) continue;
            // Output time: the cover's part of the span, from the span's first tick.
            const qint64 origin = idealUs(first), partFrom = origin + std::max<qint64>(0, mask.start - span.start), partTo = std::min(idealUs(end), origin + (mask.end - span.start));
            if (partFrom < partTo) {
                const qint64 lo = std::max(first, partFrom * fps / 1000000 - 1), hi = std::min(end, (partTo * fps + 999999) / 1000000 + 1);
                for (qint64 n = lo; n < hi; ++n) {
                    const qint64 shownFrom = std::min(presentUs(n), idealUs(n)), shownTo = std::max(presentUs(n + 1), idealUs(n + 1));
                    if (shownFrom < partTo && partFrom < shownTo) parts.append({n, n + 1});
                }
            }
            // Picture time: each frame the span shows, from its tick to the next one's.
            const auto shownFrom = [&](std::set<qint64>::const_iterator it) { return it != frames.end() && *it < span.end ? std::min(end, tickOf(i, *it)) : end; };
            // #1635: also every picture whose source display interval, from its
            // own stored time to the next frame's, overlaps the cover at all: a
            // cover never misses a frame because of where inside a frame it
            // starts or ends, or because the slack placed the frame on an edge.
            const auto covers = [&](qint64 picture, std::set<qint64>::const_iterator next) { return active(picture) || (picture < mask.end && (next == frames.end() || *next > mask.start)); };
            // The ticks a picture covered only for its display (not its capture
            // time) holds on screen: up to the next picture's tick, or up to the
            // span's last tick when the next picture rounds past the span and
            // driveVideo moves the span's last picture onto that tick. A capture-
            // time cover keeps its whole interval, so this only trims what the
            // display rule adds.
            const auto occupied = [&](qint64 picture, qint64 tick, std::set<qint64>::const_iterator next) {
                if (!active(picture) && next != frames.end() && *next < span.end && tickOf(i, *next) >= end && tick < end - 1) return end - 1;
                return shownFrom(next);
            };
            if (const auto& h = held[size_t(i)]; h && covers(*h, frames.upper_bound(*h))) {
                const auto opens = frames.lower_bound(span.start);
                parts.append({first, occupied(*h, first, opens)});
            }
            // From the earlier of the frame on screen at the cover's start and the first within the slack of it.
            auto it = frames.lower_bound(std::max(mask.start - slackUs, span.start));
            if (auto on = frames.upper_bound(std::max(mask.start, span.start)); on != frames.begin() && *std::prev(on) >= span.start && *std::prev(on) < (it == frames.end() ? std::numeric_limits<qint64>::max() : *it)) it = std::prev(on);
            for (; it != frames.end() && *it < span.end && *it < mask.end + slackUs; ++it) {
                const auto next = std::next(it);
                if (!covers(*it, next)) continue;
                const qint64 tick = tickOf(i, *it);
                // The span's last picture, rounded past its end, may take its last tick (driveVideo).
                if (tick >= end) { if (next == frames.end() || *next >= span.end) parts.append({end - 1, end}); continue; }
                const recording::Span shown{tick, occupied(*it, tick, next)};
                if (!shown.empty()) parts.append(shown);
            }
        }
        std::sort(parts.begin(), parts.end(), [](const recording::Span& a, const recording::Span& b) { return a.start < b.start; });
        QList<recording::Span> merged;
        for (const auto& part : std::as_const(parts)) {
            if (!merged.isEmpty() && part.start <= merged.last().end) merged.last().end = std::max(merged.last().end, part.end);
            else merged.append(part);
        }
        return merged;
    }
};
// The longest wait for a span's first frame that still starts the span on it,
// and the longest a span's last frame runs past its end.
constexpr qint64 floorIntervalUs = 1000000 / AdaptiveRate::floorFps;
// Video frame times in microseconds from the clip's first frame (the timeline
// every edit uses), read from the packets: a demux-only pass, nothing decoded.
// Also collects every frame time over each mask's kept parts (FrameGrid::frames).
Error snapToFrames(const QString& path, const recording::KeptSpans& kept, const QList<RecordingMask>& masks, const std::atomic_bool& cancelled, FrameGrid& grid);
bool isRgbFormat(AVPixelFormat fmt) {
    const AVPixFmtDescriptor* d = av_pix_fmt_desc_get(fmt);
    return d && (d->flags & AV_PIX_FMT_FLAG_RGB) != 0;
}
bool isFullRangeInput(const AVCodecContext& video) {
    return video.color_range == AVCOL_RANGE_JPEG
        || video.pix_fmt == AV_PIX_FMT_YUVJ420P
        || video.pix_fmt == AV_PIX_FMT_YUVJ422P
        || video.pix_fmt == AV_PIX_FMT_YUVJ444P;
}
void appendInputColorArgs(QStringList& args, const AVCodecContext& video, AVColorSpace untagged) {
    if (isRgbFormat(video.pix_fmt)) return;
    const AVColorSpace inSpace = video.colorspace != AVCOL_SPC_UNSPECIFIED ? video.colorspace : untagged;
    if (inSpace == AVCOL_SPC_BT709) args << QStringLiteral("in_color_matrix=bt709");
    else if (inSpace == AVCOL_SPC_SMPTE170M || inSpace == AVCOL_SPC_BT470BG) args << QStringLiteral("in_color_matrix=bt601");
    if (isFullRangeInput(video)) args << QStringLiteral("in_range=pc");
    else if (video.color_range == AVCOL_RANGE_MPEG) args << QStringLiteral("in_range=tv");
}
// Rate → optional RGB privacy masks → scale. Frames reach the graph already
// selected and stamped in output ticks (driveVideo), so the same chain feeds
// every format and both GIF passes. The rate filter comes first so that every
// output frame, a repeat in a frame gap included, is masked on its own
// (FrameGrid::maskTicks).
QString baseVideoGraph(const ExportRequest& request, const FrameGrid& grid, qint64 presentUnitUs, bool& hasCovers) {
    QString covers;
    int label = 0;
    // Remove private pixels before any neighbouring pixels can sample them.
    for (const auto& kind : {QStringLiteral("solid"), QStringLiteral("blur")})
    for (const auto& mask : request.edit.masks) {
        if (mask.kind != kind) continue;
        // A cover over a cut is one interval; one wholly in a cut or outside the trim has none.
        const auto parts = grid.maskTicks(mask, presentUnitUs);
        if (parts.isEmpty()) continue;
        const auto r = mask.rect.intersected(QRect(QPoint(0, 0), request.canvas));
        if (r.width() < 2 || r.height() < 2) continue;
        const auto when = enable(parts, grid.fps);
        if (mask.kind == "solid") covers += QStringLiteral(",drawbox=x=%1:y=%2:w=%3:h=%4:color=black@1:t=fill:%5").arg(r.x()).arg(r.y()).arg(r.width()).arg(r.height()).arg(when);
        else {
            const int radius = std::clamp(mask.strength, 2, std::max(2, std::min(r.width(), r.height()) / 2 - 1));
            // Two box passes, as the preview draws them. FFmpeg's boxblur is GPL
            // only; avgblur is LGPL, so the AppImage's own FFmpeg has it too.
            covers += QStringLiteral("[v%1];[v%1]split[v%1a][v%1b];[v%1b]crop=w=%2:h=%3:x=%4:y=%5,avgblur=sizeX=%6,avgblur=sizeX=%6[m%1];[v%1a][m%1]overlay=x=%4:y=%5:%7").arg(label).arg(r.width()).arg(r.height()).arg(r.x()).arg(r.y()).arg(radius).arg(when);
            ++label;
        }
    }
    hasCovers = !covers.isEmpty();
    // fps holds each frame until the next one's tick and the last one until the
    // source closes at the last tick (driveVideo); trim ends on it exactly.
    // Only round-trip through RGB24 when active privacy covers need RGB-exact
    // drawbox/avgblur/overlay; otherwise stay in native YUV to avoid a full-frame
    // CPU swscale round-trip.
    if (!hasCovers)
        return QStringLiteral("[in]fps=%1:start_time=0,trim=end_frame=%2").arg(grid.fps).arg(grid.totalTicks);
    return QStringLiteral("[in]format=rgb24,fps=%1:start_time=0,trim=end_frame=%2").arg(grid.fps).arg(grid.totalTicks) + covers;
}
struct Encoder {
    AVCodecContext* context = nullptr;
    AVStream* stream = nullptr;
    QString name;
    // Set for VA-API: frames are uploaded into this pool before encoding.
    AVBufferRef* device = nullptr;
    AVBufferRef* frames = nullptr;
    bool hardware() const { return frames != nullptr; }
    ~Encoder() { if (context) avcodec_free_context(&context); if (frames) av_buffer_unref(&frames); if (device) av_buffer_unref(&device); }
};
// Encoder candidates in preference order. NVENC runs on an NVIDIA GPU and
// takes system-memory frames, so it is tried first where libavcodec knows it;
// opening fails without the driver and the next candidate is used. The lab
// override PUTGD_RECORD_EXPORT_ENCODERS (comma list) replaces the order.
QStringList videoEncoderCandidates(const RecordingConfig& config) {
    const auto override = qEnvironmentVariable("PUTGD_RECORD_EXPORT_ENCODERS");
    if (!override.isEmpty()) return override.split(',', Qt::SkipEmptyParts);
    if (config.format == "mp4" && config.codec == "h264") return {"h264_nvenc", "h264_vaapi", "libx264", "libopenh264"};
    if (config.format == "mp4" && config.codec == "h265") return {"hevc_nvenc", "hevc_vaapi", "libx265"};
    if (config.format == "webm") return {"libvpx-vp9"};
    if (config.format == "gif") return {"gif"};
    return {"libwebp_anim"};
}
Error openVideoEncoder(AVFormatContext* output, const RecordingConfig& config, const QSize& size, int fps, AVPixelFormat format, AVRational timeBase, Encoder& out) {
    Error lastError{"recording_unsupported", putgd::strings::record::clip_exporter::no_encoder_is_available_format(), {{"format", config.format}, {"codec", config.codec}}};
    for (const auto& name : videoEncoderCandidates(config)) {
        const AVCodec* codec = avcodec_find_encoder_by_name(name.toUtf8().constData());
        if (!codec) continue;
        if (out.context) avcodec_free_context(&out.context);
        if (out.frames) av_buffer_unref(&out.frames);
        if (out.device) av_buffer_unref(&out.device);
        const bool vaapi = name.endsWith("_vaapi");
        if (vaapi && !openVaapiFrames(size, 16, out.device, out.frames)) { lastError = {"recording_export_failed", putgd::strings::record::clip_exporter::no_va_api_device_accepts_encoder(name), {}}; continue; }
        out.name = name;
        out.context = avcodec_alloc_context3(codec);
        auto* c = out.context;
        c->width = size.width(); c->height = size.height(); c->pix_fmt = format; c->time_base = timeBase; c->framerate = {fps, 1};
        // The encoder writes these into its stream, and the muxer into the file.
        if (tagsColor(config)) { c->colorspace = AVCOL_SPC_SMPTE170M; c->color_primaries = AVCOL_PRI_BT709; c->color_trc = AVCOL_TRC_BT709; c->color_range = AVCOL_RANGE_MPEG; }
        if (vaapi) { c->pix_fmt = AV_PIX_FMT_VAAPI; c->hw_device_ctx = av_buffer_ref(out.device); c->hw_frames_ctx = av_buffer_ref(out.frames); }
        c->gop_size = std::max(1, fps * 2); c->max_b_frames = 0;
        // VA-API encoders get no global header. Their extradata is libavcodec's
        // own parameter sets, but AMD radeonsi rewrites the ones it emits
        // in-band to what it actually coded (Mesa 26.2 on a Radeon 740M: HEVC
        // max_transform_hierarchy_depth 4 where the extradata says 0, H.264
        // transform_8x8_mode_flag 0 where it says 1). Since FFmpeg 8.0 the MP4
        // muxer drops in-band parameter sets from hvc1 tracks (f0051604c7), so
        // a decoder saw only the wrong ones and HEVC exports decoded as garbage.
        // Without extradata the muxer builds hvcC/avcC from the first packet's
        // in-band sets, which match the slices on every driver.
        if ((output->oformat->flags & AVFMT_GLOBALHEADER) && !vaapi) c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        // Apple players need the hvc1 sample entry for HEVC in MP4.
        if (config.format == "mp4" && config.codec == "h265") c->codec_tag = MKTAG('h', 'v', 'c', '1');
        if (name == "libx264") { av_opt_set(c->priv_data, "preset", "veryfast", 0); av_opt_set(c->priv_data, "crf", "23", 0); av_opt_set(c->priv_data, "profile", "high", 0); }
        else if (name == "libopenh264") { c->bit_rate = qint64(std::clamp(double(size.width()) * size.height() * fps * 0.1, 1500000.0, 20000000.0)); av_opt_set(c->priv_data, "profile", "constrained_baseline", 0); }
        else if (name == "libx265") { av_opt_set(c->priv_data, "preset", "faster", 0); av_opt_set(c->priv_data, "crf", "26", 0); av_opt_set(c->priv_data, "x265-params", "log-level=none", 0); }
        // Constant QP is the rate control every VA driver (Intel iHD, AMD radeonsi) offers.
        else if (vaapi) { c->bit_rate = 0; av_opt_set(c->priv_data, "rc_mode", "CQP", 0); c->global_quality = name == "h264_vaapi" ? 24 : 26; }
        else if (name == "h264_nvenc" || name == "hevc_nvenc") { c->bit_rate = 0; av_opt_set(c->priv_data, "preset", "p4", 0); av_opt_set(c->priv_data, "tune", "hq", 0); av_opt_set(c->priv_data, "rc", "vbr", 0); av_opt_set(c->priv_data, "cq", name == "h264_nvenc" ? "26" : "28", 0); av_opt_set(c->priv_data, "b_ref_mode", "disabled", 0); }
        else if (name == "libvpx-vp9") { c->bit_rate = 0; av_opt_set(c->priv_data, "crf", "32", 0); av_opt_set(c->priv_data, "row-mt", "1", 0); av_opt_set(c->priv_data, "cpu-used", "5", 0); av_opt_set(c->priv_data, "deadline", "realtime", 0); c->thread_count = 0; }
        else if (name == "libwebp_anim") { av_opt_set(c->priv_data, "quality", "70", 0); av_opt_set(c->priv_data, "lossless", "0", 0); }
        const int rc = avcodec_open2(c, codec, nullptr);
        if (rc == 0) break;
        lastError = fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_open_the_video_encoder_name(name), rc);
        avcodec_free_context(&out.context);
        if (out.frames) av_buffer_unref(&out.frames);
        if (out.device) av_buffer_unref(&out.device);
        out.name.clear();
    }
    if (!out.context) return lastError;
    auto* c = out.context;
    out.stream = avformat_new_stream(output, nullptr);
    if (!out.stream || avcodec_parameters_from_context(out.stream->codecpar, c) < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_create_the_video_stream());
    out.stream->time_base = c->time_base;
    out.stream->avg_frame_rate = c->framerate;
    return {};
}
Error openAudioEncoder(AVFormatContext* output, const RecordingConfig& config, Encoder& out) {
    const char* name = config.format == "webm" ? "libopus" : "aac";
    const AVCodec* codec = avcodec_find_encoder_by_name(name);
    if (!codec) return {"recording_unsupported", putgd::strings::record::clip_exporter::no_audio_encoder_is_available(), {{"format", config.format}}};
    out.name = name;
    out.context = avcodec_alloc_context3(codec);
    auto* c = out.context;
    c->sample_rate = 48000;
    av_channel_layout_default(&c->ch_layout, 2);
    c->sample_fmt = config.format == "webm" ? AV_SAMPLE_FMT_FLT : AV_SAMPLE_FMT_FLTP;
    c->bit_rate = 128000;
    c->time_base = {1, 48000};
    if (output->oformat->flags & AVFMT_GLOBALHEADER) c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    const int rc = avcodec_open2(c, codec, nullptr);
    if (rc < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_open_the_audio_encoder(), rc);
    out.stream = avformat_new_stream(output, nullptr);
    if (!out.stream || avcodec_parameters_from_context(out.stream->codecpar, c) < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_create_the_audio_stream());
    out.stream->time_base = c->time_base;
    return {};
}
Error encodeFrame(AVFormatContext* output, Encoder& encoder, AVFrame* frame, AVPacket* packet) {
    // VA-API encodes from its own surfaces: upload the NV12 frame first.
    AVFrame* uploaded = nullptr;
    if (frame && encoder.hardware()) {
        uploaded = av_frame_alloc();
        if (!uploaded || av_hwframe_get_buffer(encoder.frames, uploaded, 0) < 0 || av_hwframe_transfer_data(uploaded, frame, 0) < 0) { av_frame_free(&uploaded); return fail("recording_export_failed", putgd::strings::record::clip_exporter::couldnt_send_a_video_frame()); }
        uploaded->pts = frame->pts;
        uploaded->pict_type = frame->pict_type;
        frame = uploaded;
    }
    int rc = avcodec_send_frame(encoder.context, frame);
    av_frame_free(&uploaded);
    if (rc < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::encoding_failed(), rc);
    for (;;) {
        rc = avcodec_receive_packet(encoder.context, packet);
        if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) return {};
        if (rc < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::encoding_failed(), rc);
        av_packet_rescale_ts(packet, encoder.context->time_base, encoder.stream->time_base);
        packet->stream_index = encoder.stream->index;
        rc = av_interleaved_write_frame(output, packet);
        av_packet_unref(packet);
        if (rc < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::writing_the_output_failed(), rc);
    }
}
struct FrameDeleter { void operator()(AVFrame* f) const { av_frame_free(&f); } };
struct PacketDeleter { void operator()(AVPacket* p) const { av_packet_free(&p); } };
using FramePtr = std::unique_ptr<AVFrame, FrameDeleter>;
using PacketPtr = std::unique_ptr<AVPacket, PacketDeleter>;
// The GIF palette from the frames pass two encodes. palettegen's diff mode
// counts the first frame in full and then, wherever a pixel changes, the colour
// it changes from (FFmpeg 8.0 vf_palettegen.c, update_histogram_diff), so a
// colour that appears and stays to the end (a cover reaching the trim end, a
// last slide) was never counted and came out in the nearest earlier colour.
// After the last frame one more goes in with every byte inverted: every pixel
// changes, so the last frame is counted in full too, and the inverted frame,
// never followed by another, counts nothing.
//
// #1635: a frame added to a buffer source only waits in its queue until a sink
// asks for output, and palettegen answers only at EOF, so without a pull after
// every frame the whole export queued up as RGB (2.6 GiB for a 60 s 720p GIF).
struct PaletteStats {
    AVFilterGraph* graph = nullptr;
    AVFilterContext* source = nullptr;
    AVFilterContext* sink = nullptr;
    FramePtr last, early;  // early: a palette the graph gave before EOF (palettegen never does)
    ~PaletteStats() { if (graph) avfilter_graph_free(&graph); }
    // Frames arrive as packed RGB24 (the palette pass ends on format=rgb24).
    Error add(const AVFrame* frame, AVRational timeBase) {
        if (!graph) {
            graph = avfilter_graph_alloc();
            if (!graph) return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_allocate_a_filter_graph());
            const auto args = QStringLiteral("video_size=%1x%2:pix_fmt=%3:time_base=%4/%5:pixel_aspect=1/1").arg(frame->width).arg(frame->height).arg(frame->format).arg(timeBase.num).arg(timeBase.den);
            int rc = avfilter_graph_create_filter(&source, avfilter_get_by_name("buffer"), "in", args.toUtf8().constData(), nullptr, graph);
            AVFilterContext* palettegen = nullptr;
            if (rc >= 0) rc = avfilter_graph_create_filter(&palettegen, avfilter_get_by_name("palettegen"), "palettegen", "stats_mode=diff:max_colors=256", nullptr, graph);
            if (rc >= 0) rc = avfilter_graph_create_filter(&sink, avfilter_get_by_name("buffersink"), "out", nullptr, nullptr, graph);
            if (rc >= 0) rc = avfilter_link(source, 0, palettegen, 0);
            if (rc >= 0) rc = avfilter_link(palettegen, 0, sink, 0);
            if (rc >= 0) rc = avfilter_graph_config(graph, nullptr);
            if (rc < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_build_the_gif_palette(), rc);
        }
        last.reset(av_frame_clone(frame));
        if (!last) return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_keep_a_frame_the());
        int rc = av_buffersrc_add_frame_flags(source, last.get(), AV_BUFFERSRC_FLAG_KEEP_REF);
        if (rc >= 0) {
            // Let palettegen take the frame now rather than queue it.
            FramePtr out(av_frame_alloc());
            rc = av_buffersink_get_frame(sink, out.get());
            if (rc >= 0) early = std::move(out);
            if (rc == AVERROR(EAGAIN) || rc >= 0) rc = 0;
        }
        return rc < 0 ? fail("recording_export_failed", putgd::strings::record::clip_exporter::palette_build_failed(), rc) : Error{};
    }
    Error finish(FramePtr& palette) {
        if (!last) return {"recording_export_failed", putgd::strings::record::clip_exporter::the_trimmed_clip_produced_no(), {}};
        if (last->format != AV_PIX_FMT_RGB24) return {"recording_export_failed", putgd::strings::record::clip_exporter::unexpected_gif_palette_frame_format(), {}};
        FramePtr inverted(av_frame_alloc());
        inverted->format = last->format; inverted->width = last->width; inverted->height = last->height;
        if (av_frame_get_buffer(inverted.get(), 0) < 0) return {"recording_export_failed", putgd::strings::record::clip_exporter::cannot_allocate_a_frame_the(), {}};
        for (int y = 0; y < last->height; ++y) {
            const uint8_t* from = last->data[0] + qint64(y) * last->linesize[0];
            uint8_t* to = inverted->data[0] + qint64(y) * inverted->linesize[0];
            for (int x = 0; x < last->width * 3; ++x) to[x] = uint8_t(~from[x]);
        }
        inverted->pts = last->pts + 1;
        int rc = av_buffersrc_add_frame_flags(source, inverted.get(), 0);
        if (rc >= 0) rc = flushSource(source);
        if (rc >= 0) { palette.reset(av_frame_alloc()); rc = av_buffersink_get_frame(sink, palette.get()); }
        if (rc == AVERROR_EOF && early) { palette = std::move(early); rc = 0; }
        if (rc < 0) { palette.reset(); return fail("recording_export_failed", putgd::strings::record::clip_exporter::palette_build_failed(), rc); }
        return {};
    }
};

Error snapToFrames(const QString& path, const recording::KeptSpans& kept, const QList<RecordingMask>& masks, const std::atomic_bool& cancelled, FrameGrid& grid) {
    Input input;
    if (auto e = input.open(path, false)) return e;
    const auto* stream = input.format->streams[input.videoIndex];
    const auto timeBase = stream->time_base;
    const auto origin = streamOrigin(stream);
    // put.gd's working clips are its own Matroska: capture timestamps locked to
    // the capture cadence, stored in whole milliseconds. A frame stored at 33 ms
    // in a 60 fps clip is the grid frame at 33.333 ms, so half a millisecond of
    // slack places every stored frame on its true edge. A coarser time base
    // carries no such promise: there the bounds are strict.
    const qint64 tickUs = av_rescale_q(1, timeBase, microseconds);
    const qint64 slack = tickUs <= 1000 ? tickUs / 2 : 0;
    grid.slackUs = slack;
    const Error canceled{"cancelled", putgd::strings::record::failure::export_cancelled(), {}};
    std::set<qint64> frames, keys;
    PacketPtr packet(av_packet_alloc());
    bool positioned = false, ended = false;
    qint64 readUs = 0;
    int seeks = 0;
    // The first frame at or after `boundary`, nullopt when none follows it.
    auto firstFrameAtOrAfter = [&](qint64 boundary, std::optional<qint64>& found) -> Error {
        // Boundaries come in order; a far one is reached by seeking, a near one by reading on.
        if (!positioned || boundary > readUs + 1000000) {
            input.seekTo(boundary, path, false);
            if (!input.format) return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_reopen_the_working_clip());
            positioned = true;
            ended = false;
            ++seeks;
        }
        // Packets come in decode order: a frame that is shown before one read
        // earlier is a few packets behind it at most (H.264 reorders up to 16).
        constexpr qint64 lookahead = 16;
        auto seen = qint64(std::distance(frames.lower_bound(boundary - slack), frames.end()));
        while (!ended && seen < lookahead) {
            if (cancelled.load()) return canceled;
            const int rc = input.read(packet.get());
            if (rc == AVERROR_EOF) { ended = true; break; }
            if (rc < 0) return fail("recording_export_failed", putgd::strings::record::failure::clip_read(), rc);
            if (packet->stream_index == input.videoIndex && packet->pts != AV_NOPTS_VALUE) {
                const auto us = av_rescale_q(packet->pts - origin, timeBase, microseconds);
                if (frames.insert(us).second && us >= boundary - slack) ++seen;
                if (packet->flags & AV_PKT_FLAG_KEY) keys.insert(us);
                readUs = std::max<qint64>(readUs, us);
            }
            av_packet_unref(packet.get());
        }
        const auto it = frames.lower_bound(boundary - slack);
        found = it == frames.end() ? std::nullopt : std::optional<qint64>(*it);
        return {};
    };
    QList<recording::Span> spans;
    std::map<qint64, qint64> heldAt;  // span start -> the frame it opens on, for spans held at their start
    for (const auto& span : kept.spans()) {
        std::optional<qint64> start, end;
        if (auto e = firstFrameAtOrAfter(span.start, start)) return e;
        if (!start) break;  // no frame from here on: nothing later is kept either
        // The scan holds every frame from the keyframe it sought to before span.start,
        // so the one before the first frame found is the frame on screen at span.start.
        if (*start - span.start > floorIntervalUs) {
            if (const auto it = frames.lower_bound(span.start - slack); it != frames.begin()) {
                heldAt[span.start] = *std::prev(it);
                start = span.start;
            }
        }
        // The last kept frame lasts until the next frame: kept to there when that
        // is within a floor interval of the span's end, cut at the end otherwise.
        // (A span before a held one then always ends before it: no frame lies
        // between the two, so the next frame is over a floor interval away.)
        if (auto e = firstFrameAtOrAfter(span.end, end)) return e;
        const qint64 stop = end && *end - span.end <= floorIntervalUs ? *end : span.end;
        if (stop > *start) spans.append({*start, stop});
    }
    debugLog(QStringLiteral("export grid: %1 kept spans -> %2 on frames (%3 held at their start), %4 scan seeks").arg(kept.spans().size()).arg(spans.size()).arg(heldAt.size()).arg(seeks));
    grid.held.clear();
    if (spans.isEmpty()) { grid.map = {}; grid.keyframes.assign(keys.begin(), keys.end()); return {}; }
    RecordingEdit snapped;
    snapped.trimStart = spans.first().start;
    snapped.trimEnd = spans.last().end;
    for (int i = 0; i + 1 < spans.size(); ++i) if (spans[i].end < spans[i + 1].start) snapped.cuts.append({QString(), spans[i].end, spans[i + 1].start});
    grid.map = recording::KeptSpans(snapped, spans.last().end);
    for (const auto& span : grid.map.spans()) {
        const auto it = heldAt.find(span.start);
        grid.held.push_back(it == heldAt.end() ? std::nullopt : std::optional<qint64>(it->second));
    }
    // #1635: every frame over each mask's kept parts, read from a seek to each
    // part's start until enough frames past its end show none is still to come.
    // Overlapping parts, and parts within a second of each other, are read in
    // one pass, so no footage is read twice.
    QList<recording::Span> parts, ranges;
    for (const auto& mask : masks) if (!mask.annotation()) parts << grid.map.keptParts(mask.start - slack, mask.end + slack);
    std::sort(parts.begin(), parts.end(), [](const recording::Span& a, const recording::Span& b) { return a.start < b.start; });
    for (const auto& part : std::as_const(parts)) {
        if (!ranges.isEmpty() && part.start <= ranges.last().end + 1000000) ranges.last().end = std::max(ranges.last().end, part.end);
        else ranges.append(part);
    }
    for (const auto& range : std::as_const(ranges)) {
        input.seekTo(range.start, path, false);
        if (!input.format) return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_reopen_the_working_clip());
        ++seeks;
        // seekTo starts on a keyframe at or before the start, so every frame shown
        // from there is read; 16 past the end cover H.264's reordering.
        for (int beyond = 0; beyond < 16;) {
            if (cancelled.load()) return canceled;
            const int rc = input.read(packet.get());
            if (rc == AVERROR_EOF) break;
            if (rc < 0) return fail("recording_export_failed", putgd::strings::record::failure::clip_read(), rc);
            if (packet->stream_index == input.videoIndex && packet->pts != AV_NOPTS_VALUE) {
                const auto us = av_rescale_q(packet->pts - origin, timeBase, microseconds);
                frames.insert(us);
                if (packet->flags & AV_PKT_FLAG_KEY) keys.insert(us);
                if (us >= range.end) ++beyond;
            }
            av_packet_unref(packet.get());
        }
    }
    grid.keyframes.assign(keys.begin(), keys.end());
    grid.frames = std::move(frames);
    debugLog(QStringLiteral("export grid: %1 mask ranges scanned, %2 frame times, %3 seeks in all").arg(ranges.size()).arg(grid.frames.size()).arg(seeks));
    return {};
}

// Decodes the kept frames once through `graph`, each stamped with its output
// tick (FrameGrid::tickOf, time base 1/fps), handing every filtered frame to `consume`. Seeks to the keyframe at or
// before the first span and, past a cut that holds the keyframe the next span
// decodes from, to that keyframe: cut-out footage after it is never decoded.
// A span held at its start (FrameGrid::held) first gets the frame on screen
// there, the last one decoded before it, stamped at the span's output start.
// #1635: a span's last picture that rounds past its last tick takes that tick
// when the picture there is only a repeat (it would never be shown otherwise).
// Frames without a color matrix get `untagged`.
Error driveVideo(const QString& path, Graph& graph, const FrameGrid& grid, AVColorSpace untagged, const std::atomic_bool& cancelled, const std::function<Error(AVFrame*)>& consume) {
    const auto& spans = grid.map.spans();
    if (spans.isEmpty()) return {"recording_export_failed", putgd::strings::record::clip_exporter::the_trimmed_clip_produced_no(), {}};
    // A fresh demuxer per pass: seeking a Matroska file back after EOF lands on a later keyframe.
    Input input;
    if (auto e = input.open(path, false)) return e;
    input.seekTo(grid.decodeFrom(0), path, false);
    if (!input.format) return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_reopen_the_working_clip());
    const auto timeBase = input.format->streams[input.videoIndex]->time_base;
    const auto origin = streamOrigin(input.format->streams[input.videoIndex]);
    PacketPtr packet(av_packet_alloc());
    FramePtr frame(av_frame_alloc()), filtered(av_frame_alloc()), previous(av_frame_alloc()), late(av_frame_alloc());
    bool inputDone = false, heldPushed = false, haveLate = false;
    qint64 lastTick = -1;  // the last tick a frame of the current span was pushed on
    int pushed = 0, pulled = 0, seeks = 0, lastRc = 0;
    qsizetype span = 0;
    qint64 previousAt = std::numeric_limits<qint64>::min();  // source time of `previous`, the last frame decoded
    auto drain = [&]() -> Error {
        for (;;) {
            const int rc = av_buffersink_get_frame(graph.sink, filtered.get());
            lastRc = rc;
            if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) return {};
            ++pulled;
            if (rc < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::filtering_failed(), rc);
            const auto error = consume(filtered.get());
            av_frame_unref(filtered.get());
            if (error) return error;
        }
    };
    // The source ends at the last tick, so the rate filter holds the last kept
    // frame for as long as it lasted in the clip.
    auto finish = [&](const char* why) -> Error {
        const int rc = av_buffersrc_close(graph.source, grid.totalTicks, 0);
        if (rc < 0 && rc != AVERROR_EOF) return fail("recording_export_failed", putgd::strings::record::clip_exporter::filtering_failed(), rc);
        auto e = drain();
        debugLog(QStringLiteral("drive: %1 after pushed=%2 pulled=%3 seeks=%4 lastRc=%5").arg(QLatin1String(why)).arg(pushed).arg(pulled).arg(seeks).arg(lastRc));
        return e;
    };
    auto decodeFailed = [&](int rc) { return fail("recording_export_failed", putgd::strings::record::clip_exporter::decoding_failed_name_code_rc(QString::fromUtf8(input.video->codec->name), rc), rc); };
    // Hands one frame to the graph. Once trim has passed its end the graph
    // reports EOF upstream and sourceEnded is set: nothing more is wanted.
    bool sourceEnded = false;
    auto push = [&](AVFrame* f) -> Error {
        if (f->colorspace == AVCOL_SPC_UNSPECIFIED) f->colorspace = untagged;
        const int rc = av_buffersrc_add_frame_flags(graph.source, f, AV_BUFFERSRC_FLAG_KEEP_REF);
        ++pushed;
        if (rc == AVERROR_EOF) { sourceEnded = true; auto e = drain(); debugLog(QStringLiteral("drive: source EOF after pushed=%1 pulled=%2 seeks=%3 lastRc=%4").arg(pushed).arg(pulled).arg(seeks).arg(lastRc)); return e; }
        if (rc < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::filtering_failed(), rc);
        return drain();
    };
    // Ends span `span`: its late picture, if any, takes the last tick when only a repeat is there.
    auto closeSpan = [&]() -> Error {
        const qint64 last = grid.firstTick[size_t(span)] + grid.ticks[size_t(span)] - 1;
        Error e;
        if (haveLate && grid.ticks[size_t(span)] > 0 && lastTick < last) { late->pts = last; e = push(late.get()); }
        av_frame_unref(late.get());
        haveLate = false;
        lastTick = -1;
        return e;
    };
    while (!inputDone) {
        if (cancelled.load()) return {"cancelled", putgd::strings::record::failure::export_cancelled(), {}};
        int rc = input.read(packet.get());
        if (rc == AVERROR_EOF) { avcodec_send_packet(input.video, nullptr); inputDone = true; }
        else if (rc < 0) return fail("recording_export_failed", putgd::strings::record::failure::clip_read(), rc);
        else if (packet->stream_index != input.videoIndex) { av_packet_unref(packet.get()); continue; }
        else {
            rc = avcodec_send_packet(input.video, packet.get());
            av_packet_unref(packet.get());
            if (rc < 0 && rc != AVERROR(EAGAIN)) return decodeFailed(rc);
        }
        for (;;) {
            rc = avcodec_receive_frame(input.video, frame.get());
            if (rc == AVERROR(EAGAIN)) break;
            if (rc == AVERROR_EOF) { if (auto e = closeSpan(); e || sourceEnded) return e; return finish("input EOF"); }
            if (rc < 0) return decodeFailed(rc);
            const auto at = av_rescale_q(frame->best_effort_timestamp - origin, timeBase, microseconds);
            bool seek = false;
            for (;;) {
                // A held span opens on the last frame decoded before its start, once the
                // first frame at or past that start shows it is the one on screen there.
                if (const auto& held = grid.held[size_t(span)]; held && !heldPushed && at >= spans[span].start && previousAt >= *held && previousAt < spans[span].start) {
                    heldPushed = true;
                    previous->pts = lastTick = grid.firstTick[size_t(span)];
                    previous->duration = 1;
                    if (auto e = push(previous.get()); e || sourceEnded) { av_frame_unref(frame.get()); return e; }
                }
                if (at < spans[span].end) break;
                if (auto e = closeSpan(); e || sourceEnded) { av_frame_unref(frame.get()); return e; }
                heldPushed = false;
                // Decoding on through the cut wastes nothing when the next span's
                // keyframe lies before the cut; when the cut holds it, jump there.
                if (++span == spans.size()) break;
                seek = grid.keyframeAtOrBefore(grid.decodeFrom(span)) > spans[span - 1].end;
            }
            if (span == spans.size()) { av_frame_unref(frame.get()); return finish("last span"); }
            if (seek) {
                av_frame_unref(frame.get());
                av_frame_unref(previous.get());
                previousAt = std::numeric_limits<qint64>::min();
                input.seekTo(grid.decodeFrom(span), path, false);
                if (!input.format) return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_reopen_the_working_clip());
                ++seeks;
                inputDone = false;
                break;  // the decoder was flushed; read on from the keyframe
            }
            av_frame_unref(previous.get());
            if (av_frame_ref(previous.get(), frame.get()) < 0) { av_frame_unref(frame.get()); return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_keep_a_decoded_frame()); }
            previousAt = at;
            if (at < spans[span].start) { av_frame_unref(frame.get()); continue; }
            frame->pts = grid.tickOf(span, at);
            frame->duration = 1;
            if (frame->pts >= grid.firstTick[size_t(span)] + grid.ticks[size_t(span)]) {
                // Past the span's last tick: kept aside in case it is the span's last picture.
                av_frame_unref(late.get());
                av_frame_move_ref(late.get(), frame.get());
                haveLate = true;
                continue;
            }
            lastTick = frame->pts;
            const auto e = push(frame.get());
            av_frame_unref(frame.get());
            // Once trim has passed its end the graph reports EOF upstream: we are done.
            if (e || sourceEnded) return e;
        }
    }
    if (span < spans.size()) { if (auto e = closeSpan(); e || sourceEnded) return e; }
    return finish("input done");
}
// #1613: cuts the trimmed audio (48 kHz float, counted in samples from the first
// kept frame) to the kept spans, laid end to end, and queues it for the encoder
// in whole frames. Each side of a seam fades over 4 ms, so a join never clicks.
// #1635: each grid span fills exactly its ticks' share of the output, so audio
// and video stay together across any number of seams, but only the edit's own
// kept time is heard: where the grid runs a span past the edit's end (up to the
// next frame) or the ticks outlast the span, the output gets silence instead.
struct KeptAudio {
    static constexpr qint64 fade = 192;
    struct Range { qint64 from = 0, to = 0; };
    // A span's source samples [from, to) of the trimmed stream, the audible
    // parts of them, and the output samples it fills (to - from plus silence).
    struct Piece { qint64 from = 0, to = 0, length = 0; QList<Range> audible; };
    QList<Piece> pieces;
    qsizetype current = 0;
    qint64 done = 0;      // output samples of the current piece queued so far
    AVAudioFifo* fifo = nullptr;
    qint64 position = 0;  // samples of the clip's audio seen so far, from its first video frame
    std::vector<float> zeros;
    ~KeptAudio() { if (fifo) av_audio_fifo_free(fifo); }
    // slack: half the audio container's tick in samples (24 for Matroska's
    // millisecond). A stored audio time is that far from the true one at most,
    // so a sample just before a kept start could land just after it: each kept
    // range is heard from `slack` samples in at both ends, never from outside it.
    KeptAudio(const FrameGrid& grid, const recording::KeptSpans& kept, AVSampleFormat format, int channels, qint64 slack) {
        const auto& spans = grid.map.spans();
        // The first sample at or after a clip time (sample 0 is the clip's first
        // video frame): a half-open edge [a, b) holds the samples from sample(a)
        // up to, not including, sample(b), none from outside it.
        auto sample = [](qint64 us) -> qint64 { return av_rescale_rnd(us, 48000, 1000000, AV_ROUND_UP); };
        for (qsizetype i = 0; i < spans.size(); ++i) {
            Piece piece;
            piece.from = sample(spans[i].start);
            piece.length = av_rescale(grid.firstTick[size_t(i)] + grid.ticks[size_t(i)], 48000, grid.fps) - av_rescale(grid.firstTick[size_t(i)], 48000, grid.fps);
            piece.to = piece.from + piece.length;
            if (i + 1 < spans.size()) piece.to = std::min(piece.to, sample(spans[i + 1].start));
            for (const auto& part : kept.keptParts(spans[i].start, av_rescale(piece.to, 1000000, 48000) + 1)) {
                const Range range{std::max(piece.from, sample(part.start) + slack), std::min(piece.to, sample(part.end) - slack)};
                if (range.from < range.to) piece.audible.append(range);
            }
            if (piece.length > 0) pieces.append(piece);
        }
        fifo = av_audio_fifo_alloc(format, channels, 4096);
        zeros.assign(size_t(4096) * size_t(std::max(1, channels)), 0.0f);
    }
    // Queues `count` samples of silence.
    Error silence(qint64 count) {
        void* parts[AV_NUM_DATA_POINTERS];
        for (auto& part : parts) part = zeros.data();
        while (count > 0) {
            const int n = int(std::min<qint64>(count, 4096));
            if (av_audio_fifo_write(fifo, parts, n) < n) return {"recording_export_failed", putgd::strings::record::clip_exporter::cannot_queue_the_clip_audio(), {}};
            count -= n;
        }
        return {};
    }
    // The gain of sample n of piece k: 0 outside its audible parts, a fade at
    // their edges (not at the very start or end of the output).
    double gain(qsizetype k, qint64 n) const {
        const auto& piece = pieces[k];
        for (const auto& range : piece.audible) {
            if (n < range.from || n >= range.to) continue;
            const qint64 length = std::min(fade, (range.to - range.from) / 2);
            if (length <= 0) return 1.0;
            double g = 1.0;
            if (!(k == 0 && range.from == piece.from) && n < range.from + length) g = std::min(g, (double(n - range.from) + 0.5) / double(length));
            if (!(k + 1 == pieces.size() && range.to == piece.to) && n >= range.to - length) g = std::min(g, (double(range.to - n) - 0.5) / double(length));
            return g;
        }
        return 0.0;
    }
    // Takes one filtered frame (packed or planar float), fading it in place at the seams.
    Error take(AVFrame* in) {
        const qint64 from = position, to = position + in->nb_samples;
        position = to;
        const auto format = AVSampleFormat(in->format);
        if (format != AV_SAMPLE_FMT_FLT && format != AV_SAMPLE_FMT_FLTP) return {"recording_export_failed", putgd::strings::record::clip_exporter::unexpected_audio_sample_format(), {}};
        if (av_frame_make_writable(in) < 0) return {"recording_export_failed", putgd::strings::record::clip_exporter::cannot_cut_the_clip_audio(), {}};
        const bool planar = av_sample_fmt_is_planar(format);
        const int channels = in->ch_layout.nb_channels;
        while (current < pieces.size()) {
            const auto& piece = pieces[current];
            if (piece.from >= to) break;
            const qint64 a = std::max(from, piece.from + done), b = std::min(to, piece.to);
            if (a < b) {
                for (qint64 n = a; n < b; ++n) {
                    const double g = gain(current, n);
                    if (g == 1.0) continue;
                    const qint64 i = n - from;
                    for (int c = 0; c < channels; ++c) {
                        if (planar) reinterpret_cast<float*>(in->extended_data[c])[i] *= float(g);
                        else reinterpret_cast<float*>(in->data[0])[i * channels + c] *= float(g);
                    }
                }
                void* parts[AV_NUM_DATA_POINTERS] = {};
                const int bytes = av_get_bytes_per_sample(format);
                if (planar) for (int c = 0; c < channels && c < AV_NUM_DATA_POINTERS; ++c) parts[c] = in->extended_data[c] + (a - from) * bytes;
                else parts[0] = in->data[0] + (a - from) * bytes * channels;
                if (av_audio_fifo_write(fifo, parts, int(b - a)) < int(b - a)) return {"recording_export_failed", putgd::strings::record::clip_exporter::cannot_queue_the_clip_audio(), {}};
                done += b - a;
            }
            if (to < piece.to) break;
            // The piece's source is used up: silence fills the rest of its output time.
            if (auto e = silence(piece.length - done)) return e;
            ++current;
            done = 0;
        }
        return {};
    }
    // After the last audio: up to `limit` samples of the silence for the output
    // time the audio did not reach (finished() once it is all queued). Called
    // in encoder-sized batches, so an audio track that ends early never queues
    // its whole silent tail at once.
    bool finished() const { return current >= pieces.size(); }
    Error finish(qint64 limit) {
        while (limit > 0 && current < pieces.size()) {
            const qint64 n = std::min(limit, pieces[current].length - done);
            if (auto e = silence(n)) return e;
            done += n;
            limit -= n;
            if (done >= pieces[current].length) { ++current; done = 0; }
        }
        return {};
    }
};
// Aborts blocking I/O on cancel and reports MP4 +faststart trailer rewrites as bytes_written grows.
struct IoProgress {
    const std::atomic_bool& cancelled;
    AVFormatContext* output = nullptr;
    bool finalizing = false;
    qint64 preTrailerBytes = 0, lastWritten = 0;
    std::function<void(double)> report;
    static int callback(void* opaque) {
        auto* self = static_cast<IoProgress*>(opaque);
        if (self->cancelled.load()) return 1;
        if (self->finalizing && self->output && self->output->pb) {
            const qint64 written = self->output->pb->bytes_written;
            if (written > self->lastWritten) {
                self->lastWritten = written;
                const double share = self->preTrailerBytes > 0 ? std::min(1.0, double(written - self->preTrailerBytes) / double(self->preTrailerBytes)) : 0.5;
                self->report(0.98 + 0.019 * share);
            }
        }
        return 0;
    }
};

struct BsfDeleter { void operator()(AVBSFContext* b) const { av_bsf_free(&b); } };
using BsfPtr = std::unique_ptr<AVBSFContext, BsfDeleter>;

// Initializes FFmpeg's h264_metadata bitstream filter to stamp #4290/#4291's
// exact H.264 SPS VUI (video_full_range_flag=0, colour_primaries=1,
// transfer_characteristics=1, matrix_coefficients=6) onto both avcC extradata
// (par_out) and any in-band SPS NALUs offline during MP4 stream-copy, keeping
// live recording bitstream handling untouched. Fail-closed on any error.
bool initH264VuiBsf(const AVCodecParameters* vpar, AVRational timeBase, BsfPtr& out) {
    out.reset();
    if (!vpar || vpar->codec_id != AV_CODEC_ID_H264 || vpar->extradata_size <= 0) return false;
    const AVBitStreamFilter* filter = av_bsf_get_by_name("h264_metadata");
    if (!filter) return false;
    AVBSFContext* raw = nullptr;
    if (av_bsf_alloc(filter, &raw) < 0 || !raw) return false;
    BsfPtr bsf(raw);
    if (avcodec_parameters_copy(bsf->par_in, vpar) < 0) return false;
    bsf->time_base_in = timeBase;
    if (av_opt_set_int(bsf->priv_data, "video_full_range_flag", 0, 0) < 0
        || av_opt_set_int(bsf->priv_data, "colour_primaries", 1, 0) < 0
        || av_opt_set_int(bsf->priv_data, "transfer_characteristics", 1, 0) < 0
        || av_opt_set_int(bsf->priv_data, "matrix_coefficients", 6, 0) < 0
        || av_bsf_init(bsf.get()) < 0) {
        return false;
    }
    if (!bsf->par_out || bsf->par_out->extradata_size <= 0) return false;
    out = std::move(bsf);
    return true;
}

// Encodes a single steady-state silent AAC-LC packet matching `apar` (exact
// AudioSpecificConfig, sample rate, channel layout, 1024 samples/frame) so
// late-starting PipeWire audio (#86) can be padded with silence from t=0
// without relying on positive empty-dwell MP4 edit lists.
bool makeSilentAacPacket(const AVCodecParameters* apar, QByteArray& silentFrame, int& frameSamples) {
    if (!apar || apar->codec_id != AV_CODEC_ID_AAC || apar->extradata_size < 2
        || apar->sample_rate <= 0 || apar->ch_layout.nb_channels <= 0) {
        return false;
    }
    if (((apar->extradata[0] >> 3) & 0x1f) != 2) return false; // AAC-LC only
    const AVCodec* enc = avcodec_find_encoder_by_name("aac");
    if (!enc) enc = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (!enc) return false;
    AVCodecContext* rawCtx = avcodec_alloc_context3(enc);
    if (!rawCtx) return false;
    std::unique_ptr<AVCodecContext, void (*)(AVCodecContext*)> ctx(rawCtx, [](AVCodecContext* c) { avcodec_free_context(&c); });
    ctx->sample_rate = apar->sample_rate;
    if (av_channel_layout_copy(&ctx->ch_layout, &apar->ch_layout) < 0) return false;
    ctx->sample_fmt = AV_SAMPLE_FMT_FLTP;
    ctx->bit_rate = 128000;
    ctx->time_base = {1, apar->sample_rate};
    ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (avcodec_open2(ctx.get(), enc, nullptr) < 0) return false;
    if (ctx->frame_size != 1024 || ctx->extradata_size != apar->extradata_size
        || std::memcmp(ctx->extradata, apar->extradata, size_t(apar->extradata_size)) != 0) {
        return false;
    }
    FramePtr frame(av_frame_alloc());
    PacketPtr pkt(av_packet_alloc());
    if (!frame || !pkt) return false;
    frame->format = ctx->sample_fmt;
    frame->sample_rate = ctx->sample_rate;
    frame->nb_samples = ctx->frame_size;
    if (av_channel_layout_copy(&frame->ch_layout, &ctx->ch_layout) < 0) return false;
    if (av_frame_get_buffer(frame.get(), 0) < 0) return false;
    av_samples_set_silence(frame->extended_data, 0, frame->nb_samples, frame->ch_layout.nb_channels, AVSampleFormat(frame->format));
    QByteArray lastPacket;
    auto drain = [&]() -> bool {
        for (;;) {
            const int rc = avcodec_receive_packet(ctx.get(), pkt.get());
            if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) return true;
            if (rc < 0) return false;
            if (pkt->size > 0) lastPacket = QByteArray(reinterpret_cast<const char*>(pkt->data), pkt->size);
            av_packet_unref(pkt.get());
        }
    };
    // Send two silent frames so the second packet is post-priming steady-state silence.
    for (int i = 0; i < 2; ++i) {
        frame->pts = qint64(i) * ctx->frame_size;
        if (avcodec_send_frame(ctx.get(), frame.get()) < 0 || !drain()) return false;
    }
    if (lastPacket.isEmpty() && (avcodec_send_frame(ctx.get(), nullptr) < 0 || !drain())) return false;
    if (lastPacket.isEmpty()) return false;
    silentFrame = lastPacket;
    frameSamples = ctx->frame_size;
    return true;
}

struct CodecCtxDeleter { void operator()(AVCodecContext* c) const { avcodec_free_context(&c); } };
struct AudioFifoDeleter { void operator()(AVAudioFifo* f) const { av_audio_fifo_free(f); } };
using CodecCtxPtr = std::unique_ptr<AVCodecContext, CodecCtxDeleter>;
using AudioFifoPtr = std::unique_ptr<AVAudioFifo, AudioFifoDeleter>;

// Stream-copy fast path for completely unedited MP4 H.264 exports: remuxes
// H.264 video packets directly into a +faststart MP4 without decoding or
// re-encoding video, stamping H.264 SPS VUI (1/1/6/0) offline via h264_metadata
// so both avcC and in-band SPS match #4291's color contract. Clean AAC audio
// streams are stream-copied as well (with silent AAC-LC priming for PipeWire
// late starts up to 150 ms); when audio cannot be stream-copied (mid-stream
// PipeWire/pause gaps > 3 ms, late start > 150 ms, or non-AAC input audio),
// video is still stream-copied while ONLY the audio stream runs through #4291's
// decode -> aresample -> aac pipeline (videoEncoder="copy", audioEncoder="aac").
// Runs ONLY when nothing was edited or hidden (no trim, no cuts, no privacy
// masks, no annotations/overlays, no resolution/FPS scaling, no audio mute,
// exact #4291 container/stream colorimetry, and within sane bitrate bounds so a
// CBR-bloated working clip is re-encoded instead). Fail-closed: returns true
// when handled (either succeeded or failed with a hard error/cancel in `error`),
// or false to fall through cleanly to the full decode/filter/encode pipeline.
bool tryRemuxMp4(const ExportRequest& request, const QSize& outputSize, int fps, bool wantAudio,
                 const std::atomic_bool& cancelled, const std::function<void(double)>& progress,
                 ExportResult& result, Error& error) {
    // Strict guard: never remux if ANY edit, cover, annotation, scaling, codec/container
    // change, or explicit encoder override is active.
    if (request.edit.trimStart != 0) return false;
    if (request.edit.trimEnd.has_value() && *request.edit.trimEnd < request.durationUs) return false;
    if (!request.edit.cuts.isEmpty() || !request.edit.masks.isEmpty() || !request.labels.isEmpty()) return false;
    if (request.config.format != QLatin1String("mp4") || request.config.codec != QLatin1String("h264")) return false;
    if (!qEnvironmentVariable("PUTGD_RECORD_EXPORT_ENCODERS").isEmpty()) return false;
    if (outputSize != request.canvas || outputSize.width() < 2 || outputSize.height() < 2) return false;

    AVFormatContext* inFmt = nullptr;
    if (avformat_open_input(&inFmt, QFile::encodeName(request.input).constData(), nullptr, nullptr) < 0) return false;
    std::unique_ptr<AVFormatContext, void (*)(AVFormatContext*)> inGuard(inFmt, [](AVFormatContext* f) { avformat_close_input(&f); });
    if (avformat_find_stream_info(inFmt, nullptr) < 0) return false;

    const int videoIdx = av_find_best_stream(inFmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (videoIdx < 0) return false;
    const AVStream* inVideo = inFmt->streams[videoIdx];
    const AVCodecParameters* vpar = inVideo->codecpar;
    if (vpar->codec_id != AV_CODEC_ID_H264 || vpar->width != outputSize.width() || vpar->height != outputSize.height()) return false;
    if (vpar->format != AV_PIX_FMT_YUV420P || vpar->extradata_size <= 0) return false;
    if (inVideo->start_time == AV_NOPTS_VALUE) return false;
    // #4290/#4291: stream-copy ONLY when the recorded stream carries the exact
    // export colorimetry (limited-range BT.601 matrix with BT.709 primaries and
    // transfer — from Matroska container tags on AMD vah264enc and container +
    // SPS VUI on x264enc). Legacy BT.709, untagged, 6/6/6, 1/13/1, Intel
    // vah264lpenc, and openh264enc clips fall back cleanly to normal export.
    if (vpar->color_range != AVCOL_RANGE_MPEG || vpar->color_space != AVCOL_SPC_SMPTE170M
        || vpar->color_primaries != AVCOL_PRI_BT709 || vpar->color_trc != AVCOL_TRC_BT709) {
        return false;
    }
    // Fail closed early if FFmpeg's h264_metadata BSF is unavailable.
    if (!av_bsf_get_by_name("h264_metadata")) return false;

    // Bypass remux when the requested FPS differs from the recorded stream's rate.
    const double rFps = (inVideo->r_frame_rate.num > 0 && inVideo->r_frame_rate.den > 0) ? av_q2d(inVideo->r_frame_rate) : 0.0;
    const double avgFps = (inVideo->avg_frame_rate.num > 0 && inVideo->avg_frame_rate.den > 0) ? av_q2d(inVideo->avg_frame_rate) : 0.0;
    const double nominalFps = (rFps > 0.0 && rFps <= 240.0) ? rFps : (avgFps > 0.0 && avgFps <= 240.0) ? avgFps : 0.0;
    if (nominalFps <= 0.0 || std::abs(nominalFps - double(fps)) > 1.0) return false;
    if (avgFps > 0.0 && avgFps <= 240.0 && avgFps > double(fps) + 1.5) return false;

    // Audio mode selection: muting an audio-bearing clip bypasses remux as before.
    // When audio is wanted, try zero-decode AAC packet copy first (matching
    // AudioSpecificConfig, late start in [-30 ms, +150 ms], mid-stream gaps
    // <= 3 ms). If any audio copy guard trips (e.g. PipeWire 210-231 ms gaps,
    // pause holes > 3 ms, late start > 150 ms, or non-AAC input), keep video
    // stream-copied and transcode ONLY audio via #4291's aresample + aac path.
    constexpr qint64 maxAudioLateStartUs = 150'000;
    const int audioIdx = av_find_best_stream(inFmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    const AVStream* inAudio = nullptr;
    bool audioCanCopy = false;
    const qint64 vOrigin = inVideo->start_time;
    const qint64 vOriginUs = av_rescale_q(vOrigin, inVideo->time_base, microseconds);
    if (audioIdx >= 0) {
        if (!wantAudio) return false;
        inAudio = inFmt->streams[audioIdx];
        if (inAudio->time_base.num <= 0 || inAudio->time_base.den <= 0) return false;
        const AVCodecParameters* apar = inAudio->codecpar;
        audioCanCopy = (apar->codec_id == AV_CODEC_ID_AAC && apar->extradata_size > 0
                        && apar->sample_rate > 0 && apar->ch_layout.nb_channels > 0
                        && inAudio->start_time != AV_NOPTS_VALUE);
        if (audioCanCopy) {
            const qint64 aStartUs = av_rescale_q(inAudio->start_time, inAudio->time_base, microseconds);
            if (aStartUs < vOriginUs - 30'000 || aStartUs - vOriginUs > maxAudioLateStartUs)
                audioCanCopy = false;
        }
    }

    // Bitrate guard: allow working clips up to the recorder's VBR ceiling
    // (~0.10 bpp video + AAC audio + Matroska framing, e.g. ~6.45 Mbps on dense
    // 1080p30 scrolling text where h264_vaapi re-encode actually inflates the
    // file 2.4-3.6x), while bypassing runaway unbounded clips (>18-23 Mbps).
    // When audio is non-AAC (e.g., uncompressed PCM that will be transcoded to
    // 128 kbps AAC), defer the guard until the pre-scan sums actual video bytes
    // so uncompressed audio does not falsely trip the video bitrate ceiling.
    const qint64 inputBytes = QFileInfo(request.input).size();
    const double durSec = request.durationUs > 0 ? double(request.durationUs) / 1e6
                        : (inFmt->duration > 0 ? double(inFmt->duration) / double(AV_TIME_BASE) : 0.0);
    const double maxRemuxBps = std::clamp(double(outputSize.width()) * outputSize.height() * fps * 0.11 + 250'000.0, 1'500'000.0, 18'000'000.0);
    if ((!inAudio || audioCanCopy) && durSec >= 2.0 && inputBytes > 0) {
        const double avgBps = (double(inputBytes) * 8.0) / durSec;
        if (avgBps > maxRemuxBps) {
            debugLog(QStringLiteral("remux skipped: bitrate %1 kbps exceeds guard %2 kbps").arg(avgBps / 1000.0, 0, 'f', 0).arg(maxRemuxBps / 1000.0, 0, 'f', 0));
            return false;
        }
    }

    // Read-only pre-scan over the input packets BEFORE opening the output file
    // or reporting progress: any video disqualifier (missing keyframe, B-frames,
    // non-monotonic DTS) returns false cleanly with zero partial writes and zero
    // backward progress jumps. Audio disqualifiers (pause or PipeWire gaps
    // > 3 ms, late start > 150 ms, irregular priming) switch audio to hybrid
    // decode -> aresample -> aac while keeping video stream-copied (#130, #86).
    constexpr qint64 maxAudioGapUs = 3'000;
    const qint64 aOrigin = inAudio ? av_rescale_q(vOriginUs, microseconds, inAudio->time_base) : 0;
    PacketPtr pkt(av_packet_alloc()), pendingVideo(av_packet_alloc()), filteredVideo(av_packet_alloc());
    if (!pkt || !pendingVideo || !filteredVideo) return false;
    QByteArray silentAacFrame;
    int silentAacSamples = 0;
    qint64 scanMaxVideoEndUs = 0;
    qint64 scanVideoBytes = 0;
    {
        int scanVideoFrames = 0;
        qint64 scanLastVideoDts = 0, scanLastAudioDts = 0, scanLastAudioPtsUs = 0, scanLastAudioDurUs = 0;
        qint64 scanFirstAudioPtsUs = 0, scanFirstAudioDurUs = 0;
        bool scanHaveVideoDts = false, scanHaveAudio = false;
        while (true) {
            if (cancelled.load()) {
                error = {"cancelled", putgd::strings::record::failure::export_cancelled(), {}};
                return true;
            }
            const int scanRc = av_read_frame(inFmt, pkt.get());
            if (scanRc == AVERROR_EOF) break;
            if (scanRc < 0) return false;

            if (pkt->stream_index == videoIdx) {
                if (pkt->pts == AV_NOPTS_VALUE) { av_packet_unref(pkt.get()); return false; }
                const qint64 vPts = pkt->pts - vOrigin;
                const qint64 vDts = (pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pkt->pts) - vOrigin;
                if (scanVideoFrames == 0) {
                    if (!(pkt->flags & AV_PKT_FLAG_KEY) || std::abs(av_rescale_q(vPts, inVideo->time_base, microseconds)) > 1000) {
                        av_packet_unref(pkt.get()); return false;
                    }
                }
                // Reject negative timestamps, B-frame reordering (vPts != vDts), or non-monotonic DTS.
                if (vPts < 0 || vDts < 0 || vPts != vDts || (scanHaveVideoDts && vDts <= scanLastVideoDts)) {
                    av_packet_unref(pkt.get()); return false;
                }
                const qint64 ptsUs = av_rescale_q(vPts, inVideo->time_base, microseconds);
                if ((request.edit.trimEnd.has_value() && ptsUs >= *request.edit.trimEnd)
                    || (request.durationUs > 0 && ptsUs >= request.durationUs + 50'000)) {
                    av_packet_unref(pkt.get()); return false;
                }
                const qint64 pktDurUs = pkt->duration > 0
                    ? av_rescale_q(pkt->duration, inVideo->time_base, microseconds)
                    : (1'000'000 / fps);
                scanMaxVideoEndUs = std::max(scanMaxVideoEndUs, ptsUs + pktDurUs);
                if (pkt->size > 0) scanVideoBytes += pkt->size;
                scanLastVideoDts = vDts;
                scanHaveVideoDts = true;
                ++scanVideoFrames;
            } else if (inAudio && audioCanCopy && pkt->stream_index == audioIdx) {
                if (pkt->pts == AV_NOPTS_VALUE) {
                    audioCanCopy = false;
                } else {
                    const qint64 aPts = pkt->pts - aOrigin;
                    const qint64 aDts = (pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pkt->pts) - aOrigin;
                    const qint64 ptsUs = av_rescale_q(aPts, inAudio->time_base, microseconds);
                    if (request.durationUs > 0 && ptsUs >= request.durationUs) {
                        av_packet_unref(pkt.get());
                        continue;
                    }
                    const qint64 durUs = pkt->duration > 0
                        ? av_rescale_q(pkt->duration, inAudio->time_base, microseconds)
                        : (inAudio->codecpar->frame_size > 0 && inAudio->codecpar->sample_rate > 0
                            ? av_rescale(inAudio->codecpar->frame_size, 1'000'000, inAudio->codecpar->sample_rate) : 21333);
                    if (ptsUs < -30'000 || aPts < aDts || (scanHaveAudio && aDts <= scanLastAudioDts)
                        || durUs <= 0 || (scanHaveAudio && std::abs(ptsUs - (scanLastAudioPtsUs + scanLastAudioDurUs)) > maxAudioGapUs)) {
                        audioCanCopy = false;
                    } else if (!scanHaveAudio) {
                        if (ptsUs > maxAudioLateStartUs) {
                            audioCanCopy = false;
                        } else {
                            scanFirstAudioPtsUs = ptsUs;
                            scanFirstAudioDurUs = durUs;
                            scanLastAudioDts = aDts;
                            scanLastAudioPtsUs = ptsUs;
                            scanLastAudioDurUs = durUs;
                            scanHaveAudio = true;
                        }
                    } else {
                        scanLastAudioDts = aDts;
                        scanLastAudioPtsUs = ptsUs;
                        scanLastAudioDurUs = durUs;
                    }
                }
            }
            av_packet_unref(pkt.get());
        }
        if (scanVideoFrames < 1) return false;
        if (inAudio && audioCanCopy && scanHaveAudio && scanFirstAudioPtsUs > 0) {
            const qint64 expectedFrameUs = av_rescale(1024, 1'000'000, inAudio->codecpar->sample_rate);
            if (std::abs(scanFirstAudioDurUs - expectedFrameUs) > 3'000
                || !makeSilentAacPacket(inAudio->codecpar, silentAacFrame, silentAacSamples)) {
                audioCanCopy = false;
            }
        }
    }
    const bool transcodeAudio = (inAudio != nullptr && !audioCanCopy);
    if (transcodeAudio && durSec >= 2.0 && scanVideoBytes > 0) {
        const double estOutBps = (double(scanVideoBytes) * 8.0) / durSec + 128'000.0;
        if (estOutBps > maxRemuxBps) {
            debugLog(QStringLiteral("remux skipped: video+aac bitrate %1 kbps exceeds guard %2 kbps").arg(estOutBps / 1000.0, 0, 'f', 0).arg(maxRemuxBps / 1000.0, 0, 'f', 0));
            return false;
        }
    }

    // Reopen input cleanly from byte 0 (already hot in OS page cache) so no
    // demuxer seek edge case can skip negative-PTS AAC priming packets.
    inGuard.reset();
    inFmt = nullptr;
    if (avformat_open_input(&inFmt, QFile::encodeName(request.input).constData(), nullptr, nullptr) < 0) return false;
    inGuard.reset(inFmt);
    if (avformat_find_stream_info(inFmt, nullptr) < 0) return false;
    if (videoIdx >= int(inFmt->nb_streams) || (inAudio && audioIdx >= int(inFmt->nb_streams))) return false;
    inVideo = inFmt->streams[videoIdx];
    vpar = inVideo->codecpar;
    inAudio = inAudio ? inFmt->streams[audioIdx] : nullptr;

    // Initialize offline h264_metadata VUI stamper and (for hybrid mode) audio
    // decoder/filter/encoder BEFORE opening the output file so any setup
    // failure falls back cleanly to full export with zero partial writes.
    BsfPtr vuiBsf;
    if (!initH264VuiBsf(vpar, inVideo->time_base, vuiBsf)) return false;

    CodecCtxPtr audioDec;
    if (transcodeAudio) {
        const AVCodec* aCodec = avcodec_find_decoder(inAudio->codecpar->codec_id);
        if (!aCodec) return false;
        audioDec.reset(avcodec_alloc_context3(aCodec));
        if (!audioDec || avcodec_parameters_to_context(audioDec.get(), inAudio->codecpar) < 0
            || avcodec_open2(audioDec.get(), aCodec, nullptr) < 0) {
            return false;
        }
        if (audioDec->sample_rate <= 0 || audioDec->sample_fmt == AV_SAMPLE_FMT_NONE || audioDec->ch_layout.nb_channels <= 0) {
            return false;
        }
    }

    AVFormatContext* outFmt = nullptr;
    int rc = avformat_alloc_output_context2(&outFmt, nullptr, "mp4", QFile::encodeName(request.output).constData());
    if (rc < 0 || !outFmt) return false;
    double reported = -1.0;
    auto report = [&](double fraction) {
        if (!progress || !std::isfinite(fraction)) return;
        const double clamped = std::clamp(fraction, 0.0, 1.0);
        if (clamped <= reported) return;
        reported = clamped;
        progress(clamped);
    };
    IoProgress ioProgress{cancelled, outFmt, false, 0, 0, report};
    outFmt->interrupt_callback = {&IoProgress::callback, &ioProgress};
    std::unique_ptr<AVFormatContext, void (*)(AVFormatContext*)> outGuard(outFmt, [](AVFormatContext* f) {
        if (f && !(f->oformat->flags & AVFMT_NOFILE) && f->pb) avio_closep(&f->pb);
        avformat_free_context(f);
    });
    bool outputOpened = false;
    auto cleanupOutput = [&] {
        outGuard.reset();
        if (outputOpened) QFile::remove(request.output);
    };
    auto cancelOr = [&](const Error& e) -> Error {
        return cancelled.load() ? Error{"cancelled", putgd::strings::record::failure::export_cancelled(), {}} : e;
    };

    AVStream* outVideo = avformat_new_stream(outFmt, nullptr);
    if (!outVideo || avcodec_parameters_copy(outVideo->codecpar, vuiBsf->par_out) < 0) return false;
    outVideo->codecpar->codec_tag = 0;
    outVideo->codecpar->color_range = AVCOL_RANGE_MPEG;
    outVideo->codecpar->color_space = AVCOL_SPC_SMPTE170M;
    outVideo->codecpar->color_primaries = AVCOL_PRI_BT709;
    outVideo->codecpar->color_trc = AVCOL_TRC_BT709;
    outVideo->time_base = inVideo->time_base;
    outVideo->avg_frame_rate = inVideo->avg_frame_rate;
    outVideo->r_frame_rate = inVideo->r_frame_rate;
    outVideo->sample_aspect_ratio = inVideo->sample_aspect_ratio;

    Encoder audioEnc;
    AudioGraph audioGraph;
    AudioFifoPtr audioFifo;
    FramePtr audioFrame, filteredAudio;
    PacketPtr audioOutPkt;
    AVStream* outAudio = nullptr;
    int audioFrameSize = 1024;
    if (inAudio) {
        if (transcodeAudio) {
            if (openAudioEncoder(outFmt, request.config, audioEnc)) return false;
            outAudio = audioEnc.stream;
            const QString audioDesc = QStringLiteral("[in]asetpts=PTS-(%1),aresample=async=1:min_hard_comp=0.001:first_pts=0,aformat=sample_fmts=%2:sample_rates=48000:channel_layouts=stereo[out]")
                .arg(aOrigin)
                .arg(av_get_sample_fmt_name(audioEnc.context->sample_fmt));
            if (audioGraph.build(audioDesc, audioDec.get(), inAudio->time_base, 0)) return false;
            audioFifo.reset(av_audio_fifo_alloc(audioEnc.context->sample_fmt, audioEnc.context->ch_layout.nb_channels, 4096));
            audioFrame.reset(av_frame_alloc());
            filteredAudio.reset(av_frame_alloc());
            audioOutPkt.reset(av_packet_alloc());
            if (!audioFifo || !audioFrame || !filteredAudio || !audioOutPkt) return false;
            audioFrameSize = (audioEnc.context->codec->capabilities & AV_CODEC_CAP_VARIABLE_FRAME_SIZE) || audioEnc.context->frame_size <= 0
                ? 1024 : audioEnc.context->frame_size;
        } else {
            outAudio = avformat_new_stream(outFmt, nullptr);
            if (!outAudio || avcodec_parameters_copy(outAudio->codecpar, inAudio->codecpar) < 0) return false;
            outAudio->codecpar->codec_tag = 0;
            outAudio->time_base = inAudio->time_base;
        }
    }

    AVDictionary* muxOptions = nullptr;
    av_dict_set(&muxOptions, "movflags", "+faststart", 0);
    if (!(outFmt->oformat->flags & AVFMT_NOFILE)
        && (rc = avio_open2(&outFmt->pb, QFile::encodeName(request.output).constData(), AVIO_FLAG_WRITE, &outFmt->interrupt_callback, nullptr)) < 0) {
        av_dict_free(&muxOptions);
        cleanupOutput();
        error = cancelOr(fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_write_the_output_file(), rc));
        return true;
    }
    outputOpened = true;
    rc = avformat_write_header(outFmt, &muxOptions);
    av_dict_free(&muxOptions);
    if (rc < 0) {
        cleanupOutput();
        if (cancelled.load()) { error = {"cancelled", putgd::strings::record::failure::export_cancelled(), {}}; return true; }
        return false;
    }

    const qint64 estDurationUs = std::max<qint64>(1, request.durationUs > 0
        ? request.durationUs
        : (scanMaxVideoEndUs > 0 ? scanMaxVideoEndUs
           : (inFmt->duration > 0 ? av_rescale_q(inFmt->duration, AV_TIME_BASE_Q, microseconds) : 1)));
    const qint64 targetAudioUs = request.durationUs > 0 ? request.durationUs : scanMaxVideoEndUs;
    const qint64 targetAudioSamples = targetAudioUs > 0 ? av_rescale(targetAudioUs, 48000, 1'000'000) : 0;
    const qint64 totalAudioSamples = std::max<qint64>(1, targetAudioSamples > 0 ? targetAudioSamples : av_rescale(estDurationUs, 48000, 1'000'000));
    const qint64 untilAudioPts = (transcodeAudio && targetAudioUs > 0)
        ? aOrigin + av_rescale_q(targetAudioUs + 2'000'000, microseconds, inAudio->time_base)
        : std::numeric_limits<qint64>::max();
    std::vector<float> audioZeros;
    if (transcodeAudio)
        audioZeros.assign(size_t(4096) * size_t(std::max(1, audioEnc.context->ch_layout.nb_channels)), 0.0f);

    int seenVideoFrames = 0, videoFrames = 0, audioPackets = 0;
    qint64 lastInVideoDts = 0, lastOutVideoDts = 0, lastEmittedVideoDts = 0;
    bool haveInVideoDts = false, haveEmittedVideoDts = false, hasPendingVideo = false;
    qint64 pendingVideoPtsUs = 0, pendingVideoDurUs = 0;
    qint64 lastOutAudioDts = 0, lastAudioPtsUs = 0, lastAudioDurUs = 0;
    bool haveAudio = false;
    qint64 maxVideoEndUs = 0;
    qint64 queuedAudioSamples = 0, encodedAudioSamples = 0;
    bool audioInputDone = false, audioGraphFlushed = false;

    auto encodeQueuedAudio = [&](bool all) -> Error {
        while (av_audio_fifo_size(audioFifo.get()) >= audioFrameSize
               || (all && av_audio_fifo_size(audioFifo.get()) > 0)) {
            if (cancelled.load()) return {"cancelled", putgd::strings::record::failure::export_cancelled(), {}};
            FramePtr out(av_frame_alloc());
            if (!out) return {"recording_export_failed", putgd::strings::record::failure::audio_allocation(), {}};
            out->format = audioEnc.context->sample_fmt;
            out->sample_rate = audioEnc.context->sample_rate;
            out->nb_samples = std::min(audioFrameSize, av_audio_fifo_size(audioFifo.get()));
            if (av_channel_layout_copy(&out->ch_layout, &audioEnc.context->ch_layout) < 0
                || av_frame_get_buffer(out.get(), 0) < 0) {
                return {"recording_export_failed", putgd::strings::record::failure::audio_allocation(), {}};
            }
            if (av_audio_fifo_read(audioFifo.get(), reinterpret_cast<void**>(out->extended_data), out->nb_samples) < out->nb_samples) {
                return {"recording_export_failed", putgd::strings::record::clip_exporter::cannot_read_the_audio_queue(), {}};
            }
            out->pts = encodedAudioSamples;
            encodedAudioSamples += out->nb_samples;
            ++audioPackets;
            report(0.98 * std::clamp(double(encodedAudioSamples) / double(totalAudioSamples), 0.0, 1.0));
            if (auto e = encodeFrame(outFmt, audioEnc, out.get(), audioOutPkt.get())) return cancelOr(e);
        }
        return {};
    };
    auto queueAudioSilence = [&](qint64 count) -> Error {
        void* parts[AV_NUM_DATA_POINTERS];
        for (auto& part : parts) part = audioZeros.data();
        while (count > 0) {
            const int n = int(std::min<qint64>(count, 4096));
            if (av_audio_fifo_write(audioFifo.get(), parts, n) < n) {
                return {"recording_export_failed", putgd::strings::record::clip_exporter::cannot_queue_the_clip_audio(), {}};
            }
            queuedAudioSamples += n;
            count -= n;
        }
        return {};
    };
    auto drainAudioGraph = [&]() -> Error {
        for (;;) {
            const int r = av_buffersink_get_frame(audioGraph.sink, filteredAudio.get());
            if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return {};
            if (r < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::audio_filtering_failed(), r);
            Error e;
            if (filteredAudio->nb_samples > 0) {
                const qint64 remaining = targetAudioSamples > 0
                    ? std::max<qint64>(0, targetAudioSamples - queuedAudioSamples)
                    : qint64(filteredAudio->nb_samples);
                const int take = int(std::min<qint64>(filteredAudio->nb_samples, remaining));
                if (take > 0) {
                    if (av_audio_fifo_write(audioFifo.get(), reinterpret_cast<void**>(filteredAudio->extended_data), take) < take) {
                        e = {"recording_export_failed", putgd::strings::record::clip_exporter::cannot_queue_the_clip_audio(), {}};
                    } else {
                        queuedAudioSamples += take;
                    }
                }
            }
            av_frame_unref(filteredAudio.get());
            if (!e) e = encodeQueuedAudio(false);
            if (e) return e;
        }
    };
    auto drainAudioDecoder = [&]() -> Error {
        for (;;) {
            int r = avcodec_receive_frame(audioDec.get(), audioFrame.get());
            if (r == AVERROR(EAGAIN)) return {};
            if (r == AVERROR_EOF) {
                if (!audioGraphFlushed) {
                    audioGraphFlushed = true;
                    if ((r = flushSource(audioGraph.source)) < 0)
                        return fail("recording_export_failed", putgd::strings::record::clip_exporter::audio_filtering_failed(), r);
                }
                return drainAudioGraph();
            }
            if (r < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::audio_decoding_failed(), r);
            audioFrame->pts = audioFrame->best_effort_timestamp;
            r = av_buffersrc_add_frame_flags(audioGraph.source, audioFrame.get(), AV_BUFFERSRC_FLAG_KEEP_REF);
            av_frame_unref(audioFrame.get());
            if (r == AVERROR_EOF) {
                audioInputDone = true;
                audioGraphFlushed = true;
                return drainAudioGraph();
            }
            if (r < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::audio_filtering_failed(), r);
            if (auto e = drainAudioGraph()) return e;
        }
    };

    auto flushPendingVideo = [&](bool stretchFinal) -> int {
        if (!hasPendingVideo) return 0;
        if (stretchFinal && request.durationUs > pendingVideoPtsUs + pendingVideoDurUs) {
            const qint64 stretched = av_rescale_q(request.durationUs - pendingVideoPtsUs, microseconds, outVideo->time_base);
            if (stretched > pendingVideo->duration)
                pendingVideo->duration = stretched;
        }
        if (stretchFinal)
            maxVideoEndUs = std::max(maxVideoEndUs, pendingVideoPtsUs + av_rescale_q(pendingVideo->duration, outVideo->time_base, microseconds));
        const int writeRc = av_interleaved_write_frame(outFmt, pendingVideo.get());
        av_packet_unref(pendingVideo.get());
        hasPendingVideo = false;
        return writeRc;
    };

    // Drains stamped video packets from h264_metadata.
    // Returns 1 on success, 0 to fall back cleanly to re-encode, -1 on hard I/O/cancel error.
    auto drainVideoBsf = [&]() -> int {
        for (;;) {
            const int bsfRc = av_bsf_receive_packet(vuiBsf.get(), filteredVideo.get());
            if (bsfRc == AVERROR(EAGAIN) || bsfRc == AVERROR_EOF) return 1;
            if (bsfRc < 0) {
                av_packet_unref(filteredVideo.get());
                cleanupOutput();
                return 0;
            }
            filteredVideo->pos = -1;
            filteredVideo->stream_index = outVideo->index;
            if (filteredVideo->pts == AV_NOPTS_VALUE || filteredVideo->dts == AV_NOPTS_VALUE
                || filteredVideo->pts < filteredVideo->dts
                || (haveEmittedVideoDts && filteredVideo->dts <= lastEmittedVideoDts)) {
                av_packet_unref(filteredVideo.get());
                cleanupOutput();
                return 0;
            }
            const qint64 outPtsUs = av_rescale_q(filteredVideo->pts, outVideo->time_base, microseconds);
            const qint64 outDurUs = filteredVideo->duration > 0
                ? av_rescale_q(filteredVideo->duration, outVideo->time_base, microseconds)
                : (1'000'000 / fps);
            lastEmittedVideoDts = filteredVideo->dts;
            haveEmittedVideoDts = true;
            maxVideoEndUs = std::max(maxVideoEndUs, outPtsUs + outDurUs);
            ++videoFrames;
            report(0.98 * std::clamp(double(outPtsUs) / double(estDurationUs), 0.0, 1.0));
            // Hold back the latest video packet so at EOF we can stretch its
            // duration to cover any trailing still-screen keepalive gap up to
            // request.durationUs (on Wayland a still screen only resends once/s).
            const int writeRc = flushPendingVideo(false);
            if (writeRc < 0) {
                av_packet_unref(filteredVideo.get());
                cleanupOutput();
                error = cancelOr(fail("recording_export_failed", putgd::strings::record::clip_exporter::writing_the_output_failed(), writeRc));
                return -1;
            }
            av_packet_move_ref(pendingVideo.get(), filteredVideo.get());
            hasPendingVideo = true;
            pendingVideoPtsUs = outPtsUs;
            pendingVideoDurUs = outDurUs;
        }
    };

    while (true) {
        if (cancelled.load()) {
            cleanupOutput();
            error = {"cancelled", putgd::strings::record::failure::export_cancelled(), {}};
            return true;
        }
        rc = av_read_frame(inFmt, pkt.get());
        if (rc == AVERROR_EOF) break;
        if (rc < 0) { cleanupOutput(); return false; }

        if (pkt->stream_index == videoIdx) {
            if (pkt->pts == AV_NOPTS_VALUE) { av_packet_unref(pkt.get()); cleanupOutput(); return false; }
            const qint64 vPts = pkt->pts - vOrigin;
            const qint64 vDts = (pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pkt->pts) - vOrigin;
            if (seenVideoFrames == 0) {
                if (!(pkt->flags & AV_PKT_FLAG_KEY) || std::abs(av_rescale_q(vPts, inVideo->time_base, microseconds)) > 1000) {
                    av_packet_unref(pkt.get()); cleanupOutput(); return false;
                }
            }
            if (vPts < 0 || vDts < 0 || vPts != vDts || (haveInVideoDts && vDts <= lastInVideoDts)) {
                av_packet_unref(pkt.get()); cleanupOutput(); return false;
            }
            const qint64 ptsUs = av_rescale_q(vPts, inVideo->time_base, microseconds);
            if ((request.edit.trimEnd.has_value() && ptsUs >= *request.edit.trimEnd)
                || (request.durationUs > 0 && ptsUs >= request.durationUs + 50'000)) {
                av_packet_unref(pkt.get()); cleanupOutput(); return false;
            }
            const qint64 outPts = av_rescale_q_rnd(vPts, inVideo->time_base, outVideo->time_base, AVRounding(AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX));
            const qint64 outDts = av_rescale_q_rnd(vDts, inVideo->time_base, outVideo->time_base, AVRounding(AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX));
            if (outPts < outDts || (haveInVideoDts && outDts <= lastOutVideoDts)) {
                av_packet_unref(pkt.get()); cleanupOutput(); return false;
            }
            pkt->pts = outPts;
            pkt->dts = outDts;
            pkt->duration = pkt->duration > 0
                ? av_rescale_q(pkt->duration, inVideo->time_base, outVideo->time_base)
                : av_rescale_q(1, {1, fps}, outVideo->time_base);
            pkt->pos = -1;
            pkt->stream_index = outVideo->index;
            lastInVideoDts = vDts;
            lastOutVideoDts = outDts;
            haveInVideoDts = true;
            ++seenVideoFrames;
            if (av_bsf_send_packet(vuiBsf.get(), pkt.get()) < 0) {
                av_packet_unref(pkt.get());
                cleanupOutput();
                return false;
            }
            const int drainState = drainVideoBsf();
            if (drainState == 0) return false;
            if (drainState < 0) return true;
            continue;
        } else if (transcodeAudio && pkt->stream_index == audioIdx) {
            if (audioInputDone || (targetAudioSamples > 0 && queuedAudioSamples >= targetAudioSamples)) {
                av_packet_unref(pkt.get());
                continue;
            }
            const bool past = pkt->pts != AV_NOPTS_VALUE && pkt->pts > untilAudioPts;
            int aRc = avcodec_send_packet(audioDec.get(), pkt.get());
            if (aRc == AVERROR(EAGAIN)) {
                if (auto e = drainAudioDecoder()) {
                    av_packet_unref(pkt.get());
                    cleanupOutput();
                    error = cancelOr(e);
                    return true;
                }
                aRc = avcodec_send_packet(audioDec.get(), pkt.get());
            }
            av_packet_unref(pkt.get());
            if (aRc < 0 && aRc != AVERROR(EAGAIN)) {
                cleanupOutput();
                error = cancelOr(fail("recording_export_failed", putgd::strings::record::clip_exporter::audio_decoding_failed(), aRc));
                return true;
            }
            if (auto e = drainAudioDecoder()) {
                cleanupOutput();
                error = cancelOr(e);
                return true;
            }
            if (past) {
                avcodec_send_packet(audioDec.get(), nullptr);
                audioInputDone = true;
                if (auto e = drainAudioDecoder()) {
                    cleanupOutput();
                    error = cancelOr(e);
                    return true;
                }
            }
            continue;
        } else if (outAudio && !transcodeAudio && pkt->stream_index == audioIdx) {
            if (pkt->pts == AV_NOPTS_VALUE) { av_packet_unref(pkt.get()); cleanupOutput(); return false; }
            const qint64 aPts = pkt->pts - aOrigin;
            const qint64 aDts = (pkt->dts != AV_NOPTS_VALUE ? pkt->dts : pkt->pts) - aOrigin;
            const qint64 ptsUs = av_rescale_q(aPts, inAudio->time_base, microseconds);
            // Trim trailing copied audio at request.durationUs so audio does not
            // outlast result.durationUs = maxVideoEndUs.
            if (request.durationUs > 0 && ptsUs >= request.durationUs) {
                av_packet_unref(pkt.get());
                continue;
            }
            if (ptsUs < -30'000 || aPts < aDts) { av_packet_unref(pkt.get()); cleanupOutput(); return false; }
            const qint64 durUs = pkt->duration > 0
                ? av_rescale_q(pkt->duration, inAudio->time_base, microseconds)
                : (inAudio->codecpar->frame_size > 0 && inAudio->codecpar->sample_rate > 0
                    ? av_rescale(inAudio->codecpar->frame_size, 1'000'000, inAudio->codecpar->sample_rate) : 21333);
            // Any pause gap (>3 ms, just above Matroska's 1 ms rounding) falls back to aresample (#130).
            if (haveAudio && std::abs(ptsUs - (lastAudioPtsUs + lastAudioDurUs)) > maxAudioGapUs) {
                av_packet_unref(pkt.get()); cleanupOutput(); return false;
            }
            const qint64 outPts = av_rescale_q_rnd(aPts, inAudio->time_base, outAudio->time_base, AVRounding(AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX));
            const qint64 outDts = av_rescale_q_rnd(aDts, inAudio->time_base, outAudio->time_base, AVRounding(AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX));
            // #86: when live PipeWire audio starts after t=0 (up to 150 ms),
            // prepend ceil(outPts / frameTicks) silent AAC-LC frames so audio
            // starts at t=0 via standard AAC priming (zero empty-dwell elst)
            // while every real packet keeps its exact clip-timeline timestamp.
            if (!haveAudio && outPts > 0) {
                if (silentAacFrame.isEmpty() || silentAacSamples <= 0) {
                    av_packet_unref(pkt.get()); cleanupOutput(); return false;
                }
                const qint64 frameTicks = av_rescale_q(silentAacSamples, {1, inAudio->codecpar->sample_rate}, outAudio->time_base);
                const qint64 padCount = frameTicks > 0 ? (outPts + frameTicks - 1) / frameTicks : 0;
                if (frameTicks <= 0 || padCount < 1 || padCount > 10) {
                    av_packet_unref(pkt.get()); cleanupOutput(); return false;
                }
                PacketPtr padPkt(av_packet_alloc());
                if (!padPkt) { av_packet_unref(pkt.get()); cleanupOutput(); return false; }
                for (qint64 i = 0; i < padCount; ++i) {
                    if (cancelled.load()) {
                        av_packet_unref(pkt.get()); cleanupOutput();
                        error = {"cancelled", putgd::strings::record::failure::export_cancelled(), {}};
                        return true;
                    }
                    if (av_new_packet(padPkt.get(), silentAacFrame.size()) < 0) {
                        av_packet_unref(pkt.get()); cleanupOutput(); return false;
                    }
                    std::memcpy(padPkt->data, silentAacFrame.constData(), size_t(silentAacFrame.size()));
                    const qint64 padPts = outPts - (padCount - i) * frameTicks;
                    padPkt->pts = padPts;
                    padPkt->dts = padPts;
                    padPkt->duration = frameTicks;
                    padPkt->pos = -1;
                    padPkt->stream_index = outAudio->index;
                    padPkt->flags = AV_PKT_FLAG_KEY;
                    rc = av_interleaved_write_frame(outFmt, padPkt.get());
                    av_packet_unref(padPkt.get());
                    if (rc < 0) {
                        av_packet_unref(pkt.get()); cleanupOutput();
                        error = cancelOr(fail("recording_export_failed", putgd::strings::record::clip_exporter::writing_the_output_failed(), rc));
                        return true;
                    }
                    lastOutAudioDts = padPts;
                    ++audioPackets;
                }
            }
            if (outPts < outDts || ((haveAudio || audioPackets > 0) && outDts <= lastOutAudioDts)) {
                av_packet_unref(pkt.get()); cleanupOutput(); return false;
            }
            pkt->pts = outPts;
            pkt->dts = outDts;
            if (pkt->duration > 0) pkt->duration = av_rescale_q(pkt->duration, inAudio->time_base, outAudio->time_base);
            pkt->pos = -1;
            pkt->stream_index = outAudio->index;
            lastOutAudioDts = outDts;
            lastAudioPtsUs = ptsUs;
            lastAudioDurUs = durUs;
            haveAudio = true;
            ++audioPackets;
        } else {
            av_packet_unref(pkt.get());
            continue;
        }

        rc = av_interleaved_write_frame(outFmt, pkt.get());
        av_packet_unref(pkt.get());
        if (rc < 0) {
            cleanupOutput();
            error = cancelOr(fail("recording_export_failed", putgd::strings::record::clip_exporter::writing_the_output_failed(), rc));
            return true;
        }
    }

    if (cancelled.load()) {
        cleanupOutput();
        error = {"cancelled", putgd::strings::record::failure::export_cancelled(), {}};
        return true;
    }

    if (av_bsf_send_packet(vuiBsf.get(), nullptr) < 0) {
        cleanupOutput();
        return false;
    }
    const int eofDrain = drainVideoBsf();
    if (eofDrain == 0) return false;
    if (eofDrain < 0) return true;

    if (videoFrames < 1 || videoFrames != seenVideoFrames || !hasPendingVideo) { cleanupOutput(); return false; }

    rc = flushPendingVideo(true);
    if (rc < 0) {
        cleanupOutput();
        error = cancelOr(fail("recording_export_failed", putgd::strings::record::clip_exporter::writing_the_output_failed(), rc));
        return true;
    }

    if (transcodeAudio) {
        if (targetAudioSamples == 0 || queuedAudioSamples < targetAudioSamples) {
            if (!audioInputDone) {
                avcodec_send_packet(audioDec.get(), nullptr);
                audioInputDone = true;
                if (auto e = drainAudioDecoder()) {
                    cleanupOutput();
                    error = cancelOr(e);
                    return true;
                }
            }
            if (!audioGraphFlushed) {
                audioGraphFlushed = true;
                const int flushRc = flushSource(audioGraph.source);
                if (flushRc < 0) {
                    cleanupOutput();
                    error = cancelOr(fail("recording_export_failed", putgd::strings::record::clip_exporter::audio_filtering_failed(), flushRc));
                    return true;
                }
                if (auto e = drainAudioGraph()) {
                    cleanupOutput();
                    error = cancelOr(e);
                    return true;
                }
            }
        }
        while (targetAudioSamples > 0 && queuedAudioSamples < targetAudioSamples) {
            if (cancelled.load()) {
                cleanupOutput();
                error = {"cancelled", putgd::strings::record::failure::export_cancelled(), {}};
                return true;
            }
            const qint64 chunk = std::min<qint64>(audioFrameSize, targetAudioSamples - queuedAudioSamples);
            if (auto e = queueAudioSilence(chunk)) {
                cleanupOutput();
                error = cancelOr(e);
                return true;
            }
            if (auto e = encodeQueuedAudio(false)) {
                cleanupOutput();
                error = cancelOr(e);
                return true;
            }
        }
        if (auto e = encodeQueuedAudio(true)) {
            cleanupOutput();
            error = cancelOr(e);
            return true;
        }
        if (auto e = encodeFrame(outFmt, audioEnc, nullptr, audioOutPkt.get())) {
            cleanupOutput();
            error = cancelOr(e);
            return true;
        }
    }

    if (outFmt->pb) {
        ioProgress.preTrailerBytes = std::max<qint64>(1, outFmt->pb->bytes_written);
        ioProgress.lastWritten = outFmt->pb->bytes_written;
        ioProgress.finalizing = true;
    }
    rc = av_write_trailer(outFmt);
    ioProgress.finalizing = false;
    if (rc < 0) {
        cleanupOutput();
        error = cancelOr(fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_finish_the_output_file(), rc));
        return true;
    }
    outGuard.reset();
    result.bytes = QFileInfo(request.output).size();
    if (result.bytes < 1) {
        QFile::remove(request.output);
        error = {"recording_export_failed", putgd::strings::record::clip_exporter::the_produced_no_file(), {{"namesStep", true}}};
        return true;
    }
    result.frames = videoFrames;
    result.durationUs = maxVideoEndUs;
    result.videoEncoder = QStringLiteral("copy");
    result.audioEncoder = transcodeAudio ? audioEnc.name
                        : ((outAudio && audioPackets > 0) ? QStringLiteral("copy") : QString());
    result.size = outputSize;
    debugLog(QStringLiteral("export remuxed %1 frames (audio=%2, %3 packets) -> %4 bytes")
                 .arg(videoFrames)
                 .arg(result.audioEncoder.isEmpty() ? QStringLiteral("none") : result.audioEncoder)
                 .arg(audioPackets)
                 .arg(result.bytes));
    report(1.0);
    return true;
}
}

Error exportClip(const ExportRequest& request, ExportResult& result, const std::atomic_bool& cancelled, const std::function<void(double)>& progress) {
    const bool wantAudio = request.config.audio.any() && !request.config.silent();
    const auto outputSize = recording::outputSize(request.canvas, request.config.maxEdge);
    // #1613: the output is the kept spans laid end to end, on the clip's frame grid.
    const recording::KeptSpans kept(request.edit, request.durationUs);
    if (kept.outputDuration() <= 0) return {"invalid_request", putgd::strings::record::clip_exporter::the_trimmed_clip_has_no(), {}};
    const bool animation = request.config.animation();
    const int fps = std::max(1, animation ? std::min(request.config.fps, 15) : request.config.fps);

    // Fast path: stream-copy completely unedited MP4 H.264 recordings directly.
    Error remuxError;
    if (tryRemuxMp4(request, outputSize, fps, wantAudio, cancelled, progress, result, remuxError)) return remuxError;

    Input input;
    if (auto e = input.open(request.input, wantAudio)) return e;
    debugLog(QStringLiteral("export %1 wantAudio=%2 audioIndex=%3 streams=%4").arg(request.config.format).arg(wantAudio).arg(input.audioIndex).arg(input.format->nb_streams));
    FrameGrid grid;
    if (auto e = snapToFrames(request.input, kept, request.edit.masks, cancelled, grid)) return e;
    if (grid.map.empty()) return {"recording_export_failed", putgd::strings::record::clip_exporter::the_trimmed_clip_produced_no(), {}};
    // GIF/WebP: the length limit was checked on the edit's kept time, so the
    // output keeps no more whole frames than fit in it (and at least one).
    grid.layOut(fps, kept, animation);
    const auto outputUs = grid.outputUs();
    const AVPixelFormat encodeFormat = request.config.format == "gif" ? AV_PIX_FMT_PAL8 : AV_PIX_FMT_YUV420P;

    AVFormatContext* output = nullptr;
    const char* muxer = request.config.format == "webp" ? "webp" : request.config.format == "gif" ? "gif" : request.config.format == "webm" ? "webm" : "mp4";
    int rc = avformat_alloc_output_context2(&output, nullptr, muxer, QFile::encodeName(request.output).constData());
    if (rc < 0 || !output) return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_create_the_output_container(), rc);
    double reported = -1.0;
    auto report = [&](double fraction) {
        if (!progress || !std::isfinite(fraction)) return;
        const double clamped = std::clamp(fraction, 0.0, 1.0);
        if (clamped <= reported) return;
        reported = clamped;
        progress(clamped);
    };
    // Declared before outputGuard so it outlives avio_closep.
    IoProgress ioProgress{cancelled, output, false, 0, 0, report};
    output->interrupt_callback = {&IoProgress::callback, &ioProgress};
    bool outputOpened = false, outputCommitted = false;
    std::unique_ptr<AVFormatContext, void (*)(AVFormatContext*)> outputGuard(output, [](AVFormatContext* f) { if (f && !(f->oformat->flags & AVFMT_NOFILE) && f->pb) avio_closep(&f->pb); avformat_free_context(f); });
    const auto removeUncommitted = [&] {
        outputGuard.reset();
        if (outputOpened && !outputCommitted) QFile::remove(request.output);
    };
    struct OutputCleanup {
        std::function<void()> fn;
        ~OutputCleanup() { fn(); }
    } outputCleanup{removeUncommitted};
    auto cancelOr = [&](const Error& e) -> Error { return cancelled.load() ? Error{"cancelled", putgd::strings::record::failure::export_cancelled(), {}} : e; };
    Encoder video, audio;
    if (auto e = openVideoEncoder(output, request.config, outputSize, fps, encodeFormat, {1, fps}, video)) return e;
    // VA-API uploads NV12; the software encoders take planar 4:2:0.
    const QString tail = request.config.format == "gif" ? QString() : video.hardware() ? QStringLiteral(",format=nv12") : QStringLiteral(",format=yuv420p");
    if (wantAudio && input.audioIndex >= 0) { if (auto e = openAudioEncoder(output, request.config, audio)) return e; }
    AVDictionary* muxOptions = nullptr;
    if (request.config.format == "mp4") av_dict_set(&muxOptions, "movflags", "+faststart", 0);
    if (animation) av_dict_set(&muxOptions, "loop", "0", 0);
    // #1635: the GIF muxer gives its last frame the delay before it unless told;
    // the delay that ends the file on the last tick's rounded time.
    if (request.config.format == "gif") av_dict_set_int(&muxOptions, "final_delay", av_rescale(grid.totalTicks, 100, fps) - av_rescale(grid.totalTicks - 1, 100, fps), 0);
    if (!(output->oformat->flags & AVFMT_NOFILE) && (rc = avio_open2(&output->pb, QFile::encodeName(request.output).constData(), AVIO_FLAG_WRITE, &output->interrupt_callback, nullptr)) < 0) { av_dict_free(&muxOptions); return cancelOr(fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_write_the_output_file(), rc)); }
    outputOpened = true;
    rc = avformat_write_header(output, &muxOptions);
    av_dict_free(&muxOptions);
    if (rc < 0) return cancelOr(fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_write_the_output_header(), rc));

    PacketPtr packet(av_packet_alloc());
    // The container's clock: GIF counts centiseconds, the others milliseconds or finer.
    const qint64 presentUnitUs = request.config.format == "gif" ? 10000 : 1000;
    const bool drawing = std::any_of(request.edit.masks.cbegin(), request.edit.masks.cend(),
                                     [](const RecordingMask& m) { return m.annotation(); });
    const auto labels = drawing && request.labels.isEmpty() ? freezeLabels(request.edit.masks) : request.labels;
    const bool tagged = tagsColor(request.config);
    const bool isGif = request.config.format == "gif";
    const char* scalers = tagged ? taggedScalers : nullptr;
    // An untagged HD clip used to reach the file with its YUV values unchanged,
    // and browsers read them as BT.709. Read it the same way, so it looks as it did.
    const auto untagged = tagged && input.video->height >= 720 ? AVCOL_SPC_BT709 : AVCOL_SPC_UNSPECIFIED;
    bool hasCovers = false;
    const auto scrubbed = baseVideoGraph(request, grid, presentUnitUs, hasCovers);
    const bool resize = outputSize != request.canvas;
    // With drawings the first graph delivers one sanitized, writable RGB
    // picture per output tick. The second graph only scales and converts it.
    // Both GIF passes take this path, including repeats across capture gaps.
    QString base = drawing ? QStringLiteral("[in]null") : scrubbed;
    if (drawing || hasCovers) {
        if (resize) base += QStringLiteral(",scale=w=%1:h=%2:flags=lanczos").arg(outputSize.width()).arg(outputSize.height());
    } else if (isGif) {
        if (resize) {
            QStringList args{QStringLiteral("w=%1").arg(outputSize.width()),
                             QStringLiteral("h=%1").arg(outputSize.height()),
                             QStringLiteral("flags=lanczos")};
            appendInputColorArgs(args, *input.video, untagged);
            base += QStringLiteral(",scale=") + args.join(QLatin1Char(':'));
        }
    } else {
        // Without active privacy covers, stay in native YUV instead of round-tripping
        // through rgb24. Keep #4291's limited-range BT.601 output contract (for MP4,
        // WebM and WebP): skip scale altogether only when the input is already
        // limited-range BT.601 in the encoder's pixel format at the output size;
        // otherwise run one explicit scale carrying the input matrix/range and
        // out_color_matrix=bt601:out_range=tv so FFmpeg 6.1 and 8.0 agree on
        // direct YUV->YUV matrix conversions and VA-API yuv420p->nv12 repacks.
        const AVPixelFormat targetPixFmt = video.hardware() ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P;
        const bool pixFmtChange = input.video->pix_fmt != targetPixFmt;
        const bool inIsRgb = isRgbFormat(input.video->pix_fmt);
        const bool inTaggedBt601 = input.video->colorspace == AVCOL_SPC_SMPTE170M
                                || input.video->colorspace == AVCOL_SPC_BT470BG;
        const bool inLimited = input.video->color_range == AVCOL_RANGE_MPEG && !isFullRangeInput(*input.video);
        const bool needColorConvert = inIsRgb || !inTaggedBt601 || !inLimited;
        if (needColorConvert || resize || pixFmtChange) {
            QStringList args;
            if (resize) {
                args << QStringLiteral("w=%1").arg(outputSize.width())
                     << QStringLiteral("h=%1").arg(outputSize.height())
                     << QStringLiteral("flags=lanczos");
            }
            appendInputColorArgs(args, *input.video, untagged);
            args << QStringLiteral("out_color_matrix=bt601") << QStringLiteral("out_range=tv");
            base += QStringLiteral(",scale=") + args.join(QLatin1Char(':'));
        }
    }
    AVCodecContext rgb{};
    rgb.width = input.video->width;
    rgb.height = input.video->height;
    rgb.pix_fmt = AV_PIX_FMT_BGRA;
    const auto* source = drawing ? &rgb : input.video;
    auto runPass = [&](Graph& graph, const std::function<Error(AVFrame*)>& consume) -> Error {
        if (!drawing) return driveVideo(request.input, graph, grid, untagged, cancelled, consume);
        Graph privacy;
        if (auto e = privacy.build(scrubbed + ",format=bgra[out]", input.video, {1, fps}, false)) return e;
        const auto clock = av_buffersink_get_time_base(privacy.sink);
        FramePtr converted(av_frame_alloc());
        auto failure = [](int code) { return fail("recording_export_failed", putgd::strings::record::clip_exporter::filtering_failed(), code); };
        if (!converted) return failure(AVERROR(ENOMEM));
        auto drain = [&]() -> Error {
            for (;;) {
                const int status = av_buffersink_get_frame(graph.sink, converted.get());
                if (status == AVERROR(EAGAIN) || status == AVERROR_EOF) return {};
                if (status < 0) return failure(status);
                if (auto e = consume(converted.get())) return e;
                av_frame_unref(converted.get());
            }
        };
        auto paint = [&](AVFrame* frame) -> Error {
            int status = av_frame_make_writable(frame);
            if (status < 0) return failure(status);
            frame->pts = av_rescale_q(frame->pts, clock, {1, fps});
            // Only drawings use the exact kept clock. Privacy covers retain
            // their conservative source-picture and presentation intervals.
            const auto at = grid.drawingTime(frame->pts, std::max(1, request.config.fps));
            {
                QImage image(frame->data[0], frame->width, frame->height, frame->linesize[0], QImage::Format_RGB32);
                if (image.isNull()) return failure(AVERROR(EINVAL));
                paintAnnotations(image, request.edit.masks, request.canvas, at, labels);
            }
            status = av_buffersrc_add_frame_flags(graph.source, frame, AV_BUFFERSRC_FLAG_KEEP_REF);
            return status < 0 ? failure(status) : drain();
        };
        if (auto e = driveVideo(request.input, privacy, grid, untagged, cancelled, paint)) return e;
        const int status = flushSource(graph.source);
        return status < 0 && status != AVERROR_EOF ? failure(status) : drain();
    };
    FramePtr paletteFrame;
    if (isGif) {
        // Pass one builds the palette from the same trimmed/scaled frames pass two
        // encodes (without covers or drawings, each pass converts YUV->RGB on its
        // own, so ±1 rounding is possible).
        Graph paletteGraph;
        if (auto e = paletteGraph.build(base + ",format=rgb24[out]", source, {1, fps}, false)) return e;
        PaletteStats stats;
        const auto statsTimeBase = av_buffersink_get_time_base(paletteGraph.sink);
        if (auto e = runPass(paletteGraph, [&](AVFrame* frame) {
            if (outputUs > 0) report(0.48 * std::clamp(double(av_rescale_q(frame->pts, statsTimeBase, microseconds)) / double(outputUs), 0.0, 1.0));
            return stats.add(frame, statsTimeBase);
        })) return cancelOr(e);
        if (auto e = stats.finish(paletteFrame)) return cancelOr(e);
    }
    Graph graph;
    const auto description = isGif ? base + "[pv];[pv][pal]paletteuse=dither=bayer:bayer_scale=3:diff_mode=rectangle[out]" : base + tail + "[out]";
    if (auto e = graph.build(description, source, {1, fps}, isGif, paletteFrame.get(), scalers)) return e;
    if (graph.palette) {
        rc = av_buffersrc_add_frame_flags(graph.palette, paletteFrame.get(), AV_BUFFERSRC_FLAG_KEEP_REF);
        if (rc >= 0) rc = flushSource(graph.palette);
        if (rc < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_load_the_gif_palette(), rc);
    }
    int frames = 0;
    qint64 lastPts = 0;
    const auto sinkTimeBase = av_buffersink_get_time_base(graph.sink);
    const double videoBase = isGif ? 0.48 : 0.0;
    const double videoSpan = isGif ? 0.50 : audio.context ? 0.90 : 0.98;
    auto consume = [&](AVFrame* frame) -> Error {
        frame->pts = av_rescale_q(frame->pts, sinkTimeBase, video.context->time_base);
        frame->pict_type = AV_PICTURE_TYPE_NONE;
        lastPts = frame->pts;
        ++frames;
        if (outputUs > 0) report(videoBase + videoSpan * std::clamp(double(av_rescale_q(frame->pts, video.context->time_base, microseconds)) / double(outputUs), 0.0, 1.0));
        return encodeFrame(output, video, frame, packet.get());
    };
    if (auto e = runPass(graph, consume)) return cancelOr(e);
    if (auto e = encodeFrame(output, video, nullptr, packet.get())) return cancelOr(e);
    if (frames < 1) return {"recording_export_failed", putgd::strings::record::clip_exporter::the_trimmed_clip_produced_no(), {}};

    if (audio.context) {
        // A fresh demuxer for the audio pass: the video pass consumed the file.
        Input audioInput;
        if (auto e = audioInput.open(request.input, true)) return e;
        if (audioInput.audioIndex < 0) return {"recording_export_failed", putgd::strings::record::clip_exporter::the_recordings_audio_track_couldnt(), {}};
        Input& input = audioInput;
        const auto audioTimeBase = input.format->streams[input.audioIndex]->time_base;
        // The clip timeline starts at the first video frame, as the video trim
        // does. Audio usually starts later (the capture opens the sink monitor
        // after the stream), and that gap is part of the sync: the retained
        // audio is cut from the same instants and silence fills the time before
        // its first sample (#86; rebasing it to its own start played it early).
        // #1613: the cut points are the video's, on its frame grid: KeptAudio lays
        // the same spans of the clip's audio on the output grid, hearing only
        // the edit's own kept time (#1635).
        const auto videoStream = input.format->streams[input.videoIndex];
        const auto originUs = av_rescale_q(streamOrigin(videoStream), videoStream->time_base, microseconds);
        // A last span's ticks can outlast it by half a frame; KeptAudio drops what it does not use.
        const auto endUs = originUs + grid.map.spans().last().end + 1000000 / fps;
        const auto end = av_rescale_q(endUs, microseconds, audioTimeBase);
        // The encoder numbers its frames by samples, so aresample turns the clip's
        // timestamps into samples first: a hole (audio dropped around a pause) becomes
        // silence and an overlap is cut, so later audio keeps its place (#130).
        // #1635: rebased on the clip's own origin, the first video frame, with
        // aresample padding silence up to the first audio sample: sample n of the
        // stream is clip time n / 48 kHz, and KeptAudio takes the trim and every
        // cut from that one origin, so no sample from before a kept start (a cut,
        // or the trimmed-off start, held or not) can slip in on a rounded offset.
        const auto description = QStringLiteral("[in]asetpts=PTS-%1,aresample=async=1:min_hard_comp=0.001:first_pts=0,aformat=sample_fmts=%2:sample_rates=48000:channel_layouts=stereo[out]").arg(av_rescale_q(originUs, microseconds, audioTimeBase)).arg(av_get_sample_fmt_name(audio.context->sample_fmt));
        AudioGraph audioGraph;
        if (auto e = audioGraph.build(description, input.audio, audioTimeBase, 0)) return e;
        avcodec_flush_buffers(input.audio);
        FramePtr frame(av_frame_alloc()), filtered(av_frame_alloc());
        qint64 samples = 0;
        const qint64 totalAudioSamples = std::max<qint64>(1, av_rescale(outputUs, 48000, 1000000));
        KeptAudio keptAudio(grid, kept, audio.context->sample_fmt, audio.context->ch_layout.nb_channels, std::clamp<qint64>(av_rescale_q(1, audioTimeBase, {1, 48000}) / 2, 0, 24));
        if (!keptAudio.fifo) return {"recording_export_failed", putgd::strings::record::clip_exporter::cannot_allocate_the_audio_queue(), {}};
        const int frameSize = (audio.context->codec->capabilities & AV_CODEC_CAP_VARIABLE_FRAME_SIZE) || audio.context->frame_size <= 0 ? 1024 : audio.context->frame_size;
        // Whole encoder frames from the queue; the rest too once the audio ended.
        auto encodeQueued = [&](bool all) -> Error {
            while (av_audio_fifo_size(keptAudio.fifo) >= frameSize || (all && av_audio_fifo_size(keptAudio.fifo) > 0)) {
                FramePtr out(av_frame_alloc());
                out->format = audio.context->sample_fmt;
                out->sample_rate = audio.context->sample_rate;
                out->nb_samples = std::min(frameSize, av_audio_fifo_size(keptAudio.fifo));
                if (av_channel_layout_copy(&out->ch_layout, &audio.context->ch_layout) < 0 || av_frame_get_buffer(out.get(), 0) < 0) return {"recording_export_failed", putgd::strings::record::failure::audio_allocation(), {}};
                if (av_audio_fifo_read(keptAudio.fifo, reinterpret_cast<void**>(out->extended_data), out->nb_samples) < out->nb_samples) return {"recording_export_failed", putgd::strings::record::clip_exporter::cannot_read_the_audio_queue(), {}};
                out->pts = samples;
                samples += out->nb_samples;
                report(0.90 + 0.08 * std::clamp(double(samples) / double(totalAudioSamples), 0.0, 1.0));
                if (auto e = encodeFrame(output, audio, out.get(), packet.get())) return cancelOr(e);
            }
            return {};
        };
        auto drain = [&]() -> Error {
            for (;;) {
                const int r = av_buffersink_get_frame(audioGraph.sink, filtered.get());
                if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return {};
                if (r < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::audio_filtering_failed(), r);
                auto e = keptAudio.take(filtered.get());
                av_frame_unref(filtered.get());
                if (!e) e = encodeQueued(false);
                if (e) return e;
            }
        };
        bool done = false;
        const auto untilPts = end + av_rescale_q(2000000, microseconds, audioTimeBase);
        const qint64 audioSpanUs = std::max<qint64>(1, endUs - originUs);
        while (!done) {
            if (cancelled.load()) return {"cancelled", putgd::strings::record::failure::export_cancelled(), {}};
            int r = input.read(packet.get());
            if (r == AVERROR_EOF) { avcodec_send_packet(input.audio, nullptr); done = true; }
            else if (r < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::reading_the_clip_audio_failed(), r);
            else if (packet->stream_index != input.audioIndex) {
                if (packet->stream_index == input.videoIndex && packet->pts != AV_NOPTS_VALUE) {
                    const qint64 pktUs = av_rescale_q(packet->pts - streamOrigin(videoStream), videoStream->time_base, microseconds);
                    report(0.90 + 0.04 * std::clamp(double(pktUs) / double(audioSpanUs), 0.0, 1.0));
                }
                av_packet_unref(packet.get());
                continue;
            }
            else { const bool past = packet->pts != AV_NOPTS_VALUE && packet->pts > untilPts; r = avcodec_send_packet(input.audio, packet.get()); av_packet_unref(packet.get()); if (r < 0 && r != AVERROR(EAGAIN)) return fail("recording_export_failed", putgd::strings::record::clip_exporter::audio_decoding_failed(), r); if (past) { avcodec_send_packet(input.audio, nullptr); done = true; } }
            for (;;) {
                r = avcodec_receive_frame(input.audio, frame.get());
                if (r == AVERROR(EAGAIN)) break;
                if (r == AVERROR_EOF) { if ((r = flushSource(audioGraph.source)) < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::audio_filtering_failed(), r); if (auto e = drain()) return e; break; }
                if (r < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::audio_decoding_failed(), r);
                frame->pts = frame->best_effort_timestamp;
                r = av_buffersrc_add_frame_flags(audioGraph.source, frame.get(), AV_BUFFERSRC_FLAG_KEEP_REF);
                av_frame_unref(frame.get());
                if (r == AVERROR_EOF) { done = true; if (auto e = drain()) return e; break; }
                if (r < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::audio_filtering_failed(), r);
                if (auto e = drain()) return e;
            }
        }
        while (!keptAudio.finished()) {
            if (cancelled.load()) return {"cancelled", putgd::strings::record::failure::export_cancelled(), {}};
            if (auto e = keptAudio.finish(frameSize)) return e;
            if (auto e = encodeQueued(false)) return e;
        }
        if (auto e = encodeQueued(true)) return e;
        if (auto e = encodeFrame(output, audio, nullptr, packet.get())) return cancelOr(e);
        debugLog(QStringLiteral("export audio samples=%1 of %2 trimmed in %3 spans").arg(samples).arg(keptAudio.position).arg(keptAudio.pieces.size()));
        result.audioEncoder = audio.name;
    }
    if (output->pb) {
        ioProgress.preTrailerBytes = std::max<qint64>(1, output->pb->bytes_written);
        ioProgress.lastWritten = output->pb->bytes_written;
        ioProgress.finalizing = true;
    }
    rc = av_write_trailer(output);
    ioProgress.finalizing = false;
    if (rc < 0) return cancelOr(fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_finish_the_output_file(), rc));
    outputGuard.reset();
    result.bytes = QFileInfo(request.output).size();
    result.frames = frames;
    result.durationUs = av_rescale_q(lastPts + 1, video.context->time_base, microseconds);
    result.videoEncoder = video.name;
    result.size = outputSize;
    // namesStep: the message already says the export failed, so the review shows it as it is (ReviewWindow::refreshStatus).
    if (result.bytes < 1) return {"recording_export_failed", putgd::strings::record::clip_exporter::the_produced_no_file(), {{"namesStep", true}}};
    outputCommitted = true;
    report(1.0);
    return {};
}

namespace {
Error frameToImage(const AVFrame* chosen, QImage& image) {
    if (!chosen || chosen->width < 1 || chosen->height < 1)
        return {"recording_export_failed", putgd::strings::record::failure::frame_conversion(), {}};
    FrameScaler scaler;
    if (!scaler.scale(chosen, QSize(chosen->width, chosen->height), ScaleFilter::Bilinear, image))
        return {"recording_export_failed", putgd::strings::record::failure::frame_conversion(), {}};
    return {};
}
// The masks active at frameUs, or at shownAtUs (the time the frame is shown
// for, when that differs), drawn the way the export renders them.
void applyMasks(QImage& image, const RecordingEdit& edit, qint64 frameUs, const QSize& canvas, std::optional<qint64> shownAtUs = std::nullopt) {
    const QRect bounds(QPoint(0, 0), canvas.isEmpty() ? image.size() : canvas);
    for (const auto& kind : {QStringLiteral("solid"), QStringLiteral("blur")})
    for (const auto& mask : edit.masks) {
        if (mask.kind != kind) continue;
        const auto active = [&](qint64 t) { return mask.start <= t && t < mask.end; };
        if (!active(frameUs) && !(shownAtUs && active(*shownAtUs))) continue;
        const auto r = mask.rect.intersected(bounds).intersected(image.rect());
        if (r.width() < 2 || r.height() < 2) continue;
        if (mask.kind == "solid") { QPainter painter(&image); painter.fillRect(r, Qt::black); }
        else editor::videoBlur(image, r, std::clamp(mask.strength, 2, std::max(2, std::min(r.width(), r.height()) / 2 - 1)));
    }
}
QImage fitPreview(const QImage& image, int maxEdge) {
    const auto size = recording::outputSize(image.size(), maxEdge);
    return size == image.size() ? image : image.scaled(size, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
}
}
// The review viewer's live cover (#1613 D4): one cover's effect painted onto a
// preview-sized picture, its rect and blur strength scaled from canvas pixels.
void paintCoverPreview(QImage& image, const RecordingMask& mask, const QSize& canvas) {
    if (mask.annotation()) return;
    const QSize source = canvas.isEmpty() ? image.size() : canvas;
    if (source.isEmpty() || image.isNull()) return;
    const double sx = double(image.width()) / source.width(), sy = double(image.height()) / source.height();
    const QRect r = QRectF(mask.rect.x() * sx, mask.rect.y() * sy, mask.rect.width() * sx, mask.rect.height() * sy).toAlignedRect().intersected(image.rect());
    if (r.width() < 1 || r.height() < 1) return;
    // Any blur, however small, is previewed as a blur: what the export does (W2).
    if (mask.kind == "solid") { QPainter painter(&image); painter.fillRect(r, Qt::black); return; }
    if (image.format() != QImage::Format_RGB32 && image.format() != QImage::Format_ARGB32 && image.format() != QImage::Format_ARGB32_Premultiplied) image = image.convertToFormat(QImage::Format_RGB32);
    const int radius = std::clamp(int(std::lround(std::clamp(mask.strength, 2, 64) * std::min(sx, sy))), 1, std::max(1, std::min(r.width(), r.height()) / 2 - 1));
    editor::videoBlur(image, r, radius);
}
void paintReviewOverlays(QImage& image, const FrameOverlays& edit, const QSize& canvas, qint64 frameUs, qint64 requestedUs) {
    for (const auto& kind : {QStringLiteral("solid"), QStringLiteral("blur")})
        for (const auto& mask : edit.masks) {
            const auto active = [&](qint64 t) { return mask.start <= t && t < mask.end; };
            if (mask.kind == kind && (active(frameUs) || active(requestedUs))) paintCoverPreview(image, mask, canvas);
        }
    paintAnnotations(image, edit.masks, canvas, requestedUs, edit.labels);
}
Error probeClip(const QString& path, qint64& durationUs, QSize& canvas) {
    Input input;
    if (auto e = input.open(path, false)) return e;
    const auto* stream = input.format->streams[input.videoIndex];
    canvas = QSize(stream->codecpar->width, stream->codecpar->height);
    durationUs = input.format->duration > 0 ? input.format->duration : (stream->duration > 0 ? av_rescale_q(stream->duration, stream->time_base, microseconds) : 0);
    return {};
}
Error renderPreviewFrame(const AVFrame* frame, const RecordingEdit& edit, qint64 frameUs, const QSize& canvas, int maxEdge, QImage& out, std::optional<qint64> requestedUs) {
    QImage image;
    if (auto e = frameToImage(frame, image)) return e;
    applyMasks(image, edit, frameUs, canvas, requestedUs);
    paintAnnotations(image, edit.masks, canvas.isEmpty() ? image.size() : canvas, requestedUs.value_or(frameUs));
    out = fitPreview(image, maxEdge);
    return {};
}
Error previewFrame(const QString& path, const RecordingEdit& edit, const RecordingConfig& config, qint64 timeUs, int maxEdge, const QSize& canvas, QImage& out, qint64* actualTimeUs) {
    Input input;
    if (auto e = input.open(path, false)) return e;
    input.seekTo(timeUs, path, false);
    if (!input.format) return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_reopen_the_working_clip());
    const auto timeBase = input.format->streams[input.videoIndex]->time_base;
    const auto origin = streamOrigin(input.format->streams[input.videoIndex]);
    const auto target = origin + av_rescale_q(timeUs, microseconds, timeBase);
    PacketPtr packet(av_packet_alloc());
    FramePtr frame(av_frame_alloc()), chosen;
    bool done = false;
    while (!done) {
        int rc = input.read(packet.get());
        if (rc == AVERROR_EOF) { avcodec_send_packet(input.video, nullptr); done = true; }
        else if (rc < 0) return fail("recording_export_failed", putgd::strings::record::failure::clip_read(), rc, "unreadable");
        else if (packet->stream_index != input.videoIndex) { av_packet_unref(packet.get()); continue; }
        else { rc = avcodec_send_packet(input.video, packet.get()); av_packet_unref(packet.get()); if (rc < 0 && rc != AVERROR(EAGAIN)) return fail("recording_export_failed", putgd::strings::record::clip_exporter::decoding_failed_name_code_rc(QString::fromUtf8(input.video->codec->name), rc), rc); }
        for (;;) {
            rc = avcodec_receive_frame(input.video, frame.get());
            if (rc == AVERROR(EAGAIN)) break;
            if (rc == AVERROR_EOF) { done = true; break; }
            if (rc < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::decoding_failed_name_code_rc(QString::fromUtf8(input.video->codec->name), rc), rc);
            const auto pts = frame->best_effort_timestamp;
            chosen.reset(av_frame_clone(frame.get()));
            av_frame_unref(frame.get());
            if (pts >= target) { done = true; break; }
        }
    }
    if (!chosen) return {"recording_export_failed", putgd::strings::record::failure::frame_decode(), {{"reason", "no_frame"}}};
    const auto frameUs = av_rescale_q(chosen->best_effort_timestamp - origin, timeBase, microseconds);
    if (actualTimeUs) *actualTimeUs = frameUs;
    Q_UNUSED(config);
    return renderPreviewFrame(chosen.get(), edit, frameUs, canvas, maxEdge, out, timeUs);
}

struct FrameSequence::Private {
    AVFormatContext* format = nullptr;
    VideoDecoder decoder;
    AVPacket* pending = nullptr;
    int videoIndex = -1;
    QString path;
    PacketPtr packet{av_packet_alloc()};
    FramePtr frame{av_frame_alloc()};
    FrameScaler scaler;
    AVRational timeBase{1, 1};
    qint64 origin = 0, startTarget = 0;
    std::optional<qint64> lastDeliveredPts;
    std::optional<qint64> resumeAfterPts;
    bool ended = false, flushed = false;
    HwDecodeHooks hooks;

    ~Private() { close(); }
    void close() {
        if (pending) av_packet_free(&pending);
        scaler.reset();
        decoder.close();
        if (format) avformat_close_input(&format);
        videoIndex = -1;
    }
    int readPacket(AVPacket* out) {
        if (pending) { av_packet_move_ref(out, pending); av_packet_free(&pending); return 0; }
        return av_read_frame(format, out);
    }
    Error openFormat(const QString& clip) {
        if (pending) av_packet_free(&pending);
        if (format) avformat_close_input(&format);
        videoIndex = -1;
        int rc = avformat_open_input(&format, QFile::encodeName(clip).constData(), nullptr, nullptr);
        if (rc < 0) return fail("recording_export_failed", putgd::strings::record::failure::clip_open(), rc, "unreadable");
        if ((rc = avformat_find_stream_info(format, nullptr)) < 0) return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_read_the_working_clip(), rc, "unreadable");
        const AVCodec* found = nullptr;
        videoIndex = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, &found, 0);
        if (videoIndex < 0 || !found) return fail("recording_export_failed", putgd::strings::record::failure::no_video(), 0, "no_video");
        const auto* stream = format->streams[videoIndex];
        timeBase = stream->time_base;
        origin = streamOrigin(stream);
        return {};
    }
    // Seeks backward to a verified keyframe at or before target (stream units).
    // On Matroska first-cluster overshoot, reopens the container at byte 0
    // without tearing down the active decoder or retrying failed hardware.
    bool seekToPts(qint64 target) {
        if (!format || videoIndex < 0 || !decoder.context()) return false;
        if (pending) av_packet_free(&pending);
        const int sought = av_seek_frame(format, videoIndex, target, AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(decoder.context());
        AVPacket* probe = av_packet_alloc();
        bool restart = sought < 0;
        while (!restart && av_read_frame(format, probe) >= 0) {
            if (probe->stream_index != videoIndex) { av_packet_unref(probe); continue; }
            if (probe->pts != AV_NOPTS_VALUE && probe->pts <= target && (probe->flags & AV_PKT_FLAG_KEY)) {
                pending = probe;
                return true;
            }
            restart = true;
        }
        av_packet_free(&probe);
        if (openFormat(path)) return false;
        if (format->streams[videoIndex]->codecpar->codec_id != decoder.context()->codec_id) {
            avformat_close_input(&format);
            videoIndex = -1;
            return false;
        }
        avcodec_flush_buffers(decoder.context());
        return true;
    }
    bool fallback(const char* step, int avRc = 0) {
        if (!decoder.usingHardware() || !format || videoIndex < 0) return false;
        av_frame_unref(frame.get());
        av_packet_unref(packet.get());
        if (!decoder.fallback(format->streams[videoIndex], step, avRc)) return false;
        const qint64 seekPts = lastDeliveredPts ? (*lastDeliveredPts + 1) : startTarget;
        if (!seekToPts(seekPts)) return false;
        resumeAfterPts = lastDeliveredPts;
        flushed = false;
        return true;
    }
};
FrameSequence::FrameSequence() : d_(std::make_unique<Private>()) {}
FrameSequence::~FrameSequence() = default;
QString FrameSequence::decoder() const { return d_->decoder.label(); }
void FrameSequence::setDecodeHooksForTest(const HwDecodeHooks& hooks) { d_->hooks = hooks; }
Error FrameSequence::open(const QString& path, qint64 startUs) {
    const HwDecodeHooks hooks = d_->hooks;
    d_ = std::make_unique<Private>();
    d_->hooks = hooks;
    d_->path = path;
    if (auto e = d_->openFormat(path)) return e;
    if (const QString error = d_->decoder.open(d_->format->streams[d_->videoIndex], d_->hooks); !error.isEmpty())
        return fail("recording_export_failed", putgd::strings::record::failure::clip_decode());
    debugLog(QStringLiteral("playback decoder: %1").arg(d_->decoder.label()));
    d_->startTarget = d_->origin + av_rescale_q(startUs, microseconds, d_->timeBase);
    if (!d_->seekToPts(d_->startTarget))
        return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_reopen_the_working_clip());
    return {};
}
Error FrameSequence::seek(const QString& path, qint64 startUs) {
    if (!d_->format || !d_->decoder.context() || d_->path != path) return open(path, startUs);
    av_frame_unref(d_->frame.get());
    av_packet_unref(d_->packet.get());
    d_->startTarget = d_->origin + av_rescale_q(startUs, microseconds, d_->timeBase);
    d_->lastDeliveredPts.reset();
    d_->resumeAfterPts.reset();
    if (!d_->seekToPts(d_->startTarget))
        return fail("recording_export_failed", putgd::strings::record::clip_exporter::cannot_reopen_the_working_clip());
    d_->ended = d_->flushed = false;
    return {};
}
void FrameSequence::playSpan(const FrameOverlays& edit, int fps, qint64 from, qint64 end, int maxEdge, const QSize& canvas,
                             const std::function<bool(qint64)>& wanted, const Present& present) {
    // Matroska stores 33,333 us as 33 ms. Recover the capture edge only
    // within half a timestamp tick, retaining the actual PTS for privacy.
    const qint64 tick = av_rescale_q(1, d_->timeBase, microseconds);
    const auto reviewTime = [&](qint64 pts) -> qint64 {
        if (fps <= 0 || tick > 1000) return pts;
        const qint64 edge = av_rescale(av_rescale(pts, fps, 1000000), 1000000, fps);
        return std::abs(edge - pts) <= tick / 2 ? edge : pts;
    };
    std::set<qint64> changes;
    for (const auto& mask : edit.masks)
        for (const auto at : {mask.start, mask.end})
            if (at > from && at < end) changes.insert(at);
    auto change = changes.begin();
    QImage held;
    qint64 actual = 0;
    const auto show = [&](qint64 at) {
        QImage image = held;
        paintReviewOverlays(image, edit, canvas.isEmpty() ? image.size() : canvas, actual, at);
        return present(image, actual, at);
    };
    const auto holdUntil = [&](qint64 until) {
        while (change != changes.end() && *change < until) {
            const auto at = *change++;
            // A late picture can be dropped, but a late overlay change
            // still applies until the next change or picture, exclusively.
            const auto nextAt = change == changes.end() ? until : std::min(*change, until);
            if (!held.isNull() && (wanted(at) || wanted(nextAt - 1)) && !show(at)) return false;
        }
        return true;
    };
    const auto convert = [&](qint64 pts) {
        const auto at = reviewTime(pts);
        return at >= end || (at >= from && wanted(at));
    };
    // Keep the unpainted picture private to the decoder thread. Composite
    // afresh at each boundary, including gaps before a cut or at EOF.
    QImage picture;
    qint64 pts = 0;
    while (next({}, maxEdge, canvas, picture, pts, nullptr, convert)) {
        const auto at = reviewTime(pts);
        if (at >= end) break;
        if (!holdUntil(at)) return;
        if (change != changes.end() && *change == at) ++change;
        held = std::move(picture);
        actual = pts;
        if (!show(at)) return;
    }
    holdUntil(end);
}
bool FrameSequence::next(const FrameOverlays& edit, int maxEdge, const QSize& canvas, QImage& out, qint64& frameUs, Error* error, const std::function<bool(qint64)>& wanted) {
    auto& d = *d_;
    auto report = [&](const Error& e) { if (error) *error = e; d.ended = true; return false; };
    if (!d.format || !d.decoder.context()) return false;
    while (!d.ended) {
        int rc = avcodec_receive_frame(d.decoder.context(), d.frame.get());
        if (rc == AVERROR(EAGAIN)) {
            if (d.flushed) { d.ended = true; break; }
            rc = d.readPacket(d.packet.get());
            if (rc == AVERROR_EOF) { avcodec_send_packet(d.decoder.context(), nullptr); d.flushed = true; continue; }
            if (rc < 0) return report(fail("recording_export_failed", putgd::strings::record::failure::clip_read(), rc));
            if (d.packet->stream_index != d.videoIndex) { av_packet_unref(d.packet.get()); continue; }
            rc = avcodec_send_packet(d.decoder.context(), d.packet.get());
            av_packet_unref(d.packet.get());
            if (rc < 0 && rc != AVERROR(EAGAIN)) {
                if (d.fallback("send_packet", rc)) continue;
                return report(fail("recording_export_failed", putgd::strings::record::clip_exporter::decoding_failed(), rc));
            }
            continue;
        }
        if (rc == AVERROR_EOF) {
            if (d.decoder.hardwareRejected() && d.fallback("format_rejected")) continue;
            d.ended = true;
            break;
        }
        if (rc < 0) {
            if (d.fallback("receive_frame", rc)) continue;
            return report(fail("recording_export_failed", putgd::strings::record::clip_exporter::decoding_failed(), rc));
        }
        const auto pts = d.frame->best_effort_timestamp;
        // A backward seek decodes from the keyframe before the start; skip up to it,
        // and after a mid-stream fallback skip frames already delivered.
        if (pts < d.startTarget || (d.resumeAfterPts && pts <= *d.resumeAfterPts)) { av_frame_unref(d.frame.get()); continue; }
        const auto at = av_rescale_q(pts - d.origin, d.timeBase, microseconds);
        if (wanted && !wanted(at)) { av_frame_unref(d.frame.get()); continue; }
        const QSize full(d.frame->width, d.frame->height);
        const QSize target = recording::outputSize(full, maxEdge);
        if (target.isEmpty()) {
            av_frame_unref(d.frame.get());
            return report(fail("recording_export_failed", putgd::strings::record::failure::frame_conversion()));
        }
        rc = d.decoder.transferToSoftware(d.frame.get(), target, true);
        if (rc < 0) {
            if (d.fallback("transfer", rc)) continue;
            av_frame_unref(d.frame.get());
            return report(fail("recording_export_failed", putgd::strings::record::clip_exporter::decoding_failed(), rc));
        }
        const bool sameSize = target.width() == d.frame->width && target.height() == d.frame->height;
        QImage image;
        const bool scaledOk = d.scaler.scale(d.frame.get(), target, sameSize ? ScaleFilter::Point : ScaleFilter::Area, image);
        av_frame_unref(d.frame.get());
        if (!scaledOk)
            return report(fail("recording_export_failed", putgd::strings::record::failure::frame_conversion()));
        d.lastDeliveredPts = pts;
        d.resumeAfterPts.reset();
        frameUs = av_rescale_q(pts - d.origin, d.timeBase, microseconds);
        const QSize coverCanvas = canvas.isEmpty() ? full : canvas;
        paintReviewOverlays(image, edit, coverCanvas, frameUs, frameUs);
        out = std::move(image);
        if (d.decoder.hardwareTooSlow()) d.fallback("slow_transfer", 0);
        return true;
    }
    return false;
}
}
