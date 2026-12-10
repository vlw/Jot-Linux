// Unit tests for Jot Linux core & network logic.
#include <QtTest>

#include "core/TextPipeline.h"
#include "core/Types.h"
#include "net/ElevenLabs.h"
#include "net/GeminiClient.h"
#include "net/LiveSession.h"
#include "net/TranscriptionService.h"

using namespace jot;

class CoreTests : public QObject {
    Q_OBJECT
private slots:
    void liveDecodeFrames()
    {
        auto ev = LiveSession::decodeFrame(R"({"setupComplete":{}})");
        QVERIFY(ev.has_value());
        QCOMPARE(ev->kind, LiveEvent::Kind::SetupComplete);

        ev = LiveSession::decodeFrame(R"({"setup_complete":{}})");
        QVERIFY(ev.has_value());
        QCOMPARE(ev->kind, LiveEvent::Kind::SetupComplete);

        // Interim takes precedence over final when both are present.
        ev = LiveSession::decodeFrame(
            R"({"serverContent":{"interimInputTranscription":{"text":"hel"},"inputTranscription":{"text":"hello"}}})");
        QVERIFY(ev.has_value());
        QCOMPARE(ev->kind, LiveEvent::Kind::Partial);
        QCOMPARE(ev->text, QStringLiteral("hel"));

        ev = LiveSession::decodeFrame(R"({"server_content":{"input_transcription":{"text":"привет"}}})");
        QVERIFY(ev.has_value());
        QCOMPARE(ev->kind, LiveEvent::Kind::Final);
        QCOMPARE(ev->text, QStringLiteral("привет"));

        ev = LiveSession::decodeFrame(R"({"voiceActivity":{"type":"ACTIVITY_END"}})");
        QVERIFY(ev.has_value());
        QCOMPARE(ev->kind, LiveEvent::Kind::ActivityEnded);

        ev = LiveSession::decodeFrame(R"({"voice_activity":{"type":"ACTIVITY_END"}})");
        QVERIFY(ev.has_value());
        QCOMPARE(ev->kind, LiveEvent::Kind::ActivityEnded);

        ev = LiveSession::decodeFrame(R"({"voiceActivity":{"type":"ACTIVITY_START"}})");
        QVERIFY(!ev.has_value());

        ev = LiveSession::decodeFrame(R"({"goAway":{}})");
        QVERIFY(ev.has_value());
        QCOMPARE(ev->kind, LiveEvent::Kind::GoAway);

        ev = LiveSession::decodeFrame(R"({"error":{"message":"bad key"}})");
        QVERIFY(ev.has_value());
        QCOMPARE(ev->kind, LiveEvent::Kind::Failed);
        QCOMPARE(ev->text, QStringLiteral("bad key"));
    }

    void completedInteractionWithoutStepsIsEmpty()
    {
        QString out;
        auto err = GeminiClient::extractInteractionText(R"({"status":"completed"})", &out);
        QVERIFY(err.ok());
        QVERIFY(out.isEmpty());

        err = GeminiClient::extractInteractionText(
            R"({"status":"completed","steps":[{"type":"model_output","content":[{"type":"text","text":"Привет"}]}]})",
            &out);
        QVERIFY(err.ok());
        QCOMPARE(out, QStringLiteral("Привет"));

        err = GeminiClient::extractInteractionText(
            R"({"status":"failed","error":{"message":"blocked by safety"}})", &out);
        QCOMPARE(err.kind, TranscriptionErrorKind::SafetyBlocked);
    }

    void permanentErrorsDoNotRetry()
    {
        QVERIFY(TranscriptionService::isPermanent(TranscriptionError::make(TranscriptionErrorKind::Auth)));
        QVERIFY(TranscriptionService::isPermanent(TranscriptionError::make(TranscriptionErrorKind::RateLimitedDaily)));
        QVERIFY(TranscriptionService::isPermanent(TranscriptionError::make(TranscriptionErrorKind::BadRequest)));
        QVERIFY(TranscriptionService::isPermanent(TranscriptionError::make(TranscriptionErrorKind::ModelUnavailable)));
        QVERIFY(TranscriptionService::isPermanent(TranscriptionError::make(TranscriptionErrorKind::SafetyBlocked)));
        QVERIFY(!TranscriptionService::isPermanent(TranscriptionError::make(TranscriptionErrorKind::Network)));
        QVERIFY(!TranscriptionService::isPermanent(TranscriptionError::make(TranscriptionErrorKind::Offline)));
        QVERIFY(!TranscriptionService::isPermanent(TranscriptionError::make(TranscriptionErrorKind::Timeout)));
        QVERIFY(!TranscriptionService::isPermanent(TranscriptionError::make(TranscriptionErrorKind::RateLimitedTransient)));
        QVERIFY(!TranscriptionService::isPermanent(TranscriptionError::make(TranscriptionErrorKind::EmptyTranscript)));
    }

    void cleanupBodyThinkingAndAudio()
    {
        auto b2 = GeminiClient::cleanupBody("Transcript:\nhi", "rules", QByteArray("flac"), "gemini-2.5-flash");
        QCOMPARE(b2["generationConfig"].toObject()["thinkingConfig"].toObject()["thinkingBudget"].toInt(), 0);
        QCOMPARE(b2["systemInstruction"].toObject()["parts"].toArray().first().toObject()["text"].toString(),
                 QStringLiteral("rules"));
        auto parts = b2["contents"].toArray().first().toObject()["parts"].toArray();
        QCOMPARE(parts.size(), 2);
        QCOMPARE(parts.first().toObject()["inline_data"].toObject()["mime_type"].toString(),
                 QStringLiteral("audio/flac"));

        auto b36 = GeminiClient::cleanupBody("Transcript:\nhi", {}, {}, "gemini-3.6-flash");
        QCOMPARE(b36["generationConfig"].toObject()["thinkingConfig"].toObject()["thinkingLevel"].toString(),
                 QStringLiteral("minimal"));
        QVERIFY(!b36.contains("systemInstruction"));
        QCOMPARE(b36["contents"].toArray().first().toObject()["parts"].toArray().size(), 1);

        auto b38 = GeminiClient::cleanupBody("Transcript:\nhi", "rules", {}, "gemini-3.8-flash");
        QCOMPARE(b38["generationConfig"].toObject()["thinkingConfig"].toObject()["thinkingLevel"].toString(),
                 QStringLiteral("low"));

        auto b4 = GeminiClient::cleanupBody("Transcript:\nhi", "rules", {}, "gemini-4-hydrogen");
        QCOMPARE(b4["generationConfig"].toObject()["thinkingConfig"].toObject()["thinkingLevel"].toString(),
                 QStringLiteral("low"));
    }

    void validationGateRussianAudioEdits()
    {
        // ё/е folding + verb ending fix from audio
        QVERIFY(ValidationGate::validate(
            QStringLiteral("Все хорошо, сейчас продиктуй новый список задач."),
            QStringLiteral("Всё хорошо, сейчас продиктую новый список задач.")).accepted);

        // English terms rewritten from Cyrillic to Latin script
        QVERIFY(ValidationGate::validate(
            QStringLiteral("Открой Джот в Т3 коде и проверь энпиэм сборку"),
            QStringLiteral("Открой Jot в T3 Code и проверь npm сборку.")).accepted);

        // Russian answer preamble rejected
        auto bad = ValidationGate::validate(
            QStringLiteral("Перепиши этот модуль"),
            QStringLiteral("Вот исправленный текст: перепиши этот модуль."));
        QVERIFY(!bad.accepted);
        QCOMPARE(bad.reason, QStringLiteral("answer_pattern"));
    }

    void cleanupDeadlineScales()
    {
        QCOMPARE(TimeoutPolicy::cleanupDeadline(std::nullopt), 12.0);
        QCOMPARE(TimeoutPolicy::cleanupDeadline(15.0), 12.0);
        QCOMPARE(TimeoutPolicy::cleanupDeadline(30.0), 12.0);
        QCOMPARE(TimeoutPolicy::cleanupDeadline(120.0), 21.0);
        QCOMPARE(TimeoutPolicy::cleanupDeadline(600.0), 30.0);
    }

    void liveSoundDetectorIgnoresSilenceAndShortBurst()
    {
        LiveSoundDetector d;
        // Digital silence never triggers live
        for (int i = 0; i < 20; ++i) QVERIFY(!d.ingest(0.0f, 0.04));
        // Short 40 ms burst followed by silence resets the counter
        QVERIFY(!d.ingest(0.01f, 0.04));
        QVERIFY(!d.ingest(0.0f, 0.04));
        // 80 ms unbroken quiet room noise (-80 dBFS = 0.0001) triggers live
        QVERIFY(!d.ingest(0.0001f, 0.04));
        QVERIFY(d.ingest(0.0001f, 0.04));
        QVERIFY(d.isLive());
        // Stays live once triggered
        QVERIFY(d.ingest(0.0f, 0.04));
    }

    void elevenLabsProtocolHelpers()
    {
        // Keyterms sanitization: strips newlines, caps length (50) and word count (5)
        const QStringList terms = {
            "  Jot\nLinux  ",
            "",
            QString(55, 'a'),
            "one two three four five six",
            "T3 Code",
        };
        QCOMPARE(ElevenLabsClient::sanitizeKeyterms(terms), QStringList({"Jot Linux", "T3 Code"}));

        // Live URL includes model, languages, manual commit, no_verbatim, keyterms, and NEVER a key
        const QUrl url = ElevenLabsClient::liveEndpointUrl(false, {"Jot", "PipeWire"});
        QCOMPARE(url.scheme(), QStringLiteral("wss"));
        QVERIFY(url.query().contains("model_id=scribe_v3_live"));
        QVERIFY(url.query().contains("no_verbatim=false"));
        QVERIFY(url.query().contains("keyterms=Jot"));
        QVERIFY(url.query().contains("keyterms=PipeWire"));
        QVERIFY(!url.query().contains("api-key"));

        // Live frame decoding
        auto ev = ElevenLabsClient::decodeLiveFrame(R"({"message_type":"session_started"})");
        QVERIFY(ev && ev->kind == ElevenLabsLiveEvent::Kind::SessionStarted);
        ev = ElevenLabsClient::decodeLiveFrame(R"({"message_type":"committed_transcript","text":"Привет"})");
        QVERIFY(ev && ev->kind == ElevenLabsLiveEvent::Kind::Committed && ev->text == "Привет");
        ev = ElevenLabsClient::decodeLiveFrame(R"({"message_type":"quota_exceeded","error":"out of credits"})");
        QVERIFY(ev && ev->kind == ElevenLabsLiveEvent::Kind::Failed);

        // Subscription & HTTP status mapping
        auto sub = ElevenLabsClient::parseSubscription(
            R"({"character_count":10000,"character_limit":10000,"can_extend_character_limit":false})");
        QVERIFY(sub.has_value());
        QCOMPARE(sub->remaining, 0);
        QCOMPARE(sub->limit, 10000);
        QVERIFY(!sub->canExtend);

        auto err = ElevenLabsClient::mapHttpStatus(401, R"({"detail":{"status":"quota_exceeded"}})");
        QCOMPARE(err.kind, TranscriptionErrorKind::RateLimitedDaily);
        err = ElevenLabsClient::mapHttpStatus(401, R"({"detail":{"status":"invalid_api_key"}})");
        QCOMPARE(err.kind, TranscriptionErrorKind::Auth);
    }
};

QTEST_MAIN(CoreTests)
#include "CoreTests.moc"
