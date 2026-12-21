// Port of Jot (Apache-2.0, Copyright 2026 Google LLC) — EarconPlayer.
#include "Earcons.h"
#include "../core/Settings.h"
#include "../core/TextPipeline.h"

#include <QAudioDevice>
#include <QAudioSink>
#include <QBuffer>
#include <QFile>
#include <QLoggingCategory>
#include <QMediaDevices>
#include <QTimer>
#include <QtEndian>
#include <algorithm>
#include <cmath>

namespace jot {

Q_LOGGING_CATEGORY(lcEarcons, "jot.earcons")

namespace {
bool loadWavPcm(const QString &path, QByteArray *pcmOut, QAudioFormat *fmtOut)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return false;
    const QByteArray raw = f.readAll();
    if (raw.size() < 44 || raw.mid(0, 4) != "RIFF" || raw.mid(8, 4) != "WAVE") return false;

    const auto *p = reinterpret_cast<const uchar *>(raw.constData());
    bool gotFmt = false;
    bool gotData = false;
    QAudioFormat fmt;
    QByteArray pcm;

    qsizetype off = 12;
    while (off + 8 <= raw.size()) {
        const QByteArray id = raw.mid(off, 4);
        const quint32 size = qFromLittleEndian<quint32>(p + off + 4);
        off += 8;
        if (off + qsizetype(size) > raw.size()) break;
        if (id == "fmt " && size >= 16) {
            const quint16 audioFmt = qFromLittleEndian<quint16>(p + off);
            const quint16 channels = qFromLittleEndian<quint16>(p + off + 2);
            const quint32 rate = qFromLittleEndian<quint32>(p + off + 4);
            const quint16 bits = qFromLittleEndian<quint16>(p + off + 14);
            if (audioFmt == 1 && bits == 16 && channels >= 1 && rate > 0) {
                fmt.setSampleRate(int(rate));
                fmt.setChannelCount(int(channels));
                fmt.setSampleFormat(QAudioFormat::Int16);
                gotFmt = true;
            }
        } else if (id == "data") {
            pcm = raw.mid(off, qsizetype(size));
            gotData = true;
        }
        off += qsizetype(size) + (size & 1);
    }
    if (!gotFmt || !gotData || pcm.isEmpty()) return false;
    *pcmOut = std::move(pcm);
    *fmtOut = fmt;
    return true;
}

QByteArray scaleInt16(const QByteArray &pcm, double gain)
{
    QByteArray out(pcm.size(), Qt::Uninitialized);
    const auto *src = reinterpret_cast<const qint16 *>(pcm.constData());
    auto *dst = reinterpret_cast<qint16 *>(out.data());
    const qsizetype samples = pcm.size() / 2;
    for (qsizetype i = 0; i < samples; ++i) {
        const long v = std::lround(double(src[i]) * gain);
        dst[i] = qint16(std::clamp<long>(v, -32768, 32767));
    }
    return out;
}

QByteArray monoToStereoInt16(const QByteArray &mono)
{
    QByteArray stereo(mono.size() * 2, Qt::Uninitialized);
    const auto *src = reinterpret_cast<const qint16 *>(mono.constData());
    auto *dst = reinterpret_cast<qint16 *>(stereo.data());
    const qsizetype samples = mono.size() / 2;
    for (qsizetype i = 0; i < samples; ++i) {
        dst[i * 2] = src[i];
        dst[i * 2 + 1] = src[i];
    }
    return stereo;
}
} // namespace

Earcons &Earcons::instance()
{
    static Earcons e;
    return e;
}

void Earcons::preload()
{
    const QList<QPair<Sound, QString>> files = {
        {Sound::Start, "start"}, {Sound::Stop, "stop"}, {Sound::Lock, "lock"}, {Sound::Success, "success"},
        {Sound::Cancel, "cancel"}, {Sound::Error, "error"}, {Sound::Celebration, "celebration"},
    };
    for (const auto &[sound, name] : files) {
        Clip clip;
        if (loadWavPcm(":/sounds/" + name + ".wav", &clip.pcm, &clip.format))
            m_clips.insert(int(sound), std::move(clip));
        else
            qCWarning(lcEarcons) << "failed to decode sound" << name;
    }

    auto logOutput = [this] {
        const QAudioDevice out = QMediaDevices::defaultAudioOutput();
        if (out.id() == m_outputId && !m_outputId.isEmpty()) return;
        m_outputId = out.id();
        stopCurrent();
        qCInfo(lcEarcons) << "sounds use output" << (out.isNull() ? QStringLiteral("(none)") : out.description());
    };
    m_devices = new QMediaDevices(this);
    connect(m_devices, &QMediaDevices::audioOutputsChanged, this, logOutput);
    logOutput();
}

void Earcons::stopCurrent()
{
    if (m_sink) {
        m_sink->disconnect(this);
        m_sink->stop();
        m_sink->deleteLater();
        m_sink = nullptr;
    }
    if (m_buffer) {
        m_buffer->deleteLater();
        m_buffer = nullptr;
    }
}

void Earcons::play(Sound s)
{
    auto &settings = Settings::instance();
    if (!settings.soundsEnabled()) return;
    const double gain = AudioLevelCurve::earconGain(settings.soundVolume());
    if (gain <= 0.0) return;
    const auto it = m_clips.constFind(int(s));
    if (it == m_clips.constEnd()) return;

    const QAudioDevice output = QMediaDevices::defaultAudioOutput();
    if (output.isNull()) return;
    if (output.id() != m_outputId) {
        m_outputId = output.id();
        qCInfo(lcEarcons) << "sounds use output" << output.description();
    }

    stopCurrent();

    // Use QAudioSink (media.role = Music) instead of QSoundEffect (media.role = Notification)
    // so muting desktop notifications during screen recording / DND never silences Jot.
    QAudioFormat fmt = it->format;
    QByteArray data = scaleInt16(it->pcm, gain);
    if (!output.isFormatSupported(fmt) && fmt.channelCount() == 1) {
        QAudioFormat stereo = fmt;
        stereo.setChannelCount(2);
        if (output.isFormatSupported(stereo)) {
            fmt = stereo;
            data = monoToStereoInt16(data);
        }
    }

    auto *buf = new QBuffer(this);
    buf->setData(data);
    buf->open(QIODevice::ReadOnly);

    auto *sink = new QAudioSink(output, fmt, this);
    sink->setVolume(1.0);
    m_buffer = buf;
    m_sink = sink;

    QPointer<QAudioSink> psink(sink);
    QPointer<QBuffer> pbuf(buf);
    connect(sink, &QAudioSink::stateChanged, this, [this, psink, pbuf](QtAudio::State st) {
        if (st != QtAudio::IdleState && st != QtAudio::StoppedState) return;
        if (psink) psink->disconnect(this);
        // Let PipeWire drain the final hardware frames before tearing down the stream.
        QTimer::singleShot(120, this, [this, psink, pbuf] {
            if (psink) {
                if (m_sink == psink) m_sink = nullptr;
                psink->stop();
                psink->deleteLater();
            }
            if (pbuf) {
                if (m_buffer == pbuf) m_buffer = nullptr;
                pbuf->deleteLater();
            }
        });
    });
    sink->start(buf);
}

} // namespace jot
