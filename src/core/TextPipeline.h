// Port of Jot (Apache-2.0, Copyright 2026 Google LLC) to Linux/Qt.
// ReplacementEngine, ValidationGate, PromptV1, TranscriptDiff, TimeoutPolicy,
// AudioLevelCurve and NoiseFloorEstimator — the pure, load-bearing text and
// signal logic, ported line for line.
#pragma once

#include "Types.h"
#include <QList>
#include <QPair>
#include <QString>
#include <QStringList>
#include <QVector>
#include <cmath>
#include <optional>

namespace jot {

// ---------------------------------------------------------------- Replacement
namespace ReplacementEngine {
struct Rule {
    QString wrong;
    QString right;
};
QString apply(const QList<Rule> &rules, const QString &text);
QString propagateCase(const QString &original, const QString &replacement, const QString &wrong = {});
}

// ---------------------------------------------------------------- Validation
namespace ValidationGate {
struct Verdict {
    bool accepted = true;
    QString reason;
};
QString stripArtifacts(const QString &text);
Verdict validate(const QString &raw, const QString &cleaned, bool allowProfanityRephrase = false);
}

// ---------------------------------------------------------------- Prompt
namespace PromptV1 {
enum class Tone { Email, WorkChat, PersonalChat, Code, Neutral };
Tone toneCategory(const QString &appClass);
/// Static cleanup instructions sent in `systemInstruction` so untrusted speech
/// stays in user `contents` and Gemini's prefix cache can reuse them.
QString cleanupInstructions(const QStringList &vocabulary, bool hasAudio,
                            bool softenProfanity = true, bool technicalSpecs = false);
/// Direct audio-to-edited-text instructions for one-shot Gemini 4 Hydrogen dictation.
QString directInstructions(const QStringList &vocabulary,
                           bool softenProfanity = true, bool technicalSpecs = false);
QString cleanupPrompt(const QString &raw, const QStringList &vocabulary, bool hasAudio,
                      bool softenProfanity = true, bool technicalSpecs = false);
bool isTerminal(const QString &appClass);
}

// ---------------------------------------------------------------- Diff
namespace TranscriptDiff {
struct Segment {
    QString text;
    bool isCut = false;
};
QList<Segment> segments(const QString &verbatim, const QString &cleaned);
}

// ---------------------------------------------------------------- Timeouts
namespace TimeoutPolicy {
constexpr double liveFinal = 6;
constexpr double connect = 5;
constexpr double slowStateUI = 3;
constexpr double baseCleanupDeadline = 12;
inline double overallDeadline(double audioDuration) { return 30 + audioDuration / 4; }
/// Short dictations keep a 12 s cleanup budget; recordings over 30 s get extra
/// headroom up to 30 s so audio-aware models finish long recordings.
inline double cleanupDeadline(std::optional<double> audioDuration)
{
    if (!audioDuration || *audioDuration <= 30.0) return baseCleanupDeadline;
    return std::min(30.0, baseCleanupDeadline + (*audioDuration - 30.0) / 10.0);
}
/// Coordinator wall-clock wait budget. Direct Hydrogen runs audio transcription and
/// reasoning in one call, so it needs at least the audio-aware cleanup headroom (12–30 s).
inline double waitBudget(double baseSeconds, double audioSeconds, TranscriptionProvider provider)
{
    const double base = baseSeconds + std::max(0.0, audioSeconds - 30.0) / 10.0;
    if (provider == TranscriptionProvider::Hydrogen)
        return std::max(base, cleanupDeadline(audioSeconds));
    return base;
}
}

// ---------------------------------------------------------------- Levels
namespace AudioLevelCurve {
constexpr float gain = 11;
constexpr float exponent = 0.65f;
constexpr double floorDBFS = -120;
inline float level(float rms)
{
    if (rms <= 0) return 0;
    return std::min(1.0f, std::pow(std::min(rms * gain, 1.0f), exponent));
}
inline float rmsFromLevel(float level)
{
    if (level <= 0) return 0;
    return std::pow(std::min(level, 1.0f), 1 / exponent) / gain;
}
inline double dBFS(float level)
{
    const float linear = rmsFromLevel(level);
    if (linear <= 0) return floorDBFS;
    return std::max(floorDBFS, 20 * std::log10(double(linear)));
}
/// Quadratic gain taper for earcons (bundled WAVs peak at ~0.11, so 8× at 100% stays
/// below clipping at ~0.88 while 35% matches the original quiet level).
inline double earconGain(int percent)
{
    const double t = std::clamp(percent, 0, 100) / 100.0;
    return 8.0 * t * t;
}
}

class NoiseFloorEstimator {
public:
    static constexpr int minimumSamples = 8;
    static constexpr double percentile = 0.10;
    explicit NoiseFloorEstimator(int capacity = 600) : m_capacity(std::max(minimumSamples, capacity)) {}
    void ingest(float level);
    std::optional<double> floorDB() const;
    std::optional<double> measuredSNR() const;
    double peakDB() const { return m_peakDB; }

private:
    int m_capacity;
    QVector<double> m_samples;
    double m_peakDB = AudioLevelCurve::floorDBFS;
};

/// Decides when a starting microphone really hears, measured in captured audio
/// rather than wall-clock time. Waking Bluetooth/USB mics emit digital zeros
/// (or a short click followed by zeros); live means unbroken non-zero sound.
class LiveSoundDetector {
public:
    static constexpr double digitalSilenceDBFS = -110.0;
    static constexpr double unbrokenSoundSeconds = 0.08;

    bool ingest(float rms, double seconds)
    {
        if (m_live) return true;
        if (rms <= 0.0f || 20.0 * std::log10(double(rms)) <= digitalSilenceDBFS) {
            m_soundSeconds = 0.0;
            return false;
        }
        m_soundSeconds += seconds;
        if (m_soundSeconds >= unbrokenSoundSeconds) {
            m_live = true;
            return true;
        }
        return false;
    }
    bool isLive() const { return m_live; }

private:
    double m_soundSeconds = 0.0;
    bool m_live = false;
};

} // namespace jot
