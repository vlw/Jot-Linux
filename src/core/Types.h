// Port of Jot (Apache-2.0, Copyright 2026 Google LLC) to Linux/Qt.
#pragma once

#include <QString>
#include <QStringList>
#include <QMetaType>
#include <optional>

namespace jot {

enum class TranscriptionProvider { Gemini, Hydrogen, MAI, ElevenLabs };
inline QString providerKey(TranscriptionProvider p)
{
    switch (p) {
    case TranscriptionProvider::Gemini: return QStringLiteral("gemini");
    case TranscriptionProvider::Hydrogen: return QStringLiteral("hydrogen");
    case TranscriptionProvider::MAI: return QStringLiteral("mai");
    case TranscriptionProvider::ElevenLabs: return QStringLiteral("elevenlabs");
    }
    return QStringLiteral("gemini");
}
inline QString providerDisplayName(TranscriptionProvider p)
{
    switch (p) {
    case TranscriptionProvider::Gemini: return QStringLiteral("Gemini");
    case TranscriptionProvider::Hydrogen: return QStringLiteral("Gemini 4");
    case TranscriptionProvider::MAI: return QStringLiteral("MAI-Transcribe-2");
    case TranscriptionProvider::ElevenLabs: return QStringLiteral("ElevenLabs Scribe v3");
    }
    return QStringLiteral("Gemini");
}
inline QString providerServiceName(TranscriptionProvider p)
{
    switch (p) {
    case TranscriptionProvider::Gemini:
    case TranscriptionProvider::Hydrogen: return QStringLiteral("Gemini");
    case TranscriptionProvider::MAI: return QStringLiteral("MAI / OpenRouter");
    case TranscriptionProvider::ElevenLabs: return QStringLiteral("ElevenLabs");
    }
    return QStringLiteral("Gemini");
}
inline QString providerKeyName(TranscriptionProvider p)
{
    switch (p) {
    case TranscriptionProvider::Gemini:
    case TranscriptionProvider::Hydrogen: return QStringLiteral("Gemini");
    case TranscriptionProvider::MAI: return QStringLiteral("OpenRouter");
    case TranscriptionProvider::ElevenLabs: return QStringLiteral("ElevenLabs");
    }
    return QStringLiteral("Gemini");
}

enum class MAIStyle { Verbatim, Clean };
inline QString maiStyleKey(MAIStyle s) { return s == MAIStyle::Verbatim ? "verbatim" : "clean"; }
inline QString maiStyleDisplayName(MAIStyle s) {
    return s == MAIStyle::Verbatim ? QStringLiteral("Дословно") : QStringLiteral("Со встроенной очисткой");
}

enum class TranscriptionMode { Verbatim, Smart };
inline QString modeKey(TranscriptionMode m) { return m == TranscriptionMode::Smart ? "smart" : "verbatim"; }

struct GeminiModelInfo {
    QString id;
    bool thinking = true;
    bool operator==(const GeminiModelInfo &) const = default;
};

struct GeminiConfig {
    QString endpoint = QStringLiteral("https://generativelanguage.googleapis.com");
    // PRODUCT DECISION (upstream): Jot ships on gemini-3.5-transcribe.
    QString transcribeModel = QStringLiteral("gemini-3.5-transcribe");
    QString cleanupModel = QStringLiteral("gemini-3.8-flash");
    QString thinkingLevel; // optional explicit effort: off | minimal | low | medium | high | xhigh
    bool operator==(const GeminiConfig &) const = default;
};

struct FormattingPolicy {
    bool nativeSmart = true;
    bool cleanupPass = false;
    bool softenProfanity = true;
    bool technicalSpecs = false;
    // When cleanup runs, transcribe verbatim so Gemini's built-in smart mode cannot
    // silently drop contrasts/clauses ("не включай, но включи") before cleanup sees them.
    TranscriptionMode mode() const
    {
        return (nativeSmart && !cleanupPass) ? TranscriptionMode::Smart : TranscriptionMode::Verbatim;
    }
    bool operator==(const FormattingPolicy &) const = default;
};

/// Captured at hotkey-down, or when a History operation starts.
struct TranscriptionOptions {
    TranscriptionProvider provider = TranscriptionProvider::Gemini;
    MAIStyle maiStyle = MAIStyle::Verbatim;
    GeminiConfig geminiConfig;
    FormattingPolicy formatting;
    QString directGeminiModel = QStringLiteral("gemini-4-hydrogen");
    QString directGeminiEffort = QStringLiteral("low");
    bool directGeminiThinking = true;
    bool elevenLabsCleanupPass = false;
    bool elevenLabsLive = true;
    bool legacy = false;
    bool live = false;
};

struct DictationContext {
    std::optional<TranscriptionOptions> options;
    QString targetAppClass;   // Wayland app id / resource class (bundle-id analogue)
    QString targetAppName;    // window caption / app name
    qint64 targetPID = 0;
    QString targetWindowId;   // KWin internal id, used for "focus changed" checks
    bool emptyAnswerIsFinal = false;
};

struct TranscriptionResult {
    QString rawTranscript;
    QString cleanedTranscript;
    QString modelID;
};

enum class TranscriptionErrorKind {
    None,
    Offline,
    Network,
    BadRequest,
    Auth,
    ModelUnavailable,
    RateLimitedDaily,
    RateLimitedTransient,
    Timeout,
    EmptyTranscript,
    SafetyBlocked,
    Cancelled,
};

struct TranscriptionError {
    TranscriptionErrorKind kind = TranscriptionErrorKind::None;
    QString detail;   // message / model name
    QString model;
    bool ok() const { return kind == TranscriptionErrorKind::None; }
    QString describe() const;
    static TranscriptionError make(TranscriptionErrorKind k, QString d = {}) { return {k, std::move(d), {}}; }
};

enum class DictationFailure {
    Audio, NoMicrophone, NoAudio, Network, Auth, ModelAccess, BadRequest,
    RateLimited, QuotaExhausted, Timeout, Validation, SafetyBlocked, Storage,
};

enum class DictationOutcome { Inserted, AwaitingChip, CopiedToClipboard, HeldForSecureField, QueuedForRetry, Silent };

enum class InsertionOutcome { Inserted, FrontmostChanged, FellBackToClipboard, BlockedSecureField };

enum class SilenceReason { NoSpeech, TooNoisy, TooShort };

} // namespace jot

Q_DECLARE_METATYPE(jot::TranscriptionResult)
