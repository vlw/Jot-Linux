// Port of Jot (Apache-2.0, Copyright 2026 Google LLC) — DictationCoordinator.
#include "DictationCoordinator.h"
#include "../audio/AudioCapture.h"
#include "../core/FileLayout.h"
#include "../core/Settings.h"
#include "../net/LiveSession.h"
#include "../net/TranscriptionService.h"
#include "../platform/ActiveWindow.h"
#include "../platform/HotkeyEngine.h"
#include "../platform/Inserter.h"
#include "../platform/MediaPause.h"

#include <QCoreApplication>
#include <QDateTime>
#include <algorithm>
#include <QDir>
#include <QFileInfo>
#include <QLoggingCategory>
#include <QMutexLocker>

Q_LOGGING_CATEGORY(lcSession, "jot.session")

namespace jot {

using EK = DictationEvent::Kind;
using SK = DictationState::Kind;

void DictationCoordinator::SinkHolder::push(const QByteArray &pcm)
{
    QMutexLocker l(&lock);
    if (target) target->enqueue(pcm);
}

DictationCoordinator::DictationCoordinator(QObject *parent)
    : QObject(parent)
{
    m_capWarn.setSingleShot(true);
    m_capStop.setSingleShot(true);
    connect(&m_capWarn, &QTimer::timeout, this, [this] {
        if (m_state.isRecording()) setHint(QCoreApplication::translate("Jot", "One minute left — 10-minute limit"));
    });
    m_budget.setSingleShot(true);
    connect(&m_budget, &QTimer::timeout, this, [this] {
        // Waited long enough: stop every request and retry, keep the audio in History.
        if (!m_session || m_session->id != m_budgetSession || m_state.kind != SK::Transcribing) return;
        // If raw transcript is already in hand and only optional cleanup is running,
        // let cleanup finish within its own bounded cleanupDeadline (it falls back to raw).
        if (m_inFlight && m_inFlight->inCleanup) return;
        qCWarning(lcSession) << "transcription budget exceeded — giving up, audio kept in History";
        if (m_inFlight) { m_inFlight->cancel(); m_inFlight.reset(); }
        failTranscription(m_budgetSession, TranscriptionError::make(TranscriptionErrorKind::Timeout, "budget"));
    });
    connect(&m_capStop, &QTimer::timeout, this, [this] {
        if (!m_state.isRecording()) return;
        qCInfo(lcSession) << "recording cap reached — finalizing";
        finalizeSession();
    });
    m_micWakeTimer.setSingleShot(true);
    connect(&m_micWakeTimer, &QTimer::timeout, this, [this] {
        if (!m_micLive && (m_state.kind == SK::Warming || m_state.kind == SK::Recording))
            setMicStatus(QCoreApplication::translate("Jot", "Starting mic…"));
    });
    m_micSilentTimer.setSingleShot(true);
    connect(&m_micSilentTimer, &QTimer::timeout, this, [this] {
        if (!m_micLive && (m_state.kind == SK::Warming || m_state.kind == SK::Recording))
            setMicStatus(QCoreApplication::translate("Jot", "No sound from mic"));
    });
    m_insertCooldown.setSingleShot(true);
    connect(&m_insertCooldown, &QTimer::timeout, this, &DictationCoordinator::flushInsertions);
    connect(&HotkeyEngine::instance(), &HotkeyEngine::modifiersReleased, this, &DictationCoordinator::flushInsertions);
}

DictationCoordinator::~DictationCoordinator()
{
    for (auto &job : m_detached) {
        if (job.budgetTimer) job.budgetTimer->stop();
        if (job.token) job.token->cancel();
        if (job.live) job.live->abort();
    }
    m_detached.clear();
}

QStringList DictationCoordinator::activeSessionFolders() const
{
    QStringList out;
    if (m_session && !m_session->folder.isEmpty()) out << m_session->folder;
    for (const auto &job : m_detached) {
        if (!job.session.folder.isEmpty()) out << job.session.folder;
    }
    return out;
}

void DictationCoordinator::stopMicStatusTimers()
{
    m_micWakeTimer.stop();
    m_micSilentTimer.stop();
    setMicStatus({});
}

void DictationCoordinator::setMicStatus(const QString &status)
{
    if (m_micStatus == status) return;
    m_micStatus = status;
    emit micStatusChanged(status);
}

void DictationCoordinator::setHint(const QString &h)
{
    m_coachingHint = h;
    emit coachingHintChanged(h);
}

bool DictationCoordinator::handle(HotkeyIntent intent)
{
    switch (intent) {
    case HotkeyIntent::Begin:
        return beginSession();
    case HotkeyIntent::LockIn:
        if (m_state.kind == SK::Warming) {
            m_pendingLockIn = true;
            return true;
        }
        return apply(DictationEvent::of(EK::LockIn));
    case HotkeyIntent::Finalize:
        finalizeSession();
        return true;
    case HotkeyIntent::Cancel:
        cancelSession({});
        return true;
    case HotkeyIntent::ShortTapHint:
        handleShortTap();
        return true;
    case HotkeyIntent::AbortAccidental:
        handleAccidentalChord();
        return true;
    }
    return true;
}

void DictationCoordinator::handleAccidentalChord()
{
    if (m_state.kind == SK::Recording && m_state.locked) finalizeSession();
    else if (m_state.kind == SK::Warming || m_state.kind == SK::Recording) cancelSession({});
    else if (m_state.isInFlight()) qCInfo(lcSession) << "accidental chord ignored — session in flight";
}

void DictationCoordinator::handleShortTap()
{
    if (m_state.kind == SK::Recording && m_state.locked) finalizeSession();
    else if (m_state.kind == SK::Warming || m_state.kind == SK::Recording) cancelSession(coachTip());
    else if (m_state.isInFlight()) qCInfo(lcSession) << "short tap ignored — session in flight";
    else setHint(coachTip());
}

void DictationCoordinator::setSession(std::optional<Session> s)
{
    const bool changed = (m_session.has_value() != s.has_value()) || (m_session && s && m_session->id != s->id);
    m_session = std::move(s);
    if (!changed) return;
    m_lastInterim.clear();
    if (m_sinkHolder) {
        QMutexLocker l(&m_sinkHolder->lock);
        m_sinkHolder->target = nullptr;
    }
    m_sinkHolder.reset();
    if (m_live) {
        LiveTranscriber *live = m_live;
        m_live = nullptr;
        live->abort();
        live->deleteLater();
    }
}

bool DictationCoordinator::beginSession()
{
    if (!(m_state.kind == SK::Idle || m_state.isTerminal() || m_state.isInFlight())) {
        qCInfo(lcSession) << "begin ignored: session already active (" << m_state.debugName() << ")";
        return false;
    }
    if (m_state.isInFlight()) {
        // If the previous dictation is still in its 0.3 s release tail, close the mic
        // synchronously now so it finishes into Transcribing (or discards) before we open the mic again.
        if (m_finalizing && m_stoppingCapture) m_stoppingCapture->stopNow();
        if (m_session && m_state.isInFlight()) detachCurrentSession();
    }
    // Linux has no system-wide secure input; password fields are not detectable on Wayland.
    m_state = DictationState::idle();
    m_coachingHint.clear();
    m_pendingLockIn = false;
    apply(DictationEvent::of(EK::HotkeyBegin));

    const QUuid id = QUuid::createUuid();
    const QDateTime startedAt = QDateTime::currentDateTime();
    const QString folder = FileLayout::makeSessionFolder(id, startedAt);
    if (folder.isEmpty()) {
        qCWarning(lcSession) << "session setup failed: cannot create folder";
        apply(DictationEvent::fail(EK::EngineFailed, DictationFailure::Storage));
        return false;
    }
    SessionMeta meta;
    meta.id = id;
    meta.startedAt = startedAt;
    meta.status = SessionMeta::Status::Recording;
    const DictationContext context = contextProvider ? contextProvider() : DictationContext{};
    m_lastProvider = context.options ? context.options->provider : TranscriptionProvider::Gemini;
    meta.targetAppBundleID = context.targetAppClass;
    meta.targetAppName = context.targetAppName;
    meta.write(folder);
    setSession(Session{id, folder, startedAt, context, meta, 1.0f});

    m_noiseFloor = NoiseFloorEstimator();
    m_noiseHandlingActive = Settings::instance().experimentalNoiseHandling();
    m_micLive = false;
    stopMicStatusTimers();
    m_micWakeTimer.start(350);
    m_micSilentTimer.start(2000);

    auto *capture = new AudioCapture(this);
    m_capture = capture;
    connect(capture, &AudioCapture::level, this, [this, id](float level) {
        if (!m_session || m_session->id != id) return;
        m_micLevel = level;
        m_noiseFloor.ingest(level);
        emit micLevelChanged(level);
    });
    connect(capture, &AudioCapture::micLive, this, [this, id] {
        if (!m_session || m_session->id != id) return;
        m_micLive = true;
        stopMicStatusTimers();
    });
    connect(capture, &AudioCapture::writeFailure, this, [this, id] {
        if (m_session && m_session->id == id) handleWriteFailure();
    });
    connect(capture, &AudioCapture::engineDied, this, [this, id](const QString &message) {
        if (m_session && m_session->id == id) handleEngineDeath(message);
    });
    connect(capture, &AudioCapture::captureActivityChanged, &MediaPause::instance(), &MediaPause::captureActivityChanged);

    // Warm TLS while the user speaks (batch path).
    TranscriptionService::instance().warmConnection();
    QMetaObject::invokeMethod(this, [this, id] { startCapture(id); }, Qt::QueuedConnection);
    return true;
}

void DictationCoordinator::detachCurrentSession()
{
    if (!m_session) return;
    const QUuid id = m_session->id;
    DetachedJob job;
    job.session = *m_session;
    job.live = m_live;
    job.token = m_inFlight;
    job.noiseFloor = m_noiseFloor;
    job.noiseHandlingActive = m_noiseHandlingActive;

    const int remainingMs = m_budget.isActive() ? m_budget.remainingTime() : -1;
    m_budget.stop();
    if (remainingMs >= 0 && m_budgetSession == id) {
        auto *timer = new QTimer(this);
        timer->setSingleShot(true);
        connect(timer, &QTimer::timeout, this, [this, id] {
            auto it = m_detached.find(id);
            if (it == m_detached.end()) return;
            if (it->token && it->token->inCleanup) return;
            qCWarning(lcSession) << "background transcription budget exceeded — giving up, audio kept in History";
            if (it->token) it->token->cancel();
            failTranscription(id, TranscriptionError::make(TranscriptionErrorKind::Timeout, "budget"));
        });
        timer->start(std::max(100, remainingMs));
        job.budgetTimer = timer;
    }

    m_detached.insert(id, std::move(job));

    // Detach ownership WITHOUT aborting the live socket or cancelling the token.
    if (m_sinkHolder) {
        QMutexLocker l(&m_sinkHolder->lock);
        m_sinkHolder->target = nullptr;
    }
    m_sinkHolder.reset();
    m_live = nullptr;
    m_liveActiveForSession = false;
    m_inFlight.reset();
    m_lastInterim.clear();
    m_session.reset();
    qCInfo(lcSession) << "previous dictation continues in the background";
}

void DictationCoordinator::startCapture(const QUuid &sessionID)
{
    if (!m_session || m_session->id != sessionID || !m_capture || m_state.kind != SK::Warming) {
        qCInfo(lcSession) << "engine start skipped — session moved on before the mic came up";
        return;
    }
    LiveTranscriber *live = LiveTranscriber::create(m_session->context, 8.0, this);
    m_live = live;
    m_liveActiveForSession = live != nullptr;
    std::function<void(const QByteArray &)> sink;
    if (live) {
        LiveStream *raw = live->session();
        // Called on the capture thread. The holder is cleared (under its lock)
        // before the live session is torn down, so a late chunk never lands on a
        // deleted session.
        m_sinkHolder = std::make_shared<SinkHolder>();
        m_sinkHolder->target = raw;
        auto holder = m_sinkHolder;
        sink = [holder](const QByteArray &pcm) { holder->push(pcm); };
        connect(raw, &LiveStream::partial, this, [this, sessionID](const QString &text) {
            if (m_session && m_session->id == sessionID) m_lastInterim = text;
        });
        live->begin([this, sessionID](bool ok) {
            if (!ok && m_session && m_session->id == sessionID) m_liveActiveForSession = false;
        });
    }
    const auto err = m_capture->start(FileLayout::audioFile(m_session->folder), sink);
    if (err != AudioCapture::StartError::None) {
        qCWarning(lcSession) << "audio engine failed to start";
        stopMicStatusTimers();
        const DictationFailure failure = err == AudioCapture::StartError::NoInputDevice ? DictationFailure::NoMicrophone
                                                                                        : DictationFailure::Audio;
        apply(DictationEvent::fail(EK::EngineFailed, failure));
        if (m_capture) m_capture->deleteLater();
        m_capture = nullptr;
        discardSessionArtifacts(sessionID);
        setSession(std::nullopt);
        return;
    }
    apply(DictationEvent::of(EK::EngineStarted));
    if (m_pendingLockIn) {
        m_pendingLockIn = false;
        apply(DictationEvent::of(EK::LockIn));
    }
    startCapTimers();
}

void DictationCoordinator::startCapTimers()
{
    m_capWarn.start(int(recordingWarnSeconds * 1000));
    m_capStop.start(int(recordingCapSeconds * 1000));
}

void DictationCoordinator::stopCapTimers()
{
    m_capWarn.stop();
    m_capStop.stop();
}

void DictationCoordinator::handleWriteFailure()
{
    if (!m_state.isRecording()) return;
    qCWarning(lcSession) << "sustained disk write failures — finalizing with what we have";
    updateMeta([](SessionMeta &m) { m.errorCode = QString("disk_write"); });
    finalizeSession(0);
}

void DictationCoordinator::handleEngineDeath(const QString &message)
{
    if (!m_state.isRecording()) return;
    qCWarning(lcSession) << "audio engine died mid-recording (" << message << ") — finalizing with what we have";
    updateMeta([](SessionMeta &m) { m.errorCode = QString("engine_died"); });
    setHint(QCoreApplication::translate("Jot", "%1 — dictating what was captured").arg(message));
    finalizeSession(0);
}

void DictationCoordinator::finalizeSession(int tailMs)
{
    if (!m_session) return;
    if (!apply(DictationEvent::of(EK::Finalize))) return;
    stopCapTimers();
    stopMicStatusTimers();
    QPointer<AudioCapture> engine = m_capture;
    m_capture = nullptr;
    m_stoppingCapture = engine;
    m_micLevel = 0;
    emit micLevelChanged(0);
    const QUuid id = m_session->id;
    const QDateTime releasedAt = QDateTime::currentDateTime();
    m_finalizing = true;
    auto done = [this, id, engine, releasedAt](const AudioCaptureResult &result) {
        m_finalizing = false;
        if (m_stoppingCapture == engine) m_stoppingCapture = nullptr;
        if (engine) engine->deleteLater();
        if (m_onFinalized) {
            auto cb = std::exchange(m_onFinalized, nullptr);
            cb(result);
            return;
        }
        if (m_session && m_session->id == id) emit captureStopped();
        completeFinalize(id, result, releasedAt);
    };
    if (engine) engine->stop(done, tailMs);
    else done(AudioCaptureResult{0, 0, 0, {}, 0, false});
}

void DictationCoordinator::completeFinalize(const QUuid &sessionID, const AudioCaptureResult &result,
                                            const QDateTime &releasedAt)
{
    if (!m_session || m_session->id != sessionID) return;
    Session &session = *m_session;
    const double heldFor = session.startedAt.msecsTo(releasedAt) / 1000.0;
    if (result.framesWritten <= 0) {
        if (heldFor < blipHoldThreshold) {
            endSession(sessionID, DictationEvent::of(EK::SilenceOnly), SilenceReason::NoSpeech, true);
        } else {
            endSession(sessionID, DictationEvent::of(EK::NoAudioCaptured), std::nullopt, true);
        }
        return;
    }
    session.peakLevel = result.peakLevel;
    session.releaseTailSeconds = result.tailSeconds;
    const auto roomFloor = m_noiseFloor.floorDB();
    const std::optional<double> speechPeak = roomFloor ? std::optional<double>(m_noiseFloor.peakDB()) : std::nullopt;
    const auto separation = m_noiseFloor.measuredSNR();
    updateMeta(sessionID, [&](SessionMeta &m) {
        m.status = SessionMeta::Status::Recorded;
        m.audioDurationSeconds = result.durationSeconds;
        m.gapMarkers = result.gapMarkers;
        m.noiseFloorDBFS = roomFloor;
        m.speechPeakDBFS = speechPeak;
    });
    if (roomFloor && speechPeak && separation)
        qCInfo(lcSession) << "room" << *roomFloor << "dBFS, speech" << *speechPeak << "dBFS, separation" << *separation << "dB";

    const double spokenDuration = std::max(0.0, result.durationSeconds - result.tailSeconds);
    if (spokenDuration < std::max(minimumSendableDuration, Settings::instance().minimumRecordingSeconds())) {
        // An accidental press: never worth an API round trip.
        endSession(sessionID, DictationEvent::of(EK::SilenceOnly), SilenceReason::TooShort, true);
        return;
    }
    const bool roseAboveRoom = separation.value_or(std::numeric_limits<double>::infinity()) >= discardSNRThreshold;
    if (!result.peakIsTrustworthy) {
        qCInfo(lcSession) << "peak unmeasured — uploading rather than guessing silence";
    } else if (result.peakLevel < silencePeakThreshold && !roseAboveRoom) {
        endSession(sessionID, DictationEvent::of(EK::SilenceOnly), SilenceReason::NoSpeech, true);
        return;
    }
    apply(DictationEvent::of(EK::AudioFinalized));
    m_order.append(sessionID);
    const DictationContext context = session.context;
    const TranscriptionProvider provider = context.options ? context.options->provider : TranscriptionProvider::Gemini;
    m_budgetSession = sessionID;
    m_budget.start(int(transcriptionBudget(result.durationSeconds, provider) * 1000));

    const qint64 startedAtMs = QDateTime::currentMSecsSinceEpoch();
    CancelToken token = makeToken();
    m_inFlight = token;
    const QString audioPath = FileLayout::audioFile(session.folder);
    const double duration = result.durationSeconds;

    auto upload = [this, sessionID, token, audioPath, context, duration, startedAtMs](bool emptyIsFinal) {
        if (token->cancelled) return;
        DictationContext uploadCtx = context;
        if (emptyIsFinal) uploadCtx.emptyAnswerIsFinal = true;
        TranscriptionService::instance().transcribe(audioPath, duration, uploadCtx, token,
            [this, sessionID, token, startedAtMs](const TranscriptionResult &r, const TranscriptionError &e) {
                if (token->cancelled) return;
                if (e.ok()) completeTranscription(sessionID, r, startedAtMs);
                else failTranscription(sessionID, e);
            });
    };

    if (m_liveActiveForSession && m_live) {
        if (context.options && (context.options->formatting.cleanupPass
                                || (context.options->provider == TranscriptionProvider::ElevenLabs
                                    && context.options->elevenLabsCleanupPass)))
            TranscriptionService::instance().warmCleanupConnection();
        QPointer<LiveTranscriber> live = m_live;
        live->finish(TimeoutPolicy::liveFinal, result.framesWritten, audioPath, duration, token,
                     [this, sessionID, token, upload, duration, startedAtMs](LiveTranscriber::FinishOutcome liveOut) {
            if (token->cancelled) return;
            if (liveOut.kind == LiveTranscriber::FinishOutcome::Kind::Completed && liveOut.result) {
                completeTranscription(sessionID, *liveOut.result, startedAtMs);
                return;
            }
            if (liveOut.kind == LiveTranscriber::FinishOutcome::Kind::NoSpeech) {
                if (duration <= TranscriptionService::shortClipSeconds) {
                    failTranscription(sessionID, TranscriptionError::make(TranscriptionErrorKind::EmptyTranscript));
                    return;
                }
                qCInfo(lcSession) << "live heard no words on" << duration << "s clip — confirming via upload once";
                upload(true);
                return;
            }
            qCInfo(lcSession) << "live result unusable — uploading the recording instead";
            upload(false);
        });
        return;
    }
    upload(false);
}

double DictationCoordinator::transcriptionBudget(double audioSeconds, TranscriptionProvider provider)
{
    return TimeoutPolicy::waitBudget(Settings::instance().transcriptionTimeoutSeconds(), audioSeconds, provider);
}

void DictationCoordinator::completeTranscription(const QUuid &sessionID, const TranscriptionResult &outcome, qint64 startedAtMs)
{
    if (!sessionFor(sessionID)) return; // stale completion
    if (isCurrent(sessionID)) {
        m_budget.stop();
        apply(DictationEvent::of(EK::TranscriptReady));
    } else if (auto it = m_detached.find(sessionID); it != m_detached.end() && it->budgetTimer) {
        it->budgetTimer->stop();
    }
    updateMeta(sessionID, [&](SessionMeta &m) {
        m.rawTranscript = outcome.rawTranscript;
        m.cleanedTranscript = outcome.cleanedTranscript;
        m.modelID = outcome.modelID;
        m.status = SessionMeta::Status::Transcribing;
    });
    m_readyToInsert.insert(sessionID, PendingInsert{outcome, startedAtMs});
    flushInsertions();
}

bool DictationCoordinator::canInsertNow() const
{
    if (m_insertingNow || m_insertCooldown.isActive()) return false;
    // Never paste while recording/finalizing or while a physical modifier (e.g. held Right Ctrl
    // in hold-to-talk) is down — KWin merges physical modifiers with fake_input and mangles
    // Shift+Insert / Ctrl+V into Ctrl+Shift+Insert, causing the target app to ignore the paste.
    if (m_finalizing || m_state.blocksPaste()) return false;
    if (HotkeyEngine::instance().anyModifierDown()) return false;
    return true;
}

void DictationCoordinator::flushInsertions()
{
    if (m_order.isEmpty()) return;
    const QUuid head = m_order.first();
    auto readyIt = m_readyToInsert.find(head);
    if (readyIt == m_readyToInsert.end()) return; // wait for the earlier dictation to finish first
    if (!canInsertNow()) {
        qCInfo(lcSession) << "insertion deferred until recording/modifiers/cooldown clear";
        return;
    }

    Session *sess = sessionFor(head);
    const PendingInsert pending = *readyIt;
    m_readyToInsert.erase(readyIt);
    m_order.removeFirst();
    if (!sess) {
        flushInsertions();
        return;
    }

    m_insertingNow = true;
    const DictationContext context = sess->context;
    Inserter::instance().insert(pending.outcome.cleanedTranscript, context,
                                [this, head, pending](InsertionOutcome insertion) {
        m_insertingNow = false;
        // Let the target app read the clipboard offer before any next queued paste replaces it.
        if (insertion == InsertionOutcome::Inserted) m_insertCooldown.start(pasteCooldownMs);
        if (sessionFor(head)) {
            const double pipeline = (QDateTime::currentMSecsSinceEpoch() - pending.startedAtMs) / 1000.0;
            SessionMeta::Status status = SessionMeta::Status::Inserted;
            EK event = EK::Inserted;
            switch (insertion) {
            case InsertionOutcome::Inserted: status = SessionMeta::Status::Inserted; event = EK::Inserted; break;
            case InsertionOutcome::FrontmostChanged: status = SessionMeta::Status::AwaitingChip; event = EK::FrontmostChangedAwaitingChip; break;
            case InsertionOutcome::FellBackToClipboard: status = SessionMeta::Status::CopiedToClipboard; event = EK::InsertionFellBackToClipboard; break;
            case InsertionOutcome::BlockedSecureField: status = SessionMeta::Status::HeldSecure; event = EK::InsertionBlockedSecure; break;
            }
            updateMeta(head, [&](SessionMeta &m) {
                m.status = status;
                m.pipelineSeconds = pipeline;
                auto &active = ActiveWindow::instance();
                if (insertion == InsertionOutcome::Inserted && active.isTracking() && !active.appName().isEmpty()) {
                    m.targetAppName = active.appName();
                    m.targetAppBundleID = active.resourceClass();
                }
            });
            m_lastResult = pending.outcome.cleanedTranscript;
            endSession(head, DictationEvent::of(event));
        }
        flushInsertions();
    });
}

void DictationCoordinator::failTranscription(const QUuid &sessionID, const TranscriptionError &error)
{
    Session *sess = sessionFor(sessionID);
    if (!sess) return;
    if (isCurrent(sessionID)) m_budget.stop();
    else if (auto it = m_detached.find(sessionID); it != m_detached.end() && it->budgetTimer) it->budgetTimer->stop();

    const NoiseFloorEstimator &noiseFloor = isCurrent(sessionID) ? m_noiseFloor : m_detached[sessionID].noiseFloor;
    const bool noiseActive = isCurrent(sessionID) ? m_noiseHandlingActive : m_detached[sessionID].noiseHandlingActive;

    if (error.kind == TranscriptionErrorKind::EmptyTranscript) {
        const float peak = sess->peakLevel;
        const double duration = sess->spokenSeconds();
        if (peak < silencePeakThreshold || duration < 0.6) {
            endSession(sessionID, DictationEvent::of(EK::SilenceOnly), SilenceReason::NoSpeech, true);
            return;
        }
        const auto snr = noiseFloor.measuredSNR();
        if (noiseActive && snr && *snr < emptyTranscriptSNRThreshold) {
            qCInfo(lcSession) << "empty transcript with only" << *snr << "dB above the room — no speech, not a failure";
            updateMeta(sessionID, [](SessionMeta &m) { m.status = SessionMeta::Status::Failed; m.errorCode = QString("tooNoisy"); });
            endSession(sessionID, DictationEvent::of(EK::SilenceOnly), SilenceReason::TooNoisy, false);
            return;
        }
    }
    DictationFailure failure = DictationFailure::Network;
    QString code = "unknown";
    std::optional<QString> detail;
    switch (error.kind) {
    case TranscriptionErrorKind::BadRequest: failure = DictationFailure::BadRequest; code = "bad_request"; detail = error.detail; break;
    case TranscriptionErrorKind::ModelUnavailable:
        failure = DictationFailure::ModelAccess; code = "model";
        detail = error.detail.isEmpty() ? QString("model %1 not accessible").arg(error.model) : error.detail;
        break;
    case TranscriptionErrorKind::Offline:
    case TranscriptionErrorKind::Network: failure = DictationFailure::Network; code = "network"; break;
    case TranscriptionErrorKind::Auth: failure = DictationFailure::Auth; code = "auth"; break;
    case TranscriptionErrorKind::RateLimitedDaily: failure = DictationFailure::QuotaExhausted; code = "quota"; break;
    case TranscriptionErrorKind::RateLimitedTransient: failure = DictationFailure::RateLimited; code = "rate_limit"; break;
    case TranscriptionErrorKind::Timeout:
        failure = DictationFailure::Timeout;
        // The user's wait budget ran out: kept for a manual Retry, never retried in the background.
        code = error.detail == "budget" ? "gave_up" : "timeout";
        break;
    case TranscriptionErrorKind::EmptyTranscript: failure = DictationFailure::Validation; code = "empty"; break;
    case TranscriptionErrorKind::SafetyBlocked: failure = DictationFailure::SafetyBlocked; code = "safety"; break;
    default: break;
    }
    updateMeta(sessionID, [&](SessionMeta &m) { m.status = SessionMeta::Status::Failed; m.errorCode = code; m.errorMessage = detail; });
    endSession(sessionID, DictationEvent::fail(EK::TranscriptFailed, failure));
}

void DictationCoordinator::cancelSession(const QString &hint)
{
    const bool afterRecording = m_state.isInFlight();
    if (!apply(DictationEvent::of(EK::Cancel))) {
        setHint(hint);
        return;
    }
    if (m_inFlight) { m_inFlight->cancel(); m_inFlight.reset(); }
    m_budget.stop();
    m_micLevel = 0;
    emit micLevelChanged(0);
    stopCapTimers();
    stopMicStatusTimers();
    setHint(hint);
    if (!m_session) return;
    const Session cancelled = *m_session;
    m_order.removeAll(cancelled.id);
    m_readyToInsert.remove(cancelled.id);
    setSession(std::nullopt); // detach now; delayed cleanup owns only `cancelled`
    flushInsertions();

    if (m_capture) {
        QPointer<AudioCapture> engine = m_capture;
        m_capture = nullptr;
        engine->stop([this, cancelled, afterRecording, engine](AudioCaptureResult r) {
            if (engine) engine->deleteLater();
            completeCancel(cancelled, r.durationSeconds, afterRecording);
        }, 0);
        return;
    }
    if (m_finalizing) {
        m_onFinalized = [this, cancelled, afterRecording](const AudioCaptureResult &r) {
            completeCancel(cancelled, r.durationSeconds, afterRecording);
        };
        if (m_stoppingCapture) m_stoppingCapture->stopNow();
        return;
    }
    completeCancel(cancelled, std::nullopt, afterRecording);
}

void DictationCoordinator::completeCancel(const Session &cancelled, std::optional<double> duration, bool afterRecording)
{
    if (!QFileInfo::exists(cancelled.folder)) return;
    // Re-read: a finalize that raced the cancel may have updated the meta on disk.
    SessionMeta meta = SessionMeta::read(cancelled.folder).value_or(cancelled.meta);
    const double d = duration.value_or(meta.audioDurationSeconds.value_or(0));
    const bool hasTranscript = meta.rawTranscript.has_value();
    if (afterRecording && !hasTranscript) {
        meta.status = SessionMeta::Status::Failed;
        meta.errorCode = QString("cancelled");
        if (!meta.audioDurationSeconds) meta.audioDurationSeconds = d;
        meta.write(cancelled.folder);
        if (onSessionUpdate) onSessionUpdate(meta, cancelled.folder);
    } else if (hasTranscript || d >= cancelKeepThreshold) {
        meta.status = SessionMeta::Status::Cancelled;
        if (!meta.audioDurationSeconds) meta.audioDurationSeconds = d;
        meta.write(cancelled.folder);
        if (onSessionUpdate) onSessionUpdate(meta, cancelled.folder);
    } else {
        QDir(cancelled.folder).removeRecursively();
        if (onSessionDiscard) onSessionDiscard(cancelled.id);
    }
}

DictationCoordinator::Session *DictationCoordinator::sessionFor(const QUuid &id)
{
    if (m_session && m_session->id == id) return &*m_session;
    auto it = m_detached.find(id);
    return it != m_detached.end() ? &it->session : nullptr;
}

void DictationCoordinator::discardSessionArtifacts(const QUuid &sessionID)
{
    Session *sess = sessionFor(sessionID);
    if (!sess) return;
    QDir(sess->folder).removeRecursively();
    if (onSessionDiscard) onSessionDiscard(sess->id);
}

void DictationCoordinator::endSession(const QUuid &id, const DictationEvent &event,
                                      std::optional<SilenceReason> silence, bool discard)
{
    if (discard) discardSessionArtifacts(id);
    m_order.removeAll(id);
    m_readyToInsert.remove(id);
    if (isCurrent(id)) {
        if (silence) m_lastSilenceReason = *silence;
        apply(event);
        setSession(std::nullopt);
    } else if (auto it = m_detached.find(id); it != m_detached.end()) {
        DetachedJob job = std::move(*it);
        m_detached.erase(it);
        if (job.budgetTimer) {
            job.budgetTimer->stop();
            job.budgetTimer->deleteLater();
        }
        if (job.live) {
            job.live->abort();
            job.live->deleteLater();
        }
        const TranscriptionProvider provider = job.session.context.options
            ? job.session.context.options->provider : TranscriptionProvider::Gemini;
        std::optional<DictationState> outcome;
        for (const DictationState &from : {DictationState{SK::Finalizing}, DictationState{SK::Transcribing}, DictationState{SK::Inserting}}) {
            if (auto next = transition(from, event)) { outcome = next; break; }
        }
        if (outcome) emit detachedSessionEnded(*outcome, provider);
    }
    flushInsertions();
}

bool DictationCoordinator::apply(const DictationEvent &event)
{
    const auto next = transition(m_state, event);
    if (!next) {
        qCDebug(lcSession) << "ignored event" << int(event.kind) << "in" << m_state.debugName();
        return false;
    }
    const DictationState previous = m_state;
    m_state = *next;
    qCInfo(lcSession) << "state →" << m_state.debugName();
    emit stateChanged(m_state, previous);
    if (!m_state.blocksPaste() && !m_readyToInsert.isEmpty())
        QTimer::singleShot(0, this, &DictationCoordinator::flushInsertions);
    return true;
}

void DictationCoordinator::updateMeta(const QUuid &id, const std::function<void(SessionMeta &)> &mutate)
{
    Session *sess = sessionFor(id);
    if (!sess) return;
    mutate(sess->meta);
    sess->meta.write(sess->folder);
    if (onSessionUpdate) onSessionUpdate(sess->meta, sess->folder);
}

void DictationCoordinator::updateMeta(const std::function<void(SessionMeta &)> &mutate)
{
    if (m_session) updateMeta(m_session->id, mutate);
}

} // namespace jot
