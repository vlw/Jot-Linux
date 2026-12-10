// ElevenLabs Scribe v3 batch & realtime (Live) transcription client for Jot Linux.
#pragma once

#include "../core/Types.h"
#include "Cancel.h"
#include "LiveSession.h"
#include <QByteArray>
#include <QObject>
#include <QStringList>
#include <QTimer>
#include <QUrl>
#include <QWebSocket>
#include <functional>
#include <optional>

namespace jot {

struct ElevenLabsSubscription {
    int remaining = 0;
    int limit = 0;
    bool canExtend = false;
};

struct ElevenLabsKeyValidation {
    std::optional<int> remainingCredits;
    std::optional<int> creditLimit;
};

struct ElevenLabsLiveEvent {
    enum class Kind { SessionStarted, Partial, Committed, Failed };
    Kind kind;
    QString text;
    bool operator==(const ElevenLabsLiveEvent &) const = default;
};

/// Batch HTTP client & protocol helpers for ElevenLabs Scribe v3.
class ElevenLabsClient : public QObject {
    Q_OBJECT
public:
    static constexpr const char *batchModel = "scribe_v3";
    static constexpr const char *liveModel = "scribe_v3_live";

    using RawCallback = std::function<void(const QString &text, const QByteArray &flac, const TranscriptionError &err)>;
    using ValidateCallback = std::function<void(const ElevenLabsKeyValidation &info, const TranscriptionError &err)>;

    static ElevenLabsClient &instance();

    /// Transcribes WAV audio via /v1/speech-to-text, returning both raw text and encoded FLAC
    /// so optional Google audio-aware cleanup never encodes the file twice.
    void transcribeRaw(const QString &audioPath, double duration, bool noVerbatim, CancelToken token, RawCallback cb);

    /// Validates an ElevenLabs key (including scoped speech_to_text-only keys) and
    /// optionally checks /v1/user/subscription for exhausted credits (0 credits spent).
    void validateKey(const QString &key, ValidateCallback cb);

    // Pure protocol helpers (unit-tested)
    static QStringList sanitizeKeyterms(const QStringList &terms, int maxCount = 1000);
    static QUrl liveEndpointUrl(bool noVerbatim, const QStringList &keyterms = {});
    static std::optional<ElevenLabsLiveEvent> decodeLiveFrame(const QByteArray &data);
    static std::optional<ElevenLabsSubscription> parseSubscription(const QByteArray &data);
    static TranscriptionError mapHttpStatus(int status, const QByteArray &data);
    static bool isQuotaExceeded(const QByteArray &data);

private:
    ElevenLabsClient() = default;
    void postAudio(const QString &key, const QByteArray &flac, const QStringList &keyterms,
                   bool noVerbatim, double deadline, CancelToken token,
                   std::function<void(QByteArray, TranscriptionError)> cb);
};

/// One ElevenLabs Scribe v3 Live streaming session over one WebSocket.
class ElevenLabsLiveSession : public LiveStream {
    Q_OBJECT
public:
    ElevenLabsLiveSession(const QString &apiKey, bool noVerbatim, const QStringList &keyterms,
                          double ringSeconds = 8.0, QObject *parent = nullptr);
    ~ElevenLabsLiveSession() override;

    void enqueue(const QByteArray &pcm) override;
    void begin(std::function<void(bool ok, QString why)> cb, double setupTimeout = 5.0) override;
    void finish(double deadline, std::function<void(LiveOutcome)> cb) override;
    void abort() override;
    qint64 acceptedBytes() const override { return m_ring.acceptedBytes(); }

private slots:
    void pump();

private:
    void onText(const QString &message);
    void recordFailure(const QString &why);
    void close();
    void sendJson(const QByteArray &json);
    void completeFinish();

    QString m_apiKey;
    QUrl m_url;
    PCMRing m_ring;
    QWebSocket m_socket;
    QTimer m_setupTimer;
    QTimer m_finalTimer;
    std::function<void(bool, QString)> m_beginCb;
    std::function<void(LiveOutcome)> m_finishCb;
    QStringList m_committed;
    QString m_failure;
    bool m_didSetup = false;
    bool m_streaming = false;
    bool m_endRequested = false;
    bool m_commitFlushed = false;
    bool m_finalCommitted = false;
    bool m_closed = false;
};

} // namespace jot
