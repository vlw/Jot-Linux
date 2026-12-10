// Port of Jot (Apache-2.0, Copyright 2026 Google LLC) to Linux/Qt.
// LiveProtocol + PCMRing + LiveTranscriptionSession + LiveTranscriber + LiveStats.
#pragma once

#include "../core/Types.h"
#include "Cancel.h"
#include <QByteArray>
#include <QMutex>
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <QWebSocket>
#include <functional>
#include <optional>

namespace jot {

struct LiveSetup {
    QString model = QStringLiteral("gemini-3.5-transcribe-live");
    bool smart = true;
    QStringList customVocabulary;
};

struct LiveEvent {
    enum class Kind { SetupComplete, Partial, Final, ActivityEnded, GoAway, Failed };
    Kind kind;
    QString text;
    bool operator==(const LiveEvent &) const = default;
};

struct LiveOutcome {
    enum class Kind { Completed, NoSpeech, Unusable };
    Kind kind = Kind::Unusable;
    QString text;
    QString reason;
    static LiveOutcome completed(QString t) { return {Kind::Completed, std::move(t), {}}; }
    static LiveOutcome noSpeech() { return {Kind::NoSpeech, {}, {}}; }
    static LiveOutcome unusable(QString why) { return {Kind::Unusable, {}, std::move(why)}; }
};

/// Bounded audio queue between the capture thread and the socket. Overflow drops
/// the OLDEST audio and is recorded, which makes the live result unusable.
class PCMRing {
public:
    static constexpr int bytesPerSecond = 32000;
    explicit PCMRing(double seconds = 8.0) : m_capacity(std::max(bytesPerSecond, int(seconds * bytesPerSecond))) {}
    void append(const QByteArray &chunk);
    QList<QByteArray> drain();
    void markAccepted(qint64 n) { QMutexLocker l(&m_lock); m_accepted += n; }
    qint64 acceptedBytes() const { QMutexLocker l(&m_lock); return m_accepted; }
    bool didDrop() const { QMutexLocker l(&m_lock); return m_dropped > 0; }
    int droppedChunks() const { QMutexLocker l(&m_lock); return m_droppedChunks; }

private:
    mutable QMutex m_lock;
    int m_capacity;
    QList<QByteArray> m_chunks;
    int m_queued = 0;
    qint64 m_accepted = 0;
    qint64 m_dropped = 0;
    int m_droppedChunks = 0;
};

class LiveStats {
public:
    enum class Fallback { NeverOpened, DroppedMidSession, Truncated, NoFinal };
    static constexpr int failureLimit = 3;
    static constexpr double retryAfter = 10 * 60;
    explicit LiveStats(QString prefix = {}) : m_prefix(std::move(prefix)) {}
    void recordSuccess();
    void recordFallback(Fallback reason);
    int attempts() const;
    int successes() const;
    int consecutiveFailures() const;
    bool shouldStopTrying() const;
    void clearStreak();
    QString summary() const;
    static Fallback classify(const QString &why);

private:
    QString key(const QString &name) const { return m_prefix + name; }
    QString m_prefix;
};

/// Common interface for Gemini Live and ElevenLabs Scribe v3 Live streaming sessions.
class LiveStream : public QObject {
    Q_OBJECT
public:
    using QObject::QObject;
    ~LiveStream() override = default;

    /// Thread-safe: called from the capture thread.
    virtual void enqueue(const QByteArray &pcm) = 0;
    virtual void begin(std::function<void(bool ok, QString why)> cb, double setupTimeout = 5.0) = 0;
    virtual void finish(double deadline, std::function<void(LiveOutcome)> cb) = 0;
    virtual void abort() = 0;
    virtual qint64 acceptedBytes() const = 0;

signals:
    void partial(const QString &text);
};

class LiveSession : public LiveStream {
    Q_OBJECT
public:
    LiveSession(const QString &apiKey, LiveSetup setup, double ringSeconds = 8.0, QObject *parent = nullptr);
    ~LiveSession() override;

    /// Thread-safe: called from the capture thread.
    void enqueue(const QByteArray &pcm) override;

    /// Opens the socket, sends setup, waits (bounded) for setupComplete.
    void begin(std::function<void(bool ok, QString why)> cb, double setupTimeout = 5.0) override;

    /// Ends activity and waits for ACTIVITY_END confirming the final transcript.
    void finish(double deadline, std::function<void(LiveOutcome)> cb) override;
    void abort() override;

    qint64 acceptedBytes() const override { return m_ring.acceptedBytes(); }
    bool didSetup() const { return m_didSetup; }

    static std::optional<LiveEvent> decodeFrame(const QByteArray &data);
    static inline const QString setupIncompleteReason = QStringLiteral("setup never completed");
    static inline const QString cancelledReason = QStringLiteral("cancelled");
    static QString endpoint();

private slots:
    void pump();

private:
    void onText(const QString &message);
    void recordFailure(const QString &why);
    void close();
    void sendJson(const QByteArray &json);
    void completeFinish();

    QString m_apiKey;
    LiveSetup m_setup;
    PCMRing m_ring;
    QWebSocket m_socket;
    QTimer m_setupTimer;
    std::function<void(bool, QString)> m_beginCb;
    std::function<void(LiveOutcome)> m_finishCb;
    QTimer m_finalTimer;
    QStringList m_finals;
    QString m_failure;
    bool m_didSetup = false;
    bool m_streaming = false;
    bool m_endRequested = false;
    bool m_activityEndFlushed = false;
    bool m_serverEndedActivity = false;
    bool m_closed = false;
};

/// LiveTranscriber: stats, the byte reconciliation, and the shared finishing stage.
class LiveTranscriber : public QObject {
    Q_OBJECT
public:
    struct FinishOutcome {
        enum class Kind { Completed, NoSpeech, Fallback };
        Kind kind = Kind::Fallback;
        std::optional<TranscriptionResult> result;
    };

    /// Nil when live is not applicable for these options (provider, legacy, back-off, no key).
    static LiveTranscriber *create(const DictationContext &context, double ringSeconds = 8.0, QObject *parent = nullptr);

    void enqueue(const QByteArray &pcm) { m_session->enqueue(pcm); }
    void begin(std::function<void(bool)> cb);
    void finish(double deadline, qint64 framesWritten, const QString &audioPath, std::optional<double> audioDuration,
                CancelToken token, std::function<void(FinishOutcome)> cb);
    void abort() { m_session->abort(); }
    LiveStream *session() const { return m_session; }

private:
    LiveTranscriber(LiveStream *session, DictationContext context, QString modelID,
                    FormattingPolicy policy, LiveStats stats, QObject *parent);
    LiveStream *m_session;
    DictationContext m_context;
    QString m_modelID;
    FormattingPolicy m_policy;
    LiveStats m_stats;
};

} // namespace jot
