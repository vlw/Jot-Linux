// Port of Jot (Apache-2.0, Copyright 2026 Google LLC) to Linux/Qt.
#include "LiveSession.h"
#include "ElevenLabs.h"
#include "GeminiClient.h"
#include "TranscriptionService.h"
#include "../core/DictionaryStore.h"
#include "../core/SecretStore.h"
#include "../core/Settings.h"
#include "../core/TextPipeline.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QLoggingCategory>
#include <QNetworkRequest>

Q_DECLARE_LOGGING_CATEGORY(lcTranscription)

namespace jot {

// ================================================================ PCMRing

void PCMRing::append(const QByteArray &chunk)
{
    if (chunk.isEmpty()) return;
    QMutexLocker l(&m_lock);
    m_chunks << chunk;
    m_queued += int(chunk.size());
    while (m_queued > m_capacity && !m_chunks.isEmpty()) {
        const QByteArray evicted = m_chunks.takeFirst();
        m_queued -= int(evicted.size());
        m_dropped += evicted.size();
        ++m_droppedChunks;
    }
}

QList<QByteArray> PCMRing::drain()
{
    QMutexLocker l(&m_lock);
    QList<QByteArray> out;
    out.swap(m_chunks);
    m_queued = 0;
    return out;
}

// ================================================================ LiveStats

static QString fallbackKey(LiveStats::Fallback f)
{
    switch (f) {
    case LiveStats::Fallback::NeverOpened: return "neverOpened";
    case LiveStats::Fallback::DroppedMidSession: return "droppedMidSession";
    case LiveStats::Fallback::Truncated: return "truncated";
    case LiveStats::Fallback::NoFinal: return "noFinal";
    }
    return "noFinal";
}

void LiveStats::recordSuccess()
{
    auto &s = Settings::instance();
    s.set(key("liveAttempts"), attempts() + 1);
    s.set(key("liveSuccesses"), successes() + 1);
    s.set(key("liveConsecutiveFailures"), 0);
}

void LiveStats::recordFallback(Fallback reason)
{
    auto &s = Settings::instance();
    s.set(key("liveAttempts"), attempts() + 1);
    const QString k = key("liveFallback_" + fallbackKey(reason));
    s.set(k, s.value(k, 0).toInt() + 1);
    s.set(key("liveConsecutiveFailures"), consecutiveFailures() + 1);
    s.set(key("liveLastFailureAt"), double(QDateTime::currentSecsSinceEpoch()));
}

int LiveStats::attempts() const { return Settings::instance().value(key("liveAttempts"), 0).toInt(); }
int LiveStats::successes() const { return Settings::instance().value(key("liveSuccesses"), 0).toInt(); }
int LiveStats::consecutiveFailures() const { return Settings::instance().value(key("liveConsecutiveFailures"), 0).toInt(); }
void LiveStats::clearStreak() { Settings::instance().set(key("liveConsecutiveFailures"), 0); }

bool LiveStats::shouldStopTrying() const
{
    if (consecutiveFailures() < failureLimit) return false;
    const double last = Settings::instance().value(key("liveLastFailureAt"), 0.0).toDouble();
    return double(QDateTime::currentSecsSinceEpoch()) - last < retryAfter;
}

LiveStats::Fallback LiveStats::classify(const QString &why)
{
    const QString l = why.toLower();
    if (l.contains("truncated") || l.contains("dropped")) return Fallback::Truncated;
    if (l.contains("setup") || l.contains("connect") || l.contains("refused")) return Fallback::NeverOpened;
    if (l.contains(QString("no final")) || l.contains("empty")) return Fallback::NoFinal;
    return Fallback::DroppedMidSession;
}

QString LiveStats::summary() const
{
    const int a = attempts();
    if (a <= 0) return {};
    const int s = successes();
    const int percent = int(std::lround(double(s) / double(a) * 100));
    QString line = QCoreApplication::translate("Jot", "Used live for %1 of the last %2 dictations (%3%).").arg(s).arg(a).arg(percent);
    if (s < a) {
        Fallback worst = Fallback::NeverOpened;
        int worstCount = 0;
        for (auto f : {Fallback::NeverOpened, Fallback::DroppedMidSession, Fallback::Truncated, Fallback::NoFinal}) {
            const int c = Settings::instance().value(key("liveFallback_" + fallbackKey(f)), 0).toInt();
            if (c > worstCount) { worst = f; worstCount = c; }
        }
        if (worstCount > 0) {
            const QMap<Fallback, QString> phrases = {
                {Fallback::NeverOpened, QCoreApplication::translate("Jot", "the connection could not be opened")},
                {Fallback::DroppedMidSession, QCoreApplication::translate("Jot", "the connection dropped mid-sentence")},
                {Fallback::Truncated, QCoreApplication::translate("Jot", "audio arrived faster than it could be sent")},
                {Fallback::NoFinal, QCoreApplication::translate("Jot", "the transcript did not arrive in time")},
            };
            line += QCoreApplication::translate("Jot", " Most fell back because %1.").arg(phrases.value(worst));
        }
    }
    return line;
}

// ================================================================ Protocol

static QByteArray setupFrame(const LiveSetup &setup)
{
    QJsonObject transcription{{"mode", setup.smart ? "SMART" : "VERBATIM"}};
    if (!setup.customVocabulary.isEmpty()) transcription["customVocabulary"] = QJsonArray::fromStringList(setup.customVocabulary);
    QJsonObject frame{{"setup", QJsonObject{
        {"model", "models/" + setup.model},
        {"generationConfig", QJsonObject{{"responseModalities", QJsonArray{"TEXT"}}}},
        {"inputAudioTranscription", transcription},
        {"realtimeInputConfig", QJsonObject{{"automaticActivityDetection", QJsonObject{{"disabled", true}}}}},
    }}};
    return QJsonDocument(frame).toJson(QJsonDocument::Compact);
}

static QByteArray audioFrame(const QByteArray &pcm)
{
    QJsonObject frame{{"realtimeInput", QJsonObject{{"audio", QJsonObject{
        {"data", QString::fromLatin1(pcm.toBase64())}, {"mimeType", "audio/pcm;rate=16000"}}}}}};
    return QJsonDocument(frame).toJson(QJsonDocument::Compact);
}

static QByteArray activityFrame(const char *name)
{
    return QJsonDocument(QJsonObject{{"realtimeInput", QJsonObject{{name, QJsonObject{}}}}}).toJson(QJsonDocument::Compact);
}

QString LiveSession::endpoint()
{
    return QStringLiteral("wss://generativelanguage.googleapis.com/ws/google.ai.generativelanguage.v1beta.GenerativeService.BidiGenerateContent");
}

// ================================================================ Session

LiveSession::LiveSession(const QString &apiKey, LiveSetup setup, double ringSeconds, QObject *parent)
    : LiveStream(parent)
    , m_apiKey(apiKey)
    , m_setup(std::move(setup))
    , m_ring(ringSeconds)
{
    m_setupTimer.setSingleShot(true);
    m_finalTimer.setSingleShot(true);
    connect(&m_socket, &QWebSocket::textMessageReceived, this, &LiveSession::onText);
    connect(&m_socket, &QWebSocket::binaryMessageReceived, this, [this](const QByteArray &b) { onText(QString::fromUtf8(b)); });
    connect(&m_socket, &QWebSocket::connected, this, [this] {
        if (m_closed) return;
        sendJson(setupFrame(m_setup));
    });
    connect(&m_socket, &QWebSocket::disconnected, this, [this] {
        if (m_closed) return;
        const QString why = QString("receive failed: socket closed (") + m_socket.closeReason() + ")";
        if (!m_didSetup && m_beginCb) {
            m_setupTimer.stop();
            auto cb = std::exchange(m_beginCb, nullptr);
            cb(false, QString("connect failed: ") + m_socket.closeReason());
            return;
        }
        recordFailure(why);
        if (m_finishCb) completeFinish();
    });
    connect(&m_socket, &QWebSocket::errorOccurred, this, [this](QAbstractSocket::SocketError) {
        if (m_closed) return;
        if (!m_didSetup && m_beginCb) {
            m_setupTimer.stop();
            auto cb = std::exchange(m_beginCb, nullptr);
            cb(false, QString("connect failed: ") + m_socket.errorString());
            return;
        }
        recordFailure(QString("receive failed: ") + m_socket.errorString());
        if (m_finishCb) completeFinish();
    });
    connect(&m_setupTimer, &QTimer::timeout, this, [this] {
        if (m_beginCb) {
            auto cb = std::exchange(m_beginCb, nullptr);
            cb(false, QString("setup timed out"));
        }
    });
    connect(&m_finalTimer, &QTimer::timeout, this, [this] { if (m_finishCb) completeFinish(); });
}

LiveSession::~LiveSession() { close(); }

void LiveSession::enqueue(const QByteArray &pcm)
{
    m_ring.append(pcm);
    QMetaObject::invokeMethod(this, "pump", Qt::QueuedConnection);
}

void LiveSession::sendJson(const QByteArray &json)
{
    m_socket.sendTextMessage(QString::fromUtf8(json));
}

void LiveSession::begin(std::function<void(bool, QString)> cb, double setupTimeout)
{
    if (m_closed) { cb(false, "aborted"); return; }
    m_beginCb = std::move(cb);
    QNetworkRequest req{QUrl(endpoint())};
    req.setRawHeader("x-goog-api-key", m_apiKey.toUtf8());
    m_setupTimer.start(int(setupTimeout * 1000));
    m_socket.open(req);
}

std::optional<LiveEvent> LiveSession::decodeFrame(const QByteArray &data)
{
    const QJsonDocument doc = QJsonDocument::fromJson(data);
    if (!doc.isObject()) return std::nullopt;
    const QJsonObject root = doc.object();

    if (root.contains("setupComplete") || root.contains("setup_complete"))
        return LiveEvent{LiveEvent::Kind::SetupComplete, {}};
    if (root.contains("error")) {
        const QString why = root.value("error").toObject().value("message").toString("unknown live error");
        return LiveEvent{LiveEvent::Kind::Failed, why};
    }
    QJsonObject content = root.value("serverContent").toObject();
    if (content.isEmpty()) content = root.value("server_content").toObject();
    if (!content.isEmpty()) {
        if (content.contains("goAway") || content.contains("go_away"))
            return LiveEvent{LiveEvent::Kind::GoAway, {}};
        auto textOf = [&](const char *camel, const char *snake) -> QString {
            QJsonObject node = content.value(camel).toObject();
            if (node.isEmpty()) node = content.value(snake).toObject();
            return node.value("text").toString();
        };
        const QString interim = textOf("interimInputTranscription", "interim_input_transcription");
        if (!interim.isEmpty()) return LiveEvent{LiveEvent::Kind::Partial, interim};
        const QString finalText = textOf("inputTranscription", "input_transcription");
        if (!finalText.isEmpty()) return LiveEvent{LiveEvent::Kind::Final, finalText};
    }
    QJsonObject activity = root.value("voiceActivity").toObject();
    if (activity.isEmpty()) activity = root.value("voice_activity").toObject();
    if (activity.value("type").toString() == "ACTIVITY_END")
        return LiveEvent{LiveEvent::Kind::ActivityEnded, {}};
    if (root.contains("goAway") || root.contains("go_away"))
        return LiveEvent{LiveEvent::Kind::GoAway, {}};
    return std::nullopt;
}

void LiveSession::onText(const QString &message)
{
    if (m_closed) return;
    const auto ev = decodeFrame(message.toUtf8());
    if (!ev) return;

    switch (ev->kind) {
    case LiveEvent::Kind::SetupComplete:
        if (m_didSetup) return;
        m_didSetup = true;
        m_setupTimer.stop();
        sendJson(activityFrame("activityStart"));
        m_streaming = true;
        if (m_beginCb) {
            auto cb = std::exchange(m_beginCb, nullptr);
            cb(true, {});
        }
        pump();
        return;
    case LiveEvent::Kind::Failed:
        if (!m_didSetup && m_beginCb) {
            m_setupTimer.stop();
            auto cb = std::exchange(m_beginCb, nullptr);
            cb(false, QString("refused: ") + ev->text);
            return;
        }
        recordFailure(ev->text);
        if (m_finishCb) completeFinish();
        return;
    case LiveEvent::Kind::GoAway:
        recordFailure(QString("server sent goAway"));
        if (m_finishCb) completeFinish();
        return;
    case LiveEvent::Kind::Partial:
        emit partial(ev->text);
        return;
    case LiveEvent::Kind::Final:
        m_finals << ev->text;
        return;
    case LiveEvent::Kind::ActivityEnded:
        // Server can end a long turn (~4 min) on its own; without our activityEnd,
        // the remaining audio was ignored — close immediately and fall back to upload.
        if (!m_endRequested) {
            qCWarning(lcTranscription) << "live: server ended the turn before the dictation ended";
            recordFailure(QString("server ended the turn early — text is truncated"));
            if (m_finishCb) completeFinish();
            else close();
            return;
        }
        m_serverEndedActivity = true;
        if (m_finishCb && m_activityEndFlushed) completeFinish();
        return;
    }
}

void LiveSession::pump()
{
    if (m_closed || !m_streaming || m_activityEndFlushed) return;
    // Drain the ring FIRST: this keeps activityEnd behind the audio it must not overtake.
    for (const QByteArray &chunk : m_ring.drain()) {
        if (m_socket.state() != QAbstractSocket::ConnectedState) {
            recordFailure(QString("send failed: socket not connected"));
            return;
        }
        sendJson(audioFrame(chunk));
        m_ring.markAccepted(chunk.size());
    }
    if (m_endRequested) {
        sendJson(activityFrame("activityEnd"));
        m_socket.flush();
        m_activityEndFlushed = true;
    }
}

void LiveSession::finish(double deadline, std::function<void(LiveOutcome)> cb)
{
    if (!m_didSetup) { close(); cb(LiveOutcome::unusable(setupIncompleteReason)); return; }
    if (!m_failure.isEmpty()) { close(); cb(LiveOutcome::unusable(m_failure)); return; }
    m_finishCb = std::move(cb);
    m_endRequested = true;
    pump();
    if (!m_failure.isEmpty() || m_serverEndedActivity) { completeFinish(); return; }
    m_finalTimer.start(int(deadline * 1000));
}

void LiveSession::completeFinish()
{
    m_finalTimer.stop();
    auto cb = std::exchange(m_finishCb, nullptr);
    if (!cb) return;
    const bool wasClosed = m_closed;
    close();
    if (wasClosed) { cb(LiveOutcome::unusable(cancelledReason)); return; }
    if (!m_failure.isEmpty()) { cb(LiveOutcome::unusable(m_failure)); return; }
    if (m_ring.didDrop()) {
        cb(LiveOutcome::unusable(QString("dropped %1 chunks — stream is truncated").arg(m_ring.droppedChunks())));
        return;
    }
    // Wait for ACTIVITY_END, never just a mid-stream final: a long turn emits finals mid-stream.
    if (!m_serverEndedActivity) {
        cb(LiveOutcome::unusable(m_finals.isEmpty()
                                     ? QString("no final transcript before deadline")
                                     : QString("end of turn not confirmed before deadline — text may be truncated")));
        return;
    }
    if (m_finals.isEmpty()) { cb(LiveOutcome::noSpeech()); return; }
    const QString joined = m_finals.join(' ').trimmed();
    if (joined.isEmpty()) { cb(LiveOutcome::unusable(QString("final transcript was empty"))); return; }
    cb(LiveOutcome::completed(joined));
}

void LiveSession::recordFailure(const QString &why)
{
    if (m_failure.isEmpty()) m_failure = why;
}

void LiveSession::abort()
{
    const bool hadFinish = bool(m_finishCb);
    close();
    if (m_beginCb) {
        auto cb = std::exchange(m_beginCb, nullptr);
        cb(false, "aborted");
    }
    if (hadFinish) {
        auto cb = std::exchange(m_finishCb, nullptr);
        cb(LiveOutcome::unusable(cancelledReason));
    }
}

void LiveSession::close()
{
    if (m_closed) return;
    m_closed = true;
    m_setupTimer.stop();
    m_finalTimer.stop();
    m_socket.abort();
}

// ================================================================ Transcriber

LiveTranscriber::LiveTranscriber(LiveStream *session, DictationContext context, QString modelID,
                                 FormattingPolicy policy, LiveStats stats, QObject *parent)
    : QObject(parent)
    , m_session(session)
    , m_context(std::move(context))
    , m_modelID(std::move(modelID))
    , m_policy(policy)
    , m_stats(std::move(stats))
{
    m_session->setParent(this);
}

LiveTranscriber *LiveTranscriber::create(const DictationContext &context, double ringSeconds, QObject *parent)
{
    const TranscriptionOptions options = context.options.value_or(Settings::instance().transcriptionOptions());
    DictationContext ctx = context;
    ctx.options = options;

    if (options.provider == TranscriptionProvider::Gemini) {
        if (!options.live || options.legacy) return nullptr;
        LiveStats stats;
        if (stats.shouldStopTrying()) {
            qCInfo(lcTranscription) << "Gemini live disabled for now after" << stats.consecutiveFailures()
                                    << QString("consecutive failures — uploading instead");
            return nullptr;
        }
        const QString key = SecretStore::instance().geminiKey();
        if (key.isEmpty()) return nullptr;
        LiveSetup setup;
        setup.smart = options.formatting.mode() == TranscriptionMode::Smart;
        setup.customVocabulary = DictionaryStore::instance().vocabulary();
        auto *session = new LiveSession(key, setup, ringSeconds);
        const QString modelID = "gemini-3.5-transcribe-live/" + modeKey(options.formatting.mode());
        return new LiveTranscriber(session, std::move(ctx), modelID, options.formatting, std::move(stats), parent);
    }

    if (options.provider == TranscriptionProvider::ElevenLabs) {
        if (!options.elevenLabsLive) return nullptr;
        LiveStats stats(QStringLiteral("elevenLabs_"));
        if (stats.shouldStopTrying()) {
            qCInfo(lcTranscription) << "ElevenLabs live disabled for now after" << stats.consecutiveFailures()
                                    << QString("consecutive failures — uploading instead");
            return nullptr;
        }
        const QString key = SecretStore::instance().elevenLabsKey();
        if (key.isEmpty()) return nullptr;
        const bool runCleanup = options.elevenLabsCleanupPass && !SecretStore::instance().geminiKey().isEmpty();
        const QStringList terms = DictionaryStore::instance().sanitizedVocabulary();
        auto *session = new ElevenLabsLiveSession(key, !runCleanup, terms, ringSeconds);
        const QString modelID = QStringLiteral("elevenlabs/") + ElevenLabsClient::liveModel;
        FormattingPolicy policy = options.formatting;
        policy.nativeSmart = false;
        policy.cleanupPass = runCleanup;
        return new LiveTranscriber(session, std::move(ctx), modelID, policy, std::move(stats), parent);
    }

    return nullptr;
}

void LiveTranscriber::begin(std::function<void(bool)> cb)
{
    m_session->begin([this, cb](bool ok, const QString &why) {
        if (!ok) {
            // Our own teardown is not a live-mode failure.
            if (why != "aborted") m_stats.recordFallback(LiveStats::Fallback::NeverOpened);
            qCInfo(lcTranscription) << "live session did not open (" << why << ")";
        }
        cb(ok);
    });
}

void LiveTranscriber::finish(double deadline, qint64 framesWritten, const QString &audioPath,
                             std::optional<double> audioDuration, CancelToken token,
                             std::function<void(FinishOutcome)> cb)
{
    QPointer<LiveTranscriber> self(this);
    m_session->finish(deadline, [self, framesWritten, audioPath, audioDuration, token, cb](LiveOutcome outcome) {
        if (!self) { cb({FinishOutcome::Kind::Fallback, std::nullopt}); return; }
        if (outcome.kind == LiveOutcome::Kind::Unusable) {
            qCInfo(lcTranscription) << "live session unusable, falling back to upload:" << outcome.reason;
            if (outcome.reason != LiveSession::setupIncompleteReason && outcome.reason != LiveSession::cancelledReason)
                self->m_stats.recordFallback(LiveStats::classify(outcome.reason));
            cb({FinishOutcome::Kind::Fallback, std::nullopt});
            return;
        }
        // The reconciliation: the only check that sees missing audio.
        const qint64 expected = framesWritten * 2;
        const qint64 accepted = self->m_session->acceptedBytes();
        if (accepted != expected) {
            qCInfo(lcTranscription) << "live byte mismatch: socket took" << accepted << "of" << expected << "— uploading instead";
            self->m_stats.recordFallback(LiveStats::Fallback::Truncated);
            cb({FinishOutcome::Kind::Fallback, std::nullopt});
            return;
        }
        self->m_stats.recordSuccess();
        if (outcome.kind == LiveOutcome::Kind::NoSpeech) {
            cb({FinishOutcome::Kind::NoSpeech, std::nullopt});
            return;
        }
        const auto options = *self->m_context.options;
        QByteArray flacAudio;
        if (self->m_policy.cleanupPass && !audioPath.isEmpty()) {
            QString flacErr;
            flacAudio = encodeFLACFromWav(audioPath, &flacErr);
            if (flacAudio.isEmpty())
                qCInfo(lcTranscription) << "live cleanup without audio: FLAC encode failed (" << flacErr << ")";
        }
        TranscriptionService::instance().finishTranscript(
            outcome.text, self->m_context, self->m_modelID,
            self->m_policy, options.geminiConfig, flacAudio, audioDuration, token ? token : makeToken(),
            [cb](TranscriptionResult r) { cb({FinishOutcome::Kind::Completed, std::move(r)}); });
    });
}

} // namespace jot
