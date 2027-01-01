#pragma once
#include "JsonReply.h"
#include "RecordingBackend.h"
#include "core/RecordingShell.h"
#include "core/RecordingClicks.h"
#include "core/RecordingInhibit.h"
#include "core/Operation.h"
#include <QElapsedTimer>
#include <QJsonArray>
#include <QMap>
#include <QObject>
#include <QPointer>
#include <QThreadPool>
#include <QTimer>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

class QThread;

namespace putgd {
// Owns the one active recording session: its durable intent (an operation in
// state `recording`), the authoritative state machine, the edit model and the
// private export staging. Media work lives behind RecordingBackend. Only the
// explicit `upload` command admits bytes to the shared artifact pipeline;
// preview, edits, local copies, cancel and restart never do.
class RecordingService final : public QObject {
    Q_OBJECT
public:
    struct Host {
        std::function<Settings()> settings;
        // Fills identity, settings snapshot, destination and ownership; rejects when busy.
        std::function<Error(Operation&)> accept;
        std::function<QJsonObject(const Operation&)> reviewOptions;
        std::function<void(const Operation&, std::function<void(Error)>)> persist;
        std::function<void(const Operation&)> observe;
        // Hands the validated export file to the immutable artifact pipeline.
        // `released` runs once the pipeline no longer needs the staged file.
        std::function<void(Operation, ClipboardPayload, std::function<void(bool stored)> released)> admit;
        // Terminal cancel/failure without any upload.
        std::function<void(Operation)> finish;
        // Saves a change the recording bar made to a remembered preference
        // (#1364: the microphone toggle); optional.
        std::function<void(const QJsonObject& preferences)> remember;
        // #2079: the review's Encrypt toggle changed for this operation; optional.
        std::function<void(const QString& operationId, bool on)> encrypt;
        // #4464: Copy path in the review, so the link of its upload can still follow it.
        std::function<void(const QString& operationId, const QString& path, std::function<void(Error)>)> copyPath;
        // #2079: why this operation can't be encrypted now (encrypt_unavailable, encrypt_check_required, or
        // encrypt_passphrase_locked), or no error when it can; an upload request that asks for
        // encryption is refused with it before anything is exported. Optional.
        std::function<Error(const Operation&)> encryptRefusal;
        // #2079: the Encrypt choice the review's toggle holds now (as the window shows it); an
        // upload started without its own encrypt is admitted with it. Optional.
        std::function<bool(const Operation&)> encryptChoice;
        // The desktop's shortcut status (capabilities()["shortcuts"]), for the hotkey a bar names; optional.
        std::function<QJsonObject()> shortcuts;
        // The shared destination check: why the upload's destination (the operation's own, or `profileId`
        // when the review chose another saved one) can't take a file of this name and size, saying which
        // saved destinations can; no error when it can. Asked with bytes 0 before an export (the type
        // alone) and with the exact size after it, before anything is admitted. Optional.
        std::function<Error(const Operation&, const QString& profileId, const QString& fileName, qint64 bytes, bool encrypt)> uploadCheck;
        // The destination ("Other uploads go to") a clip goes to when its own refuses its format; empty when it stays.
        std::function<QString(const Operation&, const QString& fileName, qint64 bytes, bool encrypt)> follow;
        // After rebind to the destination `follow` named: History's note and the notice's reason ("Destination changed
        // to Files because Imgur doesn't accept .mp4 files."). Optional.
        std::function<void(Operation&, const QString& from, const QString& fileName)> followed;
        // Moves the operation, not yet admitted, to the saved destination `profileId` for this upload;
        // an error says why it can't, and the operation is unchanged. Optional.
        std::function<Error(Operation&, const QString& profileId)> rebind;
        // #4598: called when the user starts Upload from Review (before export begins), so clipboard
        // eligibility is measured from the click rather than from when recording started. Optional.
        std::function<void(Operation&, const QString& profileId)> uploadStarted;
    };
    RecordingService(QString stagingRoot, Host, QObject* parent = nullptr);
    ~RecordingService() override;
    void setBackend(std::unique_ptr<RecordingBackend>);
    // The desktop shell that selects regions and frames the recording where the
    // helper cannot (GNOME); not owned, and it must outlive the service.
    void setShell(RecordingShell* shell) { shell_ = shell; }
    // The desktop's window list for window recordings (KDE, GNOME Wayland); not owned.
    void setWindows(RecordingWindows* windows) { windows_ = windows; }
    // Where the desktop reports pointer presses for click highlights (#1364);
    // not owned. Unset on X11, where the helper reads them from the X server.
    void setClicks(RecordingClicks* clicks) { clicks_ = clicks; }
    // Keeps the screen awake while a capture is running (#4604); not owned.
    void setInhibit(RecordingInhibit* inhibit) { inhibit_ = inhibit; }
    // #4597: restore the shell's recording frame and click watch when GNOME's extension returns.
    void restoreShell();
    QJsonObject capabilities() const;
    bool active() const { return session_.has_value(); }
    QString activeId() const { return session_ ? session_->op.id : QString{}; }
    // #2079: where the session is, for the Encrypt toggle: its window is open, or an export runs.
    bool reviewing() const { return session_ && session_->state == RecordingState::Reviewing; }
    bool exporting() const { return session_ && session_->state == RecordingState::Exporting; }
    // capabilities | windows | prepare | start | pause | resume | stop | cancel |
    // recovered | inspect | select | raise | overlay | edit | preview | saveCopy | upload
    void command(const QString& command, const QJsonObject& params, JsonReply);
    // The tray and shortcut entry: with no session, prepare a dragged region with
    // the default configuration; otherwise "open" raises the session's window and
    // "toggle" starts a ready session or stops a recording (paused) one.
    // activationToken: the desktop's permission to bring that window forward, when the click or key brought one.
    void invoke(const QString& mode, JsonReply, const QString& activationToken = {});
    // #4497, #4564: a screenshot during a recording shows neither its frame and dimming nor its controls.
    // clearScreen runs `read` once the helper (and shell, where it draws the frame) has emptied them, or after
    // screenClearMs: the screenshot never waits longer or fails over it.
    // holdScreen before a clearScreen; what it returns brings everything back.
    bool drawsOnScreen() const;
    void clearScreen(std::function<void()> read);
    std::function<void()> holdScreen();
    static constexpr int screenClearMs = 250;
    void shutdown();
    // Abandoned exports never survive their resident. Pending cross-FS Save a copy
    // handoffs under pending-copies/ are preserved for startup recovery.
    static void discardStaging(const QString& root);
    // Moves unfinished cross-FS Save a copy files from <stagingRoot>/pending-copies/
    // into <recoveredRoot>/ (0700) via atomic same-FS rename (0600 preserved) and
    // unlinks each sidecar once moved so subsequent restarts never re-offer it.
    // The same for each recording nobody saved, uploaded or discarded, found in its own folder after a Quit, a
    // logout or a crash (#4568): moved, never copied, and left there when it can't be. Those entries say
    // `original` (the clip as captured, without review edits) and `moved`.
    static QJsonArray recoverPendingCopies(const QString& stagingRoot, const QString& recoveredRoot);
    static QString recoveredFolder(const QString& stagingRoot);
    // What put.gd says about kept originals, in the notice, `recovered` and a failed recording's error.
    static QString keptMessage(const QJsonArray& recordings);
    // Adds to what `recovered` answers and announces it.
    void noteRecovered(const QJsonArray& recordings);
    static RecordingLimits limits(const Settings&);
    // The smallest budget a recording starts with; prepare refuses below it (#213).
    static constexpr qint64 minimumBudgetBytes = 64LL * 1024 * 1024;
    enum class CopyPlacement {
        Moved,
        CrossDevice,
        Failed
    };
    enum class NoReplaceFallbackMode {
        Normal,
        NoRenameat2,
        NoRenameat2OrLink
    };
    using SaveCopyRenameHook = std::function<CopyPlacement(const QString& from, const QString& to, bool replace)>;
    using SaveCopyWorkerHook = std::function<void(QThread* thread, const std::atomic_bool& cancel)>;
    using SaveCopyChunkHook = std::function<void(const QString& partPath, qint64 bytesWritten)>;
    using SaveCopyCloseHook = std::function<void(const QString& partPath, qint64 bytesWritten)>;
    using SaveCopyUnlinkHook = std::function<void(const QString& partPath, std::function<void()> doUnlink)>;
    void setSaveCopyHooksForTesting(SaveCopyRenameHook renameHook, SaveCopyWorkerHook workerHook = {},
                                    SaveCopyChunkHook chunkHook = {}, SaveCopyCloseHook closeHook = {}) {
        saveCopyRenameHookForTesting_ = std::move(renameHook);
        saveCopyWorkerHookForTesting_ = std::move(workerHook);
        saveCopyChunkHookForTesting_ = std::move(chunkHook);
        saveCopyCloseHookForTesting_ = std::move(closeHook);
    }
    void setSaveCopyShutdownStallTimeoutForTesting(int stallMs) {
        saveCopyStallTimeoutMs_ = stallMs;
    }
    void setNoticeSeenForTesting(int ms) { noticeSeenMs_ = ms; }
    void setSaveCopyWorkerExitHookForTesting(std::function<void()> hook) {
        saveCopyWorkerExitHookForTesting_ = std::move(hook);
    }
    void setSaveCopyUnlinkHookForTesting(SaveCopyUnlinkHook hook) {
        saveCopyUnlinkHookForTesting_ = std::move(hook);
    }
    void setNoReplaceFallbackForTesting(NoReplaceFallbackMode mode) { saveCopyNoReplaceModeForTesting_ = mode; }
    static CopyPlacement tryPlaceSameFsForTesting(const QString& from, const QString& to, bool replace,
                                                  NoReplaceFallbackMode mode = NoReplaceFallbackMode::Normal);
signals:
    void changed(const QString& operationId);
    void recordingsRecovered(const QJsonArray& recordings);
    // The capture ended itself on its byte budget (#225), on an error (#4589) or with its display (#4604), and what was recorded is in review.
    // `code` names it for the error log, `stop` is recording.inspect's stopDetails.
    void stoppedEarly(const QString& operationId, const QString& code, const QJsonObject& stop);
    // #3156: the review window was asked for (invoke) and the desktop kept it behind another one, or it came forward since.
    void reviewBehind(const QString& operationId, bool behind);
private:
    struct DiagnosticCopy {
        bool finished = false;
        QList<std::function<void()>> replies;
    };
    struct ServiceGate {
        std::mutex mutex;
        RecordingService* service = nullptr;
    };
    struct SaveCopyTask {
        std::atomic_bool cancel{false};
        std::atomic_bool discardPending{false};
        std::atomic_bool allBytesWritten{false};
        std::atomic_int64_t bytesWritten{0};
        std::atomic_int64_t lastProgressMs{0};
        std::atomic_bool failed{false};
        std::mutex mutex;
        std::condition_variable cv;
        bool finished = false;
        bool preserveOnCancel = false;
        QString partPath;
        QString pendingFile;
        QString pendingJson;
    };
    struct SaveCopyWorker {
        std::shared_ptr<SaveCopyTask> task;
        std::thread thread;
    };
    struct Session {
        Operation op;
        RecordingState state = RecordingState::Preparing;
        QString pending;
        // A step outside recording::allowedStep was logged for this session (#1434).
        bool offTableStep = false;
        RecordingTarget target;
        RecordingConfig config;
        QSize canvas;
        qint64 duration = 0;
        RecordingEdit edit;
        // #1613: the review's undo and redo steps; reset with the edit when review starts.
        RecordingEditHistory history;
        QJsonObject progress;
        // The latest saveCopy/upload export: {command, status, revision, path?, bytes?, durationUs?, error?}.
        QJsonObject lastExport;
        QJsonObject lastExportRequest;
        QString savedCopyPath;  // the last copy saved from the review, which its Copy path copies
        // An upload's export its destination refused after the export (too large, a type it doesn't take):
        // {path, revision, config, bytes, durationUs}. Upload again at the same revision and output (to
        // another destination) sends this file instead of exporting again; anything else discards it.
        QJsonObject keptExport;
        // Each answered review-window proposal by number: {} when applied, else
        // its refusal {code, message, revision}. recording.review reads its own
        // proposals' outcomes here; the newest 128 are kept.
        QMap<quint64, QJsonObject> proposalOutcomes;
        // While the helper exports (it takes no edit then): proposal answers and
        // whether another push waits, and a format or sound choice made meanwhile.
        bool helperExporting = false, pushHeld = false;
        QList<QJsonObject> heldAnswers;
        QJsonObject heldConfig;
        // The window's latest output choice (its configChanged seq) applied here.
        quint64 windowConfigSeq = 0;
        std::optional<bool> overlayExcluded;
        // outside | inside | hidden | compositor: where the control bar ended up.
        QString overlayPlacement;
        // "helper" or "shell" while a region selection is open; `selection`
        // numbers the shell selector so a superseded reply is ignored.
        QString selector;
        quint64 selection = 0;
        // The logical rectangle the stream records, and whether the shell draws its frame.
        QRect recorded;
        bool shellFrame = false;
        QString staging;
        // Why the helper ended the capture: user, or budget when the disk/file cap ran out.
        QString stopReason;
        // Finalization survives later review/edit/export state transitions.
        bool captureStopped = false;
        std::shared_ptr<DiagnosticCopy> diagnosticCopy;
        std::shared_ptr<SaveCopyTask> saveCopy;
        // Kept handoff in pending-copies/ from a failed Save a copy in this session:
        // stays until the recording is saved, uploaded, or explicitly discarded.
        QString retainedPendingFile;
        QString retainedPendingJson;
        // Capture capability survives silent export formats during review.
        bool capturedSystemAudio = false;
        // #1364: the track also (or only) holds the microphone.
        bool capturedMicrophone = false;
        bool clickWatchTried = false;  // the desktop was asked to report clicks for this recording, whatever it answered
        // #1994: the error of a native source that failed while this start ran and whose
        // teardown has not returned yet; a start that then misses its deadline stalled there.
        QString startTrouble;
        // Whether the PipeWire daemon had hung up on the helper's connection by then.
        bool startDaemonGone = false;
        // Which bound set the budget at prepare (disk_space or max_file_bytes), and after
        // a budget stop {reason, message, hint, budgetBytes, maxFileBytes, durationUs, freeBytes?, ...}.
        QString budgetLimit;
        QJsonObject stopDetails;
        int exports = 0;
        quint64 generation = 0;
        // Screenshots that keep the screen clear now (#4497).
        int screenClears = 0;
        // Since the session was accepted: the log's step timings (#250).
        QElapsedTimer clock;
    };
    QJsonObject publicJson(const Session&) const;
    // The phase defaults to the state; Upload's export reports as `encoding`.
    void transition(Session&, RecordingState, const QString& phase = {});
    void pushEdit(Session&, QJsonObject answer = {});
    void resumeReview(Session&);
    // Logs, once per session, a step outside the from/to table; the step is taken all the same.
    void checkStep(Session&, RecordingState to);
    QJsonObject limitsJson(const Session&) const;
    void fail(Error);
    void cancelActive(JsonReply);
    void handleEvent(const QJsonObject&);
    void keepDiagnosticClip(Session&);
    void replyToStop(const Session&, JsonReply);
    void stoppedOnBudget(Session&, const QJsonObject& observed = {});
    void stoppedOnError(Session&, const QJsonObject& observed);
    void stoppedWithoutSource(Session&);
    void sayStopped(Session&, const QJsonObject& details);
    // `remembered`: the tray, dashboard and shortcut entry, whose microphone
    // and click-highlight choices are preferences, not requests: where one is
    // unavailable the recording prepares without it instead of failing.
    void prepareSession(const QJsonObject& params, JsonReply, bool remembered = false);
    // {available, route, drawnBy, targets, reason?, message?} for this desktop.
    QJsonObject clickCapability() const;
    // Click highlights run from Record to Stop: the desktop's presses go to the
    // helper, which draws them (or the compositor's own effect is switched on).
    // then: runs once the desktop has answered (or after clickWatchWaitMs), whether or not it could watch.
    void watchClicks(Session&, std::function<void()> then = {});
    void startCapture(const QString& id, JsonReply);
    static constexpr int clickWatchWaitMs = 1500;
    void unwatchClicks();
    void setScreenAwake(bool on);
    // What a capture reported it records: {audioSources: {system, microphone}}, or
    // only audioEncoder from a backend that predates the microphone.
    static void noteCaptured(Session&, const QJsonObject& result, bool required);
    // The input a prepare (or the capabilities) asks about: the request's own
    // device, else the one chosen in Settings, else the system default.
    QString microphoneDevice(const QJsonObject& params) const;
    // capabilities() with what the sound server offers right now.
    QJsonObject withMicrophone(QJsonObject capabilities, const QJsonObject& microphones) const;
    // After the durable intent: a shell selection when needed, then the backend.
    void beginPrepare(quint64 generation);
    // A window target: the active external window or the identity asked for,
    // from the desktop's window list, before the helper opens its stream.
    void resolveWindow(quint64 generation);
    void prepareBackend(quint64 generation);
    void prepared(Error, const QJsonObject& result);
    QJsonObject shellFrame(const Session&, RecordingState) const;
    void closeShell(Session&);
    void commandSession(const QString& command, const QJsonObject& params, JsonReply);
    // `reply` answers once the export starts (or is refused); `done`, when
    // given, runs with the export's outcome.
    void retryExport(JsonReply reply, JsonReply done = {});
    void exportTo(const QString& command, const QJsonObject& params, JsonReply reply, JsonReply done = {});
    // The kept export for this revision and output, if any; a stale one is removed.
    QJsonObject takeKeptExport(Session&, quint64 revision);
    RecordingBackend::Reply marshal(quint64 generation, std::function<void(Error, QJsonObject)>);
    // While the capture starts, records, is paused or stops, every event from the backend
    // restarts silence_; when it runs out the helper is taken as hung, and the
    // session fails and ends it (#1994). Stopped in every other state.
    void heard(const Session&);
    static bool watched(RecordingState);
    // A start the helper stalled in after its PipeWire source failed: pipewire_stopped when
    // the daemon hung up, source_failed otherwise; `error` when nothing failed first.
    static Error stalledStart(const Session&, Error error);
    void reapFinishedSaveCopyWorkers();
    static void clearRetainedPendingCopy(Session&);
    // Takes an unsaved clip out of the helper's reach inside its own folder, which needs no disk space. False when
    // there is nothing to keep: no picture yet, or a copy of it is kept already.
    static bool holdsUnsaved(const QString& staging);
    static bool setAside(const QString& staging);
    static QJsonObject recoverRecording(const QString& staging, const QString& recoveredRoot);
    // A copy of the recording is saved or waits in pending-copies/, so the clip itself isn't kept a second time.
    static void markCopyKept(const Session&);
    static void unmarkCopyKept(const Session&);
    // When a session ends, the recorder can go a moment before put.gd, and the notice about what it kept is shown on a
    // desktop that is closing. Until noticeSeenMs_ have passed, the next start says it again.
    void repeatIfEnding(const QJsonObject& entry);
    static QJsonArray unseenNotices(const QString& stagingRoot);
    QJsonArray recovered_;
    QTimer silence_;
    QThreadPool diagnosticCopies_{this};
    std::shared_ptr<ServiceGate> saveCopyGate_;
    std::vector<SaveCopyWorker> saveCopyWorkers_;
    int saveCopyStallTimeoutMs_ = 10000;
    int noticeSeenMs_ = 10000;
    SaveCopyRenameHook saveCopyRenameHookForTesting_;
    SaveCopyWorkerHook saveCopyWorkerHookForTesting_;
    SaveCopyChunkHook saveCopyChunkHookForTesting_;
    SaveCopyCloseHook saveCopyCloseHookForTesting_;
    SaveCopyUnlinkHook saveCopyUnlinkHookForTesting_;
    std::function<void()> saveCopyWorkerExitHookForTesting_;
    NoReplaceFallbackMode saveCopyNoReplaceModeForTesting_ = NoReplaceFallbackMode::Normal;
    QString stagingRoot_;
    Host host_;
    std::unique_ptr<RecordingBackend> backend_;
    RecordingShell* shell_ = nullptr;
    RecordingWindows* windows_ = nullptr;
    RecordingClicks* clicks_ = nullptr;
    bool clicksWatched_ = false;
    RecordingInhibit* inhibit_ = nullptr;
    bool screenAwake_ = false;
    std::optional<Session> session_;
    quint64 generation_ = 0;
    bool stopping_ = false;
    // Set by invoke() for the prepare it issues: its choices are remembered preferences.
    bool rememberedPreferences_ = false;
};
}
