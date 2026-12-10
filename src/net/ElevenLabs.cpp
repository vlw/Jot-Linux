// ElevenLabs Scribe v3 batch & realtime (Live) transcription client for Jot Linux.
#include "ElevenLabs.h"
#include "GeminiClient.h"
#include "../core/DictionaryStore.h"
#include "../core/SecretStore.h"
#include "../core/TextPipeline.h"

#include <QHttpMultiPart>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QUrlQuery>

Q_DECLARE_LOGGING_CATEGORY(lcTranscription)

namespace jot {

namespace {
const char *kBatchEndpoint = "https://api.elevenlabs.io/v1/speech-to-text";
const char *kSubscriptionEndpoint = "https://api.elevenlabs.io/v1/user/subscription";
const char *kLiveEndpoint = "wss://api.elevenlabs.io/v1/speech-to-text/realtime";

QHttpPart textPart(const QString &name, const QString &value)
{
    QHttpPart part;
    part.setHeader(QNetworkRequest::ContentDispositionHeader,
                   QStringLiteral("form-data; name=\"%1\"").arg(name));
    part.setBody(value.toUtf8());
    return part;
}

QByteArray audioChunkFrame(const QByteArray &pcm, bool commit)
{
    QJsonObject frame{
        {"message_type", "input_audio_chunk"},
        {"audio_base_64", QString::fromLatin1(pcm.toBase64())},
        {"commit", commit},
        {"sample_rate", 16000},
    };
    return QJsonDocument(frame).toJson(QJsonDocument::Compact);
}

TranscriptionError mapTransportError(QNetworkReply::NetworkError e)
{
    switch (e) {
    case QNetworkReply::HostNotFoundError:
    case QNetworkReply::TemporaryNetworkFailureError:
    case QNetworkReply::NetworkSessionFailedError:
    case QNetworkReply::UnknownNetworkError:
        return TranscriptionError::make(TranscriptionErrorKind::Offline);
    case QNetworkReply::TimeoutError:
        return TranscriptionError::make(TranscriptionErrorKind::Timeout);
    default:
        return TranscriptionError::make(TranscriptionErrorKind::Network,
                                        QString("ElevenLabs connection failed (%1)").arg(int(e)));
    }
}
} // namespace

// ================================================================ Pure helpers

ElevenLabsClient &ElevenLabsClient::instance()
{
    static ElevenLabsClient c;
    return c;
}

QStringList ElevenLabsClient::sanitizeKeyterms(const QStringList &terms, int maxCount)
{
    QStringList out;
    out.reserve(std::min<qsizetype>(terms.size(), maxCount));
    for (QString t : terms) {
        t.replace('\r', ' ').replace('\n', ' ');
        t = t.trimmed();
        if (t.isEmpty() || t.size() > 50) continue;
        if (t.split(QRegularExpression("\\s+"), Qt::SkipEmptyParts).size() > 5) continue;
        out << t;
        if (out.size() >= maxCount) break;
    }
    return out;
}

QUrl ElevenLabsClient::liveEndpointUrl(bool noVerbatim, const QStringList &keyterms)
{
    QUrl url(QString::fromLatin1(kLiveEndpoint));
    QUrlQuery q;
    q.addQueryItem("model_id", QString::fromLatin1(liveModel));
    q.addQueryItem("audio_format", "pcm_16000");
    q.addQueryItem("language_code", "ru");
    q.addQueryItem("secondary_languages", "en");
    q.addQueryItem("commit_strategy", "manual");
    q.addQueryItem("include_timestamps", "false");
    q.addQueryItem("no_verbatim", noVerbatim ? "true" : "false");
    for (const QString &term : sanitizeKeyterms(keyterms, 100))
        q.addQueryItem("keyterms", term);
    url.setQuery(q);
    return url;
}

std::optional<ElevenLabsLiveEvent> ElevenLabsClient::decodeLiveFrame(const QByteArray &data)
{
    const QJsonDocument doc = QJsonDocument::fromJson(data);
    if (!doc.isObject()) return std::nullopt;
    const QJsonObject root = doc.object();
    const QString type = root.value("message_type").toString();
    if (type.isEmpty()) return std::nullopt;

    if (type == "session_started") return ElevenLabsLiveEvent{ElevenLabsLiveEvent::Kind::SessionStarted, {}};
    if (type == "partial_transcript") return ElevenLabsLiveEvent{ElevenLabsLiveEvent::Kind::Partial, root.value("text").toString()};
    if (type == "committed_transcript") return ElevenLabsLiveEvent{ElevenLabsLiveEvent::Kind::Committed, root.value("text").toString()};
    if (type == "commit_throttled") return ElevenLabsLiveEvent{ElevenLabsLiveEvent::Kind::Failed, QStringLiteral("commit_throttled")};
    if (type == "error" || type.endsWith("_error") || type == "quota_exceeded" || type == "rate_limited") {
        QString detail = root.value("error").toString();
        if (detail.isEmpty()) detail = root.value("message").toString();
        if (detail.isEmpty()) detail = type;
        return ElevenLabsLiveEvent{ElevenLabsLiveEvent::Kind::Failed, type + ": " + detail};
    }
    return std::nullopt;
}

std::optional<ElevenLabsSubscription> ElevenLabsClient::parseSubscription(const QByteArray &data)
{
    const QJsonDocument doc = QJsonDocument::fromJson(data);
    if (!doc.isObject()) return std::nullopt;
    const QJsonObject json = doc.object();
    if (!json.value("character_count").isDouble() || !json.value("character_limit").isDouble()) return std::nullopt;
    const int used = json.value("character_count").toInt();
    const int limit = json.value("character_limit").toInt();
    const bool canExtend = json.value("can_extend_character_limit").toBool(false)
        && json.value("allowed_to_extend_character_limit").toBool(true);
    return ElevenLabsSubscription{std::max(0, limit - used), limit, canExtend};
}

bool ElevenLabsClient::isQuotaExceeded(const QByteArray &data)
{
    const QJsonDocument doc = QJsonDocument::fromJson(data);
    if (!doc.isObject()) return false;
    const QJsonObject detail = doc.object().value("detail").toObject();
    const QString code = (!detail.value("status").toString().isEmpty()
                              ? detail.value("status").toString()
                              : detail.value("code").toString()).toLower();
    return code.contains("quota_exceeded") || code.contains("insufficient_credits");
}

TranscriptionError ElevenLabsClient::mapHttpStatus(int status, const QByteArray &data)
{
    if (isQuotaExceeded(data)) return TranscriptionError::make(TranscriptionErrorKind::RateLimitedDaily);
    switch (status) {
    case 401: return TranscriptionError::make(TranscriptionErrorKind::Auth);
    case 402: return TranscriptionError::make(TranscriptionErrorKind::RateLimitedDaily);
    case 403:
    case 404: {
        auto e = TranscriptionError::make(TranscriptionErrorKind::ModelUnavailable,
                                          QString("ElevenLabs HTTP %1").arg(status));
        e.model = QString::fromLatin1(batchModel);
        return e;
    }
    case 429: return TranscriptionError::make(TranscriptionErrorKind::RateLimitedTransient);
    case 400:
    case 413:
    case 422: return TranscriptionError::make(TranscriptionErrorKind::BadRequest,
                                              QString("ElevenLabs HTTP %1").arg(status));
    default: return TranscriptionError::make(TranscriptionErrorKind::Network,
                                             QString("ElevenLabs HTTP %1").arg(status));
    }
}

// ================================================================ Batch HTTP

void ElevenLabsClient::postAudio(const QString &key, const QByteArray &flac, const QStringList &keyterms,
                                 bool noVerbatim, double deadline, CancelToken token,
                                 std::function<void(QByteArray, TranscriptionError)> cb)
{
    if (token && token->cancelled) { cb({}, TranscriptionError::make(TranscriptionErrorKind::Cancelled)); return; }
    auto *mp = new QHttpMultiPart(QHttpMultiPart::FormDataType);
    mp->append(textPart("model_id", QString::fromLatin1(batchModel)));
    mp->append(textPart("language_code", "ru"));
    mp->append(textPart("secondary_language_codes", "en"));
    mp->append(textPart("numbers_format", "digits"));
    mp->append(textPart("tag_audio_events", "false"));
    mp->append(textPart("no_verbatim", noVerbatim ? "true" : "false"));
    for (const QString &term : keyterms) mp->append(textPart("keyterms", term));

    QHttpPart filePart;
    filePart.setHeader(QNetworkRequest::ContentDispositionHeader,
                       QStringLiteral("form-data; name=\"file\"; filename=\"audio.flac\""));
    filePart.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("audio/flac"));
    filePart.setBody(flac);
    mp->append(filePart);

    QNetworkRequest req{QUrl(QString::fromLatin1(kBatchEndpoint))};
    req.setRawHeader("xi-api-key", key.toUtf8());
    req.setAttribute(QNetworkRequest::Http2AllowedAttribute, true);

    QNetworkReply *reply = GeminiClient::instance().network()->post(req, mp);
    mp->setParent(reply);
    if (token) token->current = reply;

    auto timedOut = std::make_shared<bool>(false);
    auto *timer = new QTimer(reply);
    timer->setSingleShot(true);
    connect(timer, &QTimer::timeout, reply, [reply, timedOut] { *timedOut = true; reply->abort(); });
    timer->start(int(deadline * 1000));

    connect(reply, &QNetworkReply::finished, this, [=] {
        reply->deleteLater();
        if (token && token->cancelled) { cb({}, TranscriptionError::make(TranscriptionErrorKind::Cancelled)); return; }
        if (*timedOut) { cb({}, TranscriptionError::make(TranscriptionErrorKind::Timeout)); return; }
        const QVariant st = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute);
        if (!st.isValid()) { cb({}, mapTransportError(reply->error())); return; }
        const int status = st.toInt();
        const QByteArray data = reply->readAll();
        if (status >= 200 && status < 300) { cb(data, {}); return; }
        cb({}, mapHttpStatus(status, data));
    });
}

void ElevenLabsClient::transcribeRaw(const QString &audioPath, double duration, bool noVerbatim,
                                     CancelToken token, RawCallback cb)
{
    const QString key = SecretStore::instance().elevenLabsKey();
    if (key.isEmpty()) { cb({}, {}, TranscriptionError::make(TranscriptionErrorKind::Auth)); return; }
    QString flacErr;
    const QByteArray flac = encodeFLACFromWav(audioPath, &flacErr);
    if (flac.isEmpty()) {
        cb({}, {}, TranscriptionError::make(TranscriptionErrorKind::BadRequest, "audio unreadable: " + flacErr));
        return;
    }
    const QStringList keyterms = sanitizeKeyterms(DictionaryStore::instance().sanitizedVocabulary());
    const double deadline = TimeoutPolicy::overallDeadline(duration);

    auto finish = [flac, cb](const QByteArray &data, const TranscriptionError &err) {
        if (!err.ok()) { cb({}, {}, err); return; }
        const QString text = QJsonDocument::fromJson(data).object().value("text").toString().trimmed();
        if (text.isEmpty()) { cb({}, {}, TranscriptionError::make(TranscriptionErrorKind::EmptyTranscript)); return; }
        cb(text, flac, {});
    };

    postAudio(key, flac, keyterms, noVerbatim, deadline, token,
              [=, this](QByteArray data, TranscriptionError err) {
        if (err.ok() || err.kind != TranscriptionErrorKind::BadRequest || keyterms.isEmpty()) {
            finish(data, err);
            return;
        }
        qCWarning(lcTranscription) << "ElevenLabs rejected request with keyterms — retrying without them";
        postAudio(key, flac, {}, noVerbatim, deadline, token, finish);
    });
}

void ElevenLabsClient::validateKey(const QString &key, ValidateCallback cb)
{
    const QString k = key.trimmed();
    if (k.isEmpty()) { cb({}, TranscriptionError::make(TranscriptionErrorKind::Auth)); return; }

    // Step 1: POST model_id without a file (0 credits) — works even for scoped speech_to_text-only keys.
    auto *mp = new QHttpMultiPart(QHttpMultiPart::FormDataType);
    mp->append(textPart("model_id", QString::fromLatin1(batchModel)));
    QNetworkRequest req{QUrl(QString::fromLatin1(kBatchEndpoint))};
    req.setRawHeader("xi-api-key", k.toUtf8());
    req.setAttribute(QNetworkRequest::Http2AllowedAttribute, true);

    QNetworkReply *reply = GeminiClient::instance().network()->post(req, mp);
    mp->setParent(reply);
    auto timedOut = std::make_shared<bool>(false);
    auto *timer = new QTimer(reply);
    timer->setSingleShot(true);
    connect(timer, &QTimer::timeout, reply, [reply, timedOut] { *timedOut = true; reply->abort(); });
    timer->start(15000);

    connect(reply, &QNetworkReply::finished, this, [this, reply, timedOut, k, cb] {
        reply->deleteLater();
        if (*timedOut) { cb({}, TranscriptionError::make(TranscriptionErrorKind::Timeout)); return; }
        const QVariant st = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute);
        if (!st.isValid()) { cb({}, mapTransportError(reply->error())); return; }
        const int status = st.toInt();
        const QByteArray data = reply->readAll();
        if (!((status >= 200 && status < 300) || status == 400 || status == 422)) {
            cb({}, mapHttpStatus(status, data));
            return;
        }
        if (isQuotaExceeded(data)) {
            cb({}, TranscriptionError::make(TranscriptionErrorKind::RateLimitedDaily));
            return;
        }

        // Step 2: optional free /v1/user/subscription probe to catch 0-credit accounts.
        QNetworkRequest subReq{QUrl(QString::fromLatin1(kSubscriptionEndpoint))};
        subReq.setRawHeader("xi-api-key", k.toUtf8());
        subReq.setTransferTimeout(10000);
        QNetworkReply *subReply = GeminiClient::instance().network()->get(subReq);
        connect(subReply, &QNetworkReply::finished, this, [subReply, cb] {
            subReply->deleteLater();
            const int subStatus = subReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            if (subStatus >= 200 && subStatus < 300) {
                if (const auto sub = parseSubscription(subReply->readAll())) {
                    if (sub->limit > 0 && sub->remaining == 0 && !sub->canExtend) {
                        cb(ElevenLabsKeyValidation{sub->remaining, sub->limit},
                           TranscriptionError::make(TranscriptionErrorKind::RateLimitedDaily));
                        return;
                    }
                    cb(ElevenLabsKeyValidation{sub->remaining, sub->limit}, {});
                    return;
                }
            }
            cb(ElevenLabsKeyValidation{}, {});
        });
    });
}

// ================================================================ Live WebSocket

ElevenLabsLiveSession::ElevenLabsLiveSession(const QString &apiKey, bool noVerbatim, const QStringList &keyterms,
                                             double ringSeconds, QObject *parent)
    : LiveStream(parent)
    , m_apiKey(apiKey)
    , m_url(ElevenLabsClient::liveEndpointUrl(noVerbatim, keyterms))
    , m_ring(ringSeconds)
{
    m_setupTimer.setSingleShot(true);
    m_finalTimer.setSingleShot(true);
    connect(&m_socket, &QWebSocket::textMessageReceived, this, &ElevenLabsLiveSession::onText);
    connect(&m_socket, &QWebSocket::binaryMessageReceived, this, [this](const QByteArray &b) {
        onText(QString::fromUtf8(b));
    });
    connect(&m_socket, &QWebSocket::disconnected, this, [this] {
        if (m_closed) return;
        const QString reason = m_socket.closeReason();
        if (!m_didSetup && m_beginCb) {
            m_setupTimer.stop();
            auto cb = std::exchange(m_beginCb, nullptr);
            cb(false, QString("connect failed: ") + reason);
            return;
        }
        recordFailure(QString("receive failed: socket closed (") + reason + ")");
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
            close();
            cb(false, QStringLiteral("setup timed out"));
        }
    });
    connect(&m_finalTimer, &QTimer::timeout, this, [this] { if (m_finishCb) completeFinish(); });
}

ElevenLabsLiveSession::~ElevenLabsLiveSession() { close(); }

void ElevenLabsLiveSession::enqueue(const QByteArray &pcm)
{
    m_ring.append(pcm);
    QMetaObject::invokeMethod(this, "pump", Qt::QueuedConnection);
}

void ElevenLabsLiveSession::sendJson(const QByteArray &json)
{
    m_socket.sendTextMessage(QString::fromUtf8(json));
}

void ElevenLabsLiveSession::begin(std::function<void(bool, QString)> cb, double setupTimeout)
{
    if (m_closed) { cb(false, QStringLiteral("aborted")); return; }
    m_beginCb = std::move(cb);
    QNetworkRequest req(m_url);
    req.setRawHeader("xi-api-key", m_apiKey.toUtf8());
    m_setupTimer.start(int(setupTimeout * 1000));
    m_socket.open(req);
}

void ElevenLabsLiveSession::onText(const QString &message)
{
    if (m_closed) return;
    const auto ev = ElevenLabsClient::decodeLiveFrame(message.toUtf8());
    if (!ev) return;

    switch (ev->kind) {
    case ElevenLabsLiveEvent::Kind::SessionStarted:
        if (m_didSetup) return;
        m_didSetup = true;
        m_setupTimer.stop();
        m_streaming = true;
        if (m_beginCb) {
            auto cb = std::exchange(m_beginCb, nullptr);
            cb(true, {});
        }
        pump();
        return;
    case ElevenLabsLiveEvent::Kind::Partial:
        if (!ev->text.isEmpty()) emit partial(ev->text);
        return;
    case ElevenLabsLiveEvent::Kind::Committed: {
        const QString trimmed = ev->text.trimmed();
        if (!trimmed.isEmpty()) m_committed << trimmed;
        // Automatic ~36 s segment commits arrive while speaking; the commit
        // after our final commit=true closes the turn even if its tail is empty.
        if (m_endRequested) {
            m_finalCommitted = true;
            if (m_finishCb && m_commitFlushed) completeFinish();
        }
        return;
    }
    case ElevenLabsLiveEvent::Kind::Failed:
        if (!m_didSetup && m_beginCb) {
            m_setupTimer.stop();
            auto cb = std::exchange(m_beginCb, nullptr);
            close();
            cb(false, QString("refused: ") + ev->text);
            return;
        }
        recordFailure(ev->text);
        if (m_finishCb) completeFinish();
        return;
    }
}

void ElevenLabsLiveSession::pump()
{
    if (m_closed || !m_streaming || m_commitFlushed) return;
    for (const QByteArray &chunk : m_ring.drain()) {
        if (m_socket.state() != QAbstractSocket::ConnectedState) {
            recordFailure(QStringLiteral("send failed: socket not connected"));
            return;
        }
        sendJson(audioChunkFrame(chunk, false));
        m_ring.markAccepted(chunk.size());
    }
    if (m_endRequested) {
        sendJson(audioChunkFrame({}, true));
        m_socket.flush();
        m_commitFlushed = true;
        if (m_finishCb && m_finalCommitted) completeFinish();
    }
}

void ElevenLabsLiveSession::finish(double deadline, std::function<void(LiveOutcome)> cb)
{
    if (!m_didSetup) { close(); cb(LiveOutcome::unusable(LiveSession::setupIncompleteReason)); return; }
    if (!m_failure.isEmpty()) { close(); cb(LiveOutcome::unusable(m_failure)); return; }
    m_finishCb = std::move(cb);
    m_endRequested = true;
    pump();
    if (!m_failure.isEmpty() || m_finalCommitted) { completeFinish(); return; }
    m_finalTimer.start(int(deadline * 1000));
}

void ElevenLabsLiveSession::completeFinish()
{
    m_finalTimer.stop();
    auto cb = std::exchange(m_finishCb, nullptr);
    if (!cb) return;
    const bool wasClosed = m_closed;
    close();
    if (wasClosed) { cb(LiveOutcome::unusable(LiveSession::cancelledReason)); return; }
    if (!m_failure.isEmpty()) { cb(LiveOutcome::unusable(m_failure)); return; }
    if (m_ring.didDrop()) {
        cb(LiveOutcome::unusable(QString("dropped %1 chunks — stream is truncated").arg(m_ring.droppedChunks())));
        return;
    }
    if (!m_finalCommitted) {
        cb(LiveOutcome::unusable(m_committed.isEmpty()
                                     ? QStringLiteral("no final transcript before deadline")
                                     : QStringLiteral("final commit not confirmed before deadline — text may be truncated")));
        return;
    }
    if (m_committed.isEmpty()) { cb(LiveOutcome::noSpeech()); return; }
    const QString joined = m_committed.join(' ').trimmed();
    if (joined.isEmpty()) { cb(LiveOutcome::noSpeech()); return; }
    cb(LiveOutcome::completed(joined));
}

void ElevenLabsLiveSession::recordFailure(const QString &why)
{
    if (m_failure.isEmpty()) m_failure = why;
}

void ElevenLabsLiveSession::abort()
{
    const bool hadFinish = bool(m_finishCb);
    close();
    if (m_beginCb) {
        auto cb = std::exchange(m_beginCb, nullptr);
        cb(false, QStringLiteral("aborted"));
    }
    if (hadFinish) {
        auto cb = std::exchange(m_finishCb, nullptr);
        cb(LiveOutcome::unusable(LiveSession::cancelledReason));
    }
}

void ElevenLabsLiveSession::close()
{
    if (m_closed) return;
    m_closed = true;
    m_setupTimer.stop();
    m_finalTimer.stop();
    m_socket.abort();
}

} // namespace jot
