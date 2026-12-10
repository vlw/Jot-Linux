// Unit tests for Jot Linux core & network logic.
#include <QtTest>

#include "core/Types.h"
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
};

QTEST_MAIN(CoreTests)
#include "CoreTests.moc"
