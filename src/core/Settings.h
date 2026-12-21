// Port of Jot (Apache-2.0, Copyright 2026 Google LLC) to Linux/Qt.
#pragma once

#include "Types.h"
#include <QDateTime>
#include <QObject>
#include <QSettings>

namespace jot {

struct MicEntry {
    QString id;
    QString name;
    bool isUSB = false;
    bool isBluetooth = false;
    bool operator==(const MicEntry &) const = default;
};

/// QSettings-backed settings (~/.config/jot-linux/Jot.conf). Same keys and
/// defaults as upstream SettingsStore; every write emits changed(key) so live
/// surfaces (pill, tray, hotkey engine) update the moment a toggle flips.
class Settings : public QObject {
    Q_OBJECT
public:
    static Settings &instance();

    // Generic access
    QVariant value(const QString &key, const QVariant &def = {}) const;
    void set(const QString &key, const QVariant &value);
    void remove(const QString &key);

    // Onboarding
    bool hasCompletedOnboarding() const { return value("hasCompletedOnboarding", false).toBool(); }
    void setHasCompletedOnboarding(bool v) { set("hasCompletedOnboarding", v); }

    // Provider
    TranscriptionProvider transcriptionProvider() const;
    void setTranscriptionProvider(TranscriptionProvider p) { set("transcriptionProvider", providerKey(p)); }
    MAIStyle maiStyle() const { return value("maiStyle", "verbatim").toString() == "clean" ? MAIStyle::Clean : MAIStyle::Verbatim; }
    void setMAIStyle(MAIStyle s) { set("maiStyle", maiStyleKey(s)); }
    TranscriptionOptions transcriptionOptions() const;
    static TranscriptionOptions normalizedOptions(TranscriptionOptions o);
    bool hasSelectedAPIKey() const;

    GeminiConfig geminiConfig() const;
    static QString usableEndpointURL(const QString &raw);

    bool doubleTapLockEnabled() const { return value("doubleTapLock", false).toBool(); }
    void setDoubleTapLock(bool v) { set("doubleTapLock", v); }
    // The pill appears only while dictating; the resting dot is opt-in.
    bool showIdleIndicator() const { return value("showIdleIndicator", false).toBool(); }
    void setShowIdleIndicator(bool v) { set("showIdleIndicator", v); }
    bool soundsEnabled() const { return value("soundsEnabled", true).toBool(); }
    void setSoundsEnabled(bool v) { set("soundsEnabled", v); }
    /// Earcon loudness in percent (0…100). Default 50 (~2× the original 0.11-peak WAV level).
    int soundVolume() const { return std::clamp(value("soundVolume", 50).toInt(), 0, 100); }
    void setSoundVolume(int pct) { set("soundVolume", std::clamp(pct, 0, 100)); }
    bool pauseMediaWhileRecording() const { return value("pauseMediaWhileRecording", true).toBool(); }
    void setPauseMediaWhileRecording(bool v) { set("pauseMediaWhileRecording", v); }

    // Formatting
    FormattingPolicy formattingPolicy() const
    {
        return {smartTranscriptionEnabled(), smartCleanupPassEnabled(),
                cleanupSoftenProfanity(), cleanupTechnicalSpecs()};
    }
    bool smartTranscriptionEnabled() const { return value("smartTranscription", true).toBool(); }
    void setSmartTranscription(bool v) { set("smartTranscription", v); }
    bool smartCleanupPassEnabled() const { return value("smartCleanupPass", false).toBool(); }
    void setSmartCleanupPass(bool v) { set("smartCleanupPass", v); }
    bool cleanupSoftenProfanity() const { return value("cleanupSoftenProfanity", true).toBool(); }
    void setCleanupSoftenProfanity(bool v) { set("cleanupSoftenProfanity", v); }
    bool cleanupTechnicalSpecs() const { return value("cleanupTechnicalSpecs", false).toBool(); }
    void setCleanupTechnicalSpecs(bool v) { set("cleanupTechnicalSpecs", v); }
    bool usesLegacyTranscribeEndpoint() const { return value("legacyTranscribeEndpoint", false).toBool(); }
    void setLegacyTranscribeEndpoint(bool v) { set("legacyTranscribeEndpoint", v); }
    bool experimentalNoiseHandling() const { return value("experimentalNoiseHandling", false).toBool(); }
    void setExperimentalNoiseHandling(bool v) { set("experimentalNoiseHandling", v); }
    // Live streaming is on by default; the batch upload stays the fallback.
    bool liveTranscription() const { return value("liveTranscription", true).toBool(); }
    void setLiveTranscription(bool v) { set("liveTranscription", v); }
    bool liveTranscriptionActive() const { return liveTranscription() && !usesLegacyTranscribeEndpoint(); }
    bool elevenLabsCleanupPass() const { return value("elevenLabsCleanupPass", false).toBool(); }
    void setElevenLabsCleanupPass(bool v) { set("elevenLabsCleanupPass", v); }
    bool elevenLabsLive() const { return value("elevenLabsLive", true).toBool(); }
    void setElevenLabsLive(bool v) { set("elevenLabsLive", v); }

    QString endpointOverride() const { return value("endpointOverride").toString(); }
    QString transcribeModelOverride() const { return value("transcribeModelOverride").toString(); }
    QString cleanupModelOverride() const { return value("cleanupModelOverride").toString(); }
    void setEndpointOverride(const QString &v) { set("endpointOverride", v); }
    void setTranscribeModelOverride(const QString &v) { set("transcribeModelOverride", v); }
    void setCleanupModelOverride(const QString &v) { set("cleanupModelOverride", v); }

    /// Direct Gemini (one-shot audio→edited-text) model and thinking effort.
    QString directGeminiModel() const;
    void setDirectGeminiModel(const QString &model);
    QString directGeminiEffort() const;
    void setDirectGeminiEffort(const QString &effort);
    bool directGeminiThinking() const;
    static QString normalizeThinkingEffort(const QString &effort);
    QList<GeminiModelInfo> cachedGeminiModels() const;
    void setCachedGeminiModels(const QList<GeminiModelInfo> &models);

    int audioRetentionDays() const { return value("audioRetentionDays", 7).toInt(); }
    void setAudioRetentionDays(int d) { set("audioRetentionDays", d); }
    /// Hours to keep transcripts (whole History entries). 0 = forever. Default 15 days.
    int transcriptRetentionHours() const { return value("transcriptRetentionHours", 15 * 24).toInt(); }

    // Linux-specific
    /// evdev key code of the dictation key (default KEY_RIGHTCTRL = 97) and optional second key (0 = off).
    int hotkeyCode() const { return value("hotkeyCode", 97).toInt(); }
    void setHotkeyCode(int code) { set("hotkeyCode", code); }
    int secondaryHotkeyCode() const { return value("secondaryHotkeyCode", 0).toInt(); }
    void setSecondaryHotkeyCode(int code) { set("secondaryHotkeyCode", code); }
    /// "hold" (default: hold-to-talk + optional double-tap/Space lock) | "toggle" (press to start, press to stop).
    QString hotkeyMode() const { return value("hotkeyMode", "hold").toString() == "toggle" ? QStringLiteral("toggle") : QStringLiteral("hold"); }
    bool hotkeyToggleMode() const { return hotkeyMode() == "toggle"; }
    void setHotkeyMode(const QString &m) { set("hotkeyMode", m == "toggle" ? "toggle" : "hold"); }
    /// Default false: Esc reaches the focused app and never cancels dictation; cancel via × on the pill.
    bool escCancelsDictation() const { return value("escCancelsDictation", false).toBool(); }
    void setEscCancelsDictation(bool v) { set("escCancelsDictation", v); }
    /// "auto" | "evdev" | "portal"
    QString hotkeyBackend() const { return value("hotkeyBackend", "auto").toString(); }
    void setHotkeyBackend(const QString &v) { set("hotkeyBackend", v); }
    /// Selected microphone (legacy single-mic keys kept for migration) and priority list.
    QString microphoneId() const { return value("microphoneId").toString(); }
    QString microphoneName() const { return value("microphoneName").toString(); }
    void setMicrophone(const QString &id, const QString &name) { set("microphoneId", id); set("microphoneName", name); }
    QList<MicEntry> microphonePriority() const;
    void setMicrophonePriority(const QList<MicEntry> &list);
    static QList<MicEntry> mergeMicrophonePriority(const QList<MicEntry> &stored, const QList<MicEntry> &connected);
    bool microphoneFollowsSystem() const { return value("microphoneFollowsSystem", false).toBool(); }
    void setMicrophoneFollowsSystem(bool v) { set("microphoneFollowsSystem", v); }
    /// Paste shortcut used after the transcript is on the clipboard.
    /// "auto" (Ctrl+Shift+V for terminals, Ctrl+V otherwise) | "ctrlv" | "ctrlshiftv" | "shiftinsert" | "none"
    /// Software gain Jot applies to captured audio, in dB (0…24). Separate from
    /// the system input volume; a soft limiter keeps loud speech from clipping.
    double micGainDb() const { return value("micGainDb", 0.0).toDouble(); }
    void setMicGainDb(double db) { set("micGainDb", db); }
    /// Wall-clock budget from key release to a transcript, in seconds. Long recordings
    /// get extra time (see DictationCoordinator::transcriptionBudget).
    double transcriptionTimeoutSeconds() const { return value("transcriptionTimeout", 8.0).toDouble(); }
    /// Recordings shorter than this are treated as accidental presses and never sent.
    double minimumRecordingSeconds() const { return value("minimumRecording", 1.0).toDouble(); }
    QString pasteShortcut() const { return value("pasteShortcut", "auto").toString(); }
    void setPasteShortcut(const QString &v) { set("pasteShortcut", v); }

signals:
    void changed(const QString &key);

private:
    explicit Settings(QObject *parent = nullptr);
    mutable QSettings m_settings;
};

} // namespace jot
