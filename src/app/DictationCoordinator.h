// Port of Jot (Apache-2.0, Copyright 2026 Google LLC) — DictationCoordinator.
#pragma once

#include "../core/DictationState.h"
#include "../core/HotkeyProcessor.h"
#include "../core/SessionMeta.h"
#include "../core/TextPipeline.h"
#include "../net/Cancel.h"
#include <QCoreApplication>
#include <QHash>
#include <QList>
#include <QMutex>
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <functional>
#include <optional>

namespace jot {

class AudioCapture;
class LiveTranscriber;
class LiveStream;
struct AudioCaptureResult;

class DictationCoordinator : public QObject {
    Q_OBJECT
public:
    explicit DictationCoordinator(QObject *parent = nullptr);
    ~DictationCoordinator() override;

    DictationState state() const { return m_state; }
    float micLevel() const { return m_micLevel; }
    QString lastResult() const { return m_lastResult; }
    QString coachingHint() const { return m_coachingHint; }
    SilenceReason lastSilenceReason() const { return m_lastSilenceReason; }
    TranscriptionProvider lastTranscriptionProvider() const { return m_lastProvider; }
    QString activeSessionFolder() const { return m_session ? m_session->folder : QString(); }
    /// Current recording/in-flight folder plus every detached background session folder.
    QStringList activeSessionFolders() const;

    void clearLastResult() { m_lastResult.clear(); }
    void noteLastResult(const QString &t) { m_lastResult = t; }
    void seedLastResult(const QString &t) { if (m_lastResult.isEmpty()) m_lastResult = t; }
    void forgetLastResult(const QString &t) { if (!t.isEmpty() && m_lastResult == t) m_lastResult.clear(); }

    /// Returns false when a begin was refused (busy / secure input).
    bool handle(HotkeyIntent intent);

    std::function<DictationContext()> contextProvider;
    std::function<void(const SessionMeta &, const QString &)> onSessionUpdate;
    std::function<void(const QUuid &)> onSessionDiscard;

    static constexpr float silencePeakThreshold = 0.06f;
    static constexpr double minimumSendableDuration = 0.4;
    static constexpr int releaseTailMs = 300;
    /// Delay after posting a paste chord before the next queued dictation overwrites the clipboard.
    static constexpr int pasteCooldownMs = 200;
    /// Budget for one transcription: the setting, plus 1 s per 10 s of audio beyond 30 s
    /// (with audio-aware cleanup headroom for direct Hydrogen).
    static double transcriptionBudget(double audioSeconds, TranscriptionProvider provider = TranscriptionProvider::Gemini);
    static constexpr double blipHoldThreshold = 0.8;
    static constexpr double emptyTranscriptSNRThreshold = 8;
    static constexpr double discardSNRThreshold = 6;
    static constexpr double recordingWarnSeconds = 540;
    static constexpr double recordingCapSeconds = 600;
    static constexpr double cancelKeepThreshold = 10;
    static QString coachTip() { return QCoreApplication::translate("Jot", "Hold to talk · tap Space while holding for hands-free"); }

signals:
    void stateChanged(const jot::DictationState &state, const jot::DictationState &previous);
    void detachedSessionEnded(const jot::DictationState &outcome, jot::TranscriptionProvider provider);
    void micLevelChanged(float level);
    void micStatusChanged(const QString &status);
    void captureStopped();
    void coachingHintChanged(const QString &hint);

private:
    struct Session {
        QUuid id;
        QString folder;
        QDateTime startedAt;
        DictationContext context;
        SessionMeta meta;
        float peakLevel = 1.0f;
        double releaseTailSeconds = 0.0;
        double spokenSeconds() const { return std::max(0.0, meta.audioDurationSeconds.value_or(0.0) - releaseTailSeconds); }
    };

    struct DetachedJob {
        Session session;
        QPointer<LiveTranscriber> live;
        CancelToken token;
        QPointer<QTimer> budgetTimer;
        NoiseFloorEstimator noiseFloor;
        bool noiseHandlingActive = false;
    };

    struct PendingInsert {
        TranscriptionResult outcome;
        qint64 startedAtMs = 0;
    };

    bool beginSession();
    void detachCurrentSession();
    void startCapture(const QUuid &sessionID);
    void finalizeSession(int tailMs = releaseTailMs);
    void completeFinalize(const QUuid &sessionID, const AudioCaptureResult &result, const QDateTime &releasedAt);
    void completeTranscription(const QUuid &sessionID, const TranscriptionResult &outcome, qint64 startedAtMs);
    bool canInsertNow() const;
    void flushInsertions();
    void failTranscription(const QUuid &sessionID, const TranscriptionError &error);
    void cancelSession(const QString &hint);
    void completeCancel(const Session &cancelled, std::optional<double> duration, bool afterRecording);
    void handleShortTap();
    void handleAccidentalChord();
    void handleWriteFailure();
    void handleEngineDeath(const QString &message);
    void discardSessionArtifacts(const QUuid &sessionID);
    void setSession(std::optional<Session> s);
    bool isCurrent(const QUuid &id) const { return m_session && m_session->id == id; }
    Session *sessionFor(const QUuid &id);
    void endSession(const QUuid &id, const DictationEvent &event,
                    std::optional<SilenceReason> silence = std::nullopt, bool discard = false);
    void stopCapTimers();
    void startCapTimers();
    void stopMicStatusTimers();
    void setMicStatus(const QString &status);
    void setHint(const QString &h);
    bool apply(const DictationEvent &event);
    void updateMeta(const QUuid &id, const std::function<void(SessionMeta &)> &mutate);
    void updateMeta(const std::function<void(SessionMeta &)> &mutate);

    DictationState m_state;
    float m_micLevel = 0;
    bool m_micLive = false;
    QString m_micStatus;
    QString m_lastResult;
    QString m_coachingHint;
    SilenceReason m_lastSilenceReason = SilenceReason::NoSpeech;
    TranscriptionProvider m_lastProvider = TranscriptionProvider::Gemini;

    std::optional<Session> m_session;
    QPointer<AudioCapture> m_capture;
    QPointer<AudioCapture> m_stoppingCapture;
    QPointer<LiveTranscriber> m_live;
    struct SinkHolder {
        QMutex lock;
        LiveStream *target = nullptr;
        void push(const QByteArray &pcm);
    };
    std::shared_ptr<SinkHolder> m_sinkHolder;
    bool m_liveActiveForSession = false;
    QString m_lastInterim;
    NoiseFloorEstimator m_noiseFloor;
    bool m_noiseHandlingActive = false;
    bool m_pendingLockIn = false;
    bool m_finalizing = false;              // capture stop in progress
    std::function<void(const AudioCaptureResult &)> m_onFinalized; // cancel waiting on finalize
    CancelToken m_inFlight;
    QTimer m_capWarn;
    QTimer m_capStop;
    QTimer m_micWakeTimer;
    QTimer m_micSilentTimer;
    QTimer m_budget;
    QUuid m_budgetSession;
    QHash<QUuid, DetachedJob> m_detached;
    QList<QUuid> m_order;
    QHash<QUuid, PendingInsert> m_readyToInsert;
    QTimer m_insertCooldown;
    bool m_insertingNow = false;
};

} // namespace jot
