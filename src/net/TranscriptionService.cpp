// Port of Jot (Apache-2.0, Copyright 2026 Google LLC) to Linux/Qt.
#include "TranscriptionService.h"
#include "ElevenLabs.h"
#include "GeminiClient.h"
#include "../core/DictionaryStore.h"
#include "../core/SecretStore.h"
#include "../core/Settings.h"
#include "../core/TextPipeline.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLoggingCategory>
#include <QNetworkReply>
#include <QTimer>

Q_DECLARE_LOGGING_CATEGORY(lcTranscription)

namespace jot {

TranscriptionService &TranscriptionService::instance()
{
    static TranscriptionService s;
    return s;
}

void TranscriptionService::warmConnection()
{
    auto &s = Settings::instance();
    if (s.transcriptionProvider() == TranscriptionProvider::Hydrogen) {
        const auto config = s.transcriptionOptions().geminiConfig;
        GeminiClient::instance().warmConnection(config.transcribeModel, config.endpoint);
        return;
    }
    const auto config = s.geminiConfig();
    GeminiClient::instance().warmConnection(config.transcribeModel, config.endpoint);
}

void TranscriptionService::warmCleanupConnection()
{
    const auto config = Settings::instance().geminiConfig();
    GeminiClient::instance().warmConnection(config.cleanupModel, config.endpoint);
}

bool TranscriptionService::isPermanent(const TranscriptionError &error)
{
    switch (error.kind) {
    case TranscriptionErrorKind::Auth:
    case TranscriptionErrorKind::RateLimitedDaily:
    case TranscriptionErrorKind::BadRequest:
    case TranscriptionErrorKind::ModelUnavailable:
    case TranscriptionErrorKind::SafetyBlocked:
        return true;
    default:
        return false;
    }
}

void TranscriptionService::transcribe(const QString &audioPath, double durationSeconds, const DictationContext &context,
                                      CancelToken token, ResultCallback cb)
{
    const TranscriptionOptions options = context.options
        ? Settings::normalizedOptions(*context.options)
        : Settings::instance().transcriptionOptions();
    attempt(audioPath, durationSeconds, context, options, token, 1, 0, 0, cb);
}

void TranscriptionService::attempt(const QString &audioPath, double duration, const DictationContext &context,
                                   const TranscriptionOptions &options, CancelToken token, int attemptNo,
                                   int emptyAnswers, int timeoutCount, ResultCallback cb)
{
    transcribeOnce(audioPath, duration, context, options, token,
                   [=, this](const TranscriptionResult &result, const TranscriptionError &error) {
        if (error.ok()) { cb(result, error); return; }
        if (error.kind == TranscriptionErrorKind::Cancelled || (token && token->cancelled)) {
            cb({}, TranscriptionError::make(TranscriptionErrorKind::Cancelled));
            return;
        }
        if (attemptNo >= attempts || isPermanent(error)) { cb({}, error); return; }
        int empties = emptyAnswers;
        if (error.kind == TranscriptionErrorKind::EmptyTranscript) {
            ++empties;
            if (empties >= emptyTranscriptAnswers || context.emptyAnswerIsFinal || duration <= shortClipSeconds) {
                cb({}, error);
                return;
            }
        }
        int timeouts = timeoutCount;
        if (error.kind == TranscriptionErrorKind::Timeout) {
            ++timeouts;
            if (timeouts >= timeoutAnswers) { cb({}, error); return; }
        }
        qCInfo(lcTranscription) << "transcribe attempt" << attemptNo << "failed (" << error.describe() << ") — retrying in 1s";
        QTimer::singleShot(1000, this, [=, this] {
            if (token && token->cancelled) { cb({}, TranscriptionError::make(TranscriptionErrorKind::Cancelled)); return; }
            attempt(audioPath, duration, context, options, token, attemptNo + 1, empties, timeouts, cb);
        });
    });
}

void TranscriptionService::transcribeOnce(const QString &audioPath, double duration, const DictationContext &context,
                                          const TranscriptionOptions &options, CancelToken token, ResultCallback cb)
{
    switch (options.provider) {
    case TranscriptionProvider::Gemini:
    case TranscriptionProvider::Hydrogen:
        geminiTranscribe(audioPath, duration, context, options, token, cb);
        return;
    case TranscriptionProvider::ElevenLabs:
        elevenLabsTranscribe(audioPath, duration, context, options, token, cb);
        return;
    case TranscriptionProvider::MAI:
        maiTranscribe(audioPath, duration, options.maiStyle, token, cb);
        return;
    }
}

void TranscriptionService::elevenLabsTranscribe(const QString &audioPath, double duration, const DictationContext &context,
                                                const TranscriptionOptions &options, CancelToken token, ResultCallback cb)
{
    const bool runCleanup = options.elevenLabsCleanupPass && !SecretStore::instance().geminiKey().isEmpty();
    if (runCleanup) warmCleanupConnection();
    ElevenLabsClient::instance().transcribeRaw(audioPath, duration, !runCleanup, token,
                                               [=, this](const QString &text, const QByteArray &flac, const TranscriptionError &err) {
        if (!err.ok()) { cb({}, err); return; }
        FormattingPolicy policy = options.formatting;
        policy.nativeSmart = false;
        policy.cleanupPass = runCleanup;
        const QString modelID = QStringLiteral("elevenlabs/") + ElevenLabsClient::batchModel;
        finishTranscript(text, context, modelID, policy, options.geminiConfig, flac, duration, token,
                         [cb](TranscriptionResult r) { cb(r, {}); });
    });
}

void TranscriptionService::geminiTranscribe(const QString &audioPath, double duration, const DictationContext &context,
                                            const TranscriptionOptions &options, CancelToken token, ResultCallback cb)
{
    const GeminiConfig config = options.geminiConfig;
    const FormattingPolicy policy = options.formatting;
    QString flacError;
    const QByteArray flac = encodeFLACFromWav(audioPath, &flacError);
    if (flac.isEmpty()) {
        cb({}, TranscriptionError::make(TranscriptionErrorKind::BadRequest, "audio unreadable: " + flacError));
        return;
    }
    // Read once per dictation: a toggle flipped mid-flight must not change the rules.
    QStringList vocabulary = DictionaryStore::instance().sanitizedVocabulary();
    const double deadline = TimeoutPolicy::overallDeadline(duration);

    if (options.provider == TranscriptionProvider::Hydrogen) {
        const QString systemInstruction = PromptV1::directInstructions(
            vocabulary, policy.softenProfanity, policy.technicalSpecs);
        const QString userPrompt = QStringLiteral("Transcribe this recording and return only the edited dictation.");
        auto deliver = [=, this](const QString &text, const TranscriptionError &err) {
            if (!err.ok()) { cb({}, err); return; }
            const QString cleaned = ValidationGate::stripArtifacts(text).trimmed();
            if (cleaned.isEmpty()) { cb({}, TranscriptionError::make(TranscriptionErrorKind::EmptyTranscript)); return; }
            finishTranscript(cleaned, context, config.transcribeModel, policy, config, flac, duration, token,
                             [cb](TranscriptionResult r) { cb(r, {}); });
        };
        GeminiClient::instance().cleanup(userPrompt, systemInstruction, flac, config.transcribeModel, config.endpoint,
                                         deadline, token,
                                         [=](const QString &text, const TranscriptionError &err) {
            if (!err.ok() && err.kind == TranscriptionErrorKind::BadRequest
                && !config.thinkingLevel.isEmpty() && config.thinkingLevel != "off"
                && err.detail.contains("thinking", Qt::CaseInsensitive)) {
                const QString fallback = config.thinkingLevel != "low" ? QStringLiteral("low") : QStringLiteral("off");
                qCWarning(lcTranscription) << config.transcribeModel << "rejected thinking effort"
                                           << config.thinkingLevel << "— retrying with" << fallback;
                GeminiClient::instance().cleanup(userPrompt, systemInstruction, flac, config.transcribeModel,
                                                 config.endpoint, deadline, token, deliver, fallback);
                return;
            }
            deliver(text, err);
        }, config.thinkingLevel);
        return;
    }

    const QString vocabKey = vocabulary.join('\x1f');
    if (m_hasBlockedVocabulary && m_blockedVocabulary == vocabKey) vocabulary.clear();
    const bool legacy = options.legacy;

    auto send = [=](const QStringList &terms, GeminiClient::TextCallback done) {
        if (legacy)
            GeminiClient::instance().transcribe(flac, config.transcribeModel, config.endpoint, deadline, terms, token, done);
        else
            GeminiClient::instance().transcribeInteraction(flac, "audio/flac", config.transcribeModel, config.endpoint,
                                                           policy.mode(), terms, deadline, token, done);
    };

    auto finish = [=, this](const QString &raw) {
        const QString trimmed = raw.trimmed();
        if (trimmed.isEmpty()) { cb({}, TranscriptionError::make(TranscriptionErrorKind::EmptyTranscript)); return; }
        finishTranscript(trimmed, context, config.transcribeModel + "/" + modeKey(policy.mode()), policy, config,
                         flac, duration, token, [cb](TranscriptionResult r) { cb(r, {}); });
    };

    send(vocabulary, [=, this](const QString &text, const TranscriptionError &err) {
        if (err.ok()) { finish(text); return; }
        if (err.kind == TranscriptionErrorKind::BadRequest && !vocabulary.isEmpty()) {
            // Fail open: one strange dictionary entry must never break dictation.
            qCWarning(lcTranscription) << "transcribe rejected with vocabulary — retrying without it";
            send({}, [=, this](const QString &text2, const TranscriptionError &err2) {
                if (!err2.ok()) { cb({}, err2); return; }
                // Latch only once the vocabulary-free retry SUCCEEDS.
                m_blockedVocabulary = vocabKey;
                m_hasBlockedVocabulary = true;
                finish(text2);
            });
            return;
        }
        cb({}, err);
    });
}

void TranscriptionService::finishTranscript(const QString &text, const DictationContext &context, const QString &modelID,
                                            const FormattingPolicy &policy, const GeminiConfig &config,
                                            const QByteArray &flacAudio, std::optional<double> audioDuration,
                                            CancelToken token, std::function<void(TranscriptionResult)> cb)
{
    Q_UNUSED(context);
    const QString raw = text.trimmed();
    const auto rules = DictionaryStore::instance().replacementRules();
    if (!policy.cleanupPass) {
        // Dictionary rules are a HARD guarantee on every path; the gate needs a second model to compare.
        cb(TranscriptionResult{raw, ReplacementEngine::apply(rules, raw), modelID});
        return;
    }
    cleanupOrFallback(raw, flacAudio, audioDuration, policy, config, token, [=](QString cleaned, bool applied) {
        const QString finalModelID = applied ? (modelID + "+" + config.cleanupModel) : modelID;
        cb(TranscriptionResult{raw, ReplacementEngine::apply(rules, cleaned), finalModelID});
    });
}

void TranscriptionService::cleanupOrFallback(const QString &raw, const QByteArray &flacAudio,
                                             std::optional<double> audioDuration, const FormattingPolicy &policy,
                                             const GeminiConfig &config, CancelToken token,
                                             std::function<void(QString, bool)> cb)
{
    auto &dict = DictionaryStore::instance();
    const QString systemInstruction = PromptV1::cleanupInstructions(
        dict.sanitizedVocabulary(), !flacAudio.isEmpty(), policy.softenProfanity, policy.technicalSpecs);
    const QString userPrompt = QStringLiteral("Transcript:\n") + raw;
    if (token) token->inCleanup = true;
    const double deadline = TimeoutPolicy::cleanupDeadline(audioDuration);
    const qint64 startedMs = QDateTime::currentMSecsSinceEpoch();
    GeminiClient::instance().cleanup(userPrompt, systemInstruction, flacAudio, config.cleanupModel, config.endpoint,
                                     deadline, token,
                                     [=](const QString &response, const TranscriptionError &err) {
        if (token) token->inCleanup = false;
        const qint64 ms = QDateTime::currentMSecsSinceEpoch() - startedMs;
        if (!err.ok()) {
            qCInfo(lcTranscription) << "cleanup" << config.cleanupModel << "unavailable (" << err.describe()
                                    << ") in" << ms << "ms — inserting raw";
            cb(raw, false);
            return;
        }
        const QString cleaned = ValidationGate::stripArtifacts(response);
        const auto verdict = ValidationGate::validate(raw, cleaned, policy.softenProfanity);
        if (!verdict.accepted) {
            qCWarning(lcTranscription) << "cleanup" << config.cleanupModel << "gate REJECTED (" << verdict.reason
                                       << ") in" << ms << "ms — inserting raw";
            cb(raw, false);
            return;
        }
        qCInfo(lcTranscription) << "cleanup" << config.cleanupModel << "ok in" << ms << "ms"
                                << (flacAudio.isEmpty() ? "(text-only)" : "(audio-aware)");
        cb(cleaned, true);
    });
}

// ------------------------------------------------------------------ MAI

// MAI-Transcribe-2 via OpenRouter: the alternative transcription provider.
static const char *kMAIModel = "microsoft/mai-transcribe-2";

static void openRouterRequest(const QString &path, const QString &key, const QByteArray &body, double deadline,
                              CancelToken token, std::function<void(QByteArray, TranscriptionError)> cb)
{
    QNetworkRequest req(QUrl("https://openrouter.ai/api/v1/" + path));
    req.setRawHeader("Authorization", "Bearer " + key.toUtf8());
    QNetworkAccessManager *nam = GeminiClient::instance().network();
    QNetworkReply *reply;
    if (!body.isEmpty()) {
        req.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
        reply = nam->post(req, body);
    } else {
        reply = nam->get(req);
    }
    if (token) token->current = reply;
    auto timedOut = std::make_shared<bool>(false);
    auto *timer = new QTimer(reply);
    timer->setSingleShot(true);
    QObject::connect(timer, &QTimer::timeout, reply, [reply, timedOut] { *timedOut = true; reply->abort(); });
    timer->start(int(deadline * 1000));
    QObject::connect(reply, &QNetworkReply::finished, reply, [=] {
        reply->deleteLater();
        if (token && token->cancelled) { cb({}, TranscriptionError::make(TranscriptionErrorKind::Cancelled)); return; }
        if (*timedOut) { cb({}, TranscriptionError::make(TranscriptionErrorKind::Timeout)); return; }
        const QVariant st = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute);
        if (!st.isValid()) {
            if (reply->error() == QNetworkReply::HostNotFoundError || reply->error() == QNetworkReply::TemporaryNetworkFailureError)
                cb({}, TranscriptionError::make(TranscriptionErrorKind::Offline));
            else
                cb({}, TranscriptionError::make(TranscriptionErrorKind::Network,
                                                QString("OpenRouter connection failed (%1)").arg(int(reply->error()))));
            return;
        }
        const int status = st.toInt();
        const QByteArray data = reply->readAll();
        if (status >= 200 && status < 300) { cb(data, {}); return; }
        switch (status) {
        case 401: cb({}, TranscriptionError::make(TranscriptionErrorKind::Auth)); return;
        case 402: cb({}, TranscriptionError::make(TranscriptionErrorKind::RateLimitedDaily)); return;
        case 403:
        case 404: {
            auto e = TranscriptionError::make(TranscriptionErrorKind::ModelUnavailable, QString("OpenRouter HTTP %1").arg(status));
            e.model = kMAIModel;
            cb({}, e);
            return;
        }
        case 429: cb({}, TranscriptionError::make(TranscriptionErrorKind::RateLimitedTransient)); return;
        case 400:
        case 413:
        case 422: cb({}, TranscriptionError::make(TranscriptionErrorKind::BadRequest, QString("OpenRouter HTTP %1").arg(status))); return;
        default: cb({}, TranscriptionError::make(TranscriptionErrorKind::Network, QString("OpenRouter HTTP %1").arg(status)));
        }
    });
}

TranscriptionService::OpenRouterBalance TranscriptionService::parseOpenRouterKeyInfo(const QByteArray &data)
{
    OpenRouterBalance out;
    const QJsonObject d = QJsonDocument::fromJson(data).object().value("data").toObject();
    if (d.value("limit").isDouble() && d.value("limit").toDouble() > 0.0) {
        out.limit = d.value("limit").toDouble();
        if (d.value("limit_remaining").isDouble())
            out.remaining = std::max(0.0, d.value("limit_remaining").toDouble());
        else if (d.value("usage").isDouble())
            out.remaining = std::max(0.0, *out.limit - d.value("usage").toDouble());
    }
    if (d.value("usage").isDouble()) out.usage = std::max(0.0, d.value("usage").toDouble());
    return out;
}

TranscriptionService::OpenRouterBalance TranscriptionService::parseOpenRouterCredits(const QByteArray &data)
{
    OpenRouterBalance out;
    const QJsonObject d = QJsonDocument::fromJson(data).object().value("data").toObject();
    if (d.value("total_credits").isDouble() && d.value("total_credits").toDouble() > 0.0) {
        const double total = d.value("total_credits").toDouble();
        const double used = d.value("total_usage").toDouble(0.0);
        out.limit = total;
        out.remaining = std::max(0.0, total - used);
        out.usage = std::max(0.0, used);
    }
    return out;
}

void TranscriptionService::validateOpenRouterKey(const QString &key,
                                                 std::function<void(const OpenRouterBalance &, TranscriptionError)> cb)
{
    openRouterRequest("key", key, {}, 15, nullptr, [key, cb](QByteArray data, TranscriptionError e) {
        if (!e.ok()) { cb({}, e); return; }
        OpenRouterBalance info = parseOpenRouterKeyInfo(data);
        if (info.limit && info.remaining) { cb(info, {}); return; }
        // Key has no per-key cap — probe account credits for a total/remaining progress bar.
        openRouterRequest("credits", key, {}, 10, nullptr, [info, cb](QByteArray cdata, TranscriptionError cerr) {
            if (cerr.ok()) {
                OpenRouterBalance acct = parseOpenRouterCredits(cdata);
                if (acct.limit && acct.remaining) { cb(acct, {}); return; }
            }
            cb(info, {});
        });
    });
}

void TranscriptionService::maiTranscribe(const QString &audioPath, double duration, MAIStyle style, CancelToken token,
                                         ResultCallback cb)
{
    const QString key = SecretStore::instance().openRouterKey();
    if (key.isEmpty()) { cb({}, TranscriptionError::make(TranscriptionErrorKind::Auth)); return; }
    QString flacError;
    const QByteArray flac = encodeFLACFromWav(audioPath, &flacError);
    if (flac.isEmpty()) { cb({}, TranscriptionError::make(TranscriptionErrorKind::BadRequest, "audio unreadable")); return; }
    auto &dict = DictionaryStore::instance();
    QJsonObject enhanced{{"enabled", true}, {"model", "MAI-Transcribe-2"},
                         {"modelOptions", QJsonObject{{"transcribeStyle", maiStyleKey(style)}}}};
    QJsonObject azure;
    azure["phraseList"] = QJsonObject{{"phrases", QJsonArray::fromStringList(dict.sanitizedVocabulary())}};
    azure["enhancedMode"] = enhanced;
    QJsonObject body;
    body["model"] = kMAIModel;
    body["input_audio"] = QJsonObject{{"data", QString::fromLatin1(flac.toBase64())}, {"format", "flac"}};
    body["provider"] = QJsonObject{{"options", QJsonObject{{"azure", azure}}}};
    openRouterRequest("audio/transcriptions", key, QJsonDocument(body).toJson(QJsonDocument::Compact),
                      TimeoutPolicy::overallDeadline(duration), token, [=](QByteArray data, TranscriptionError err) {
        if (!err.ok()) { cb({}, err); return; }
        const QString text = QJsonDocument::fromJson(data).object().value("text").toString().trimmed();
        if (text.isEmpty()) { cb({}, TranscriptionError::make(TranscriptionErrorKind::EmptyTranscript)); return; }
        cb(TranscriptionResult{text, ReplacementEngine::apply(DictionaryStore::instance().replacementRules(), text),
                               QString(kMAIModel) + "/" + maiStyleKey(style)}, {});
    });
}

} // namespace jot
